#include "FbxExporter.hpp"
#include "compression/Compression.hpp"
#include "unity/Parse.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace assetstudio::mesh {
using namespace unity::detail;
namespace {

constexpr uint32_t kFbxVersion = 7400;
constexpr int64_t kFbxTimePerSecond = 46186158000LL;
constexpr char kHeaderMagic[23] = {'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ',
                                   'B', 'i', 'n', 'a', 'r', 'y', ' ', ' ', 0x00, 0x1a, 0x00};
constexpr uint8_t kFooterId[16] = {0xfa, 0xbc, 0xab, 0x09, 0xd0, 0xc8, 0xd4, 0x66,
                                   0xb1, 0x76, 0xfb, 0x83, 0x1c, 0xf7, 0x26, 0x7e};
constexpr uint8_t kFooterMagic[16] = {0xf8, 0x5a, 0x8c, 0x6a, 0xde, 0xf5, 0xd9, 0x7e,
                                      0xec, 0xe9, 0x0c, 0xe3, 0x75, 0x8f, 0x29, 0x0b};
constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kRadToDeg = 180.0 / kPi;
constexpr double kDegToRad = kPi / 180.0;
constexpr size_t kMaxFbxBytes = 2147483647u;

inline int64_t to_fbx_time(double seconds) {
    if (!std::isfinite(seconds))
        return 0;
    const double scaled = seconds * static_cast<double>(kFbxTimePerSecond);
    if (scaled < -4.0e18)
        return -4000000000000000000LL;
    if (scaled > 4.0e18)
        return 4000000000000000000LL;
    return static_cast<int64_t>(std::llround(scaled));
}

inline std::array<double, 16> identity_matrix() {
    return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

inline std::array<double, 16> float_to_double_matrix(const std::array<float, 16> &m) {
    std::array<double, 16> out{};
    for (size_t i = 0; i < 16; ++i)
        out[i] = static_cast<double>(m[i]);
    return out;
}

inline bool is_finite_matrix(const std::array<double, 16> &m) {
    for (double v : m)
        if (!std::isfinite(v))
            return false;
    return true;
}

inline bool is_finite_vec3(const std::array<double, 3> &v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

inline void append_u8(std::vector<uint8_t> &buf, uint8_t v) { buf.push_back(v); }

inline void append_bytes(std::vector<uint8_t> &buf, const void *data, size_t n) {
    if (n == 0)
        return;
    const auto *p = static_cast<const uint8_t *>(data);
    buf.insert(buf.end(), p, p + n);
}

template <class T> inline void append_le(std::vector<uint8_t> &buf, T v) {
    uint8_t raw[sizeof(T)];
    std::memcpy(raw, &v, sizeof(T));
    if constexpr (std::endian::native == std::endian::big)
        std::reverse(raw, raw + sizeof(T));
    append_bytes(buf, raw, sizeof(T));
}

inline void patch_u32(std::vector<uint8_t> &buf, size_t offset, uint32_t v) {
    uint8_t raw[4];
    io::write_le(raw, v);
    std::memcpy(buf.data() + offset, raw, 4);
}

std::string fbx_obj_name(std::string_view name, std::string_view cls) {
    std::string out;
    out.reserve(name.size() + 2 + cls.size());
    out.append(name);
    out.push_back('\0');
    out.push_back('\x01');
    out.append(cls);
    return out;
}

std::string sanitize_fbx_name(std::string_view name, std::string_view fallback) {
    if (name.empty())
        return std::string(fallback);
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c == '\0' || c == '\x01')
            continue;
        out.push_back(c);
    }
    return out.empty() ? std::string(fallback) : out;
}

struct FbxProp {
    std::vector<uint8_t> data;
    uint32_t count = 0;

    void i16(int16_t v) { append_u8(data, 'Y'); append_le(data, v); ++count; }
    void b(bool v) { append_u8(data, 'C'); append_u8(data, v ? 1 : 0); ++count; }
    void i32(int32_t v) { append_u8(data, 'I'); append_le(data, v); ++count; }
    void f32(float v) { append_u8(data, 'F'); append_le(data, v); ++count; }
    void f64(double v) { append_u8(data, 'D'); append_le(data, v); ++count; }
    void i64(int64_t v) { append_u8(data, 'L'); append_le(data, v); ++count; }
    void str(std::string_view s) {
        append_u8(data, 'S');
        append_le<uint32_t>(data, static_cast<uint32_t>(s.size()));
        append_bytes(data, s.data(), s.size());
        ++count;
    }
    template <class T> void array(char code, const std::vector<T> &values) {
        append_u8(data, static_cast<uint8_t>(code));
        const uint32_t n = static_cast<uint32_t>(values.size());
        append_le<uint32_t>(data, n);
        std::vector<uint8_t> raw_bytes(values.size() * sizeof(T));
        for (size_t i = 0; i < values.size(); ++i) {
            T v = values[i];
            uint8_t tmp[sizeof(T)];
            std::memcpy(tmp, &v, sizeof(T));
            if constexpr (std::endian::native == std::endian::big)
                std::reverse(tmp, tmp + sizeof(T));
            std::memcpy(raw_bytes.data() + i * sizeof(T), tmp, sizeof(T));
        }
        if (n >= 64) {
            std::span<const std::byte> view(
                reinterpret_cast<const std::byte *>(raw_bytes.data()), raw_bytes.size());
            auto compressed = compression::compress(compression::CompressionType::Zlib, view, 1);
            if (compressed && compressed->size() < raw_bytes.size()) {
                append_le<uint32_t>(data, 1u);
                append_le<uint32_t>(data, static_cast<uint32_t>(compressed->size()));
                append_bytes(data, compressed->data(), compressed->size());
                ++count;
                return;
            }
        }
        append_le<uint32_t>(data, 0u);
        append_le<uint32_t>(data, static_cast<uint32_t>(raw_bytes.size()));
        append_bytes(data, raw_bytes.data(), raw_bytes.size());
        ++count;
    }
};

struct BinaryWriter {
    std::vector<uint8_t> out;

    BinaryWriter() {
        out.reserve(64 * 1024);
        append_bytes(out, kHeaderMagic, sizeof(kHeaderMagic));
        append_le<uint32_t>(out, kFbxVersion);
    }

    size_t begin_node(std::string_view name, const FbxProp &props = {}) {
        require(name.size() <= 255, "FBX node name too long");
        const size_t pos = out.size();
        append_le<uint32_t>(out, 0u);
        append_le<uint32_t>(out, props.count);
        append_le<uint32_t>(out, static_cast<uint32_t>(props.data.size()));
        append_u8(out, static_cast<uint8_t>(name.size()));
        append_bytes(out, name.data(), name.size());
        append_bytes(out, props.data.data(), props.data.size());
        return pos;
    }

    void end_node(size_t start_pos, bool has_children) {
        if (has_children) {
            constexpr uint8_t kNullRecord[13]{};
            append_bytes(out, kNullRecord, sizeof(kNullRecord));
        }
        require(out.size() <= kMaxFbxBytes, "FBX file exceeds 2 GiB binary limit",
                ErrorCode::LimitExceeded);
        patch_u32(out, start_pos, static_cast<uint32_t>(out.size()));
    }

    void leaf(std::string_view name, const FbxProp &props) {
        const size_t pos = begin_node(name, props);
        end_node(pos, false);
    }
    void leaf_i32(std::string_view name, int32_t v) { FbxProp p; p.i32(v); leaf(name, p); }
    void leaf_i64(std::string_view name, int64_t v) { FbxProp p; p.i64(v); leaf(name, p); }
    void leaf_f64(std::string_view name, double v) { FbxProp p; p.f64(v); leaf(name, p); }
    void leaf_str(std::string_view name, std::string_view s) { FbxProp p; p.str(s); leaf(name, p); }
    void leaf_d_array(std::string_view name, const std::vector<double> &v) { FbxProp p; p.array('d', v); leaf(name, p); }
    void leaf_f_array(std::string_view name, const std::vector<float> &v) { FbxProp p; p.array('f', v); leaf(name, p); }
    void leaf_i_array(std::string_view name, const std::vector<int32_t> &v) { FbxProp p; p.array('i', v); leaf(name, p); }
    void leaf_l_array(std::string_view name, const std::vector<int64_t> &v) { FbxProp p; p.array('l', v); leaf(name, p); }

    void p70_int(std::string_view name, std::string_view type, std::string_view label,
                 std::string_view flags, int32_t value) {
        FbxProp p; p.str(name); p.str(type); p.str(label); p.str(flags); p.i32(value);
        leaf("P", p);
    }
    void p70_enum(std::string_view name, int32_t value) { p70_int(name, "enum", "", "", value); }
    void p70_double(std::string_view name, std::string_view type, std::string_view label,
                    std::string_view flags, double value) {
        FbxProp p; p.str(name); p.str(type); p.str(label); p.str(flags); p.f64(value);
        leaf("P", p);
    }
    void p70_ktime(std::string_view name, int64_t value) {
        FbxProp p; p.str(name); p.str("KTime"); p.str("Time"); p.str(""); p.i64(value);
        leaf("P", p);
    }
    void p70_vec3(std::string_view name, std::string_view type, std::string_view label,
                  std::string_view flags, std::array<double, 3> v) {
        FbxProp p; p.str(name); p.str(type); p.str(label); p.str(flags);
        p.f64(v[0]); p.f64(v[1]); p.f64(v[2]);
        leaf("P", p);
    }

    void finish() {
        constexpr uint8_t kNullRecord[13]{};
        append_bytes(out, kNullRecord, sizeof(kNullRecord));
        append_bytes(out, kFooterId, sizeof(kFooterId));
        constexpr uint8_t kZero4[4]{};
        append_bytes(out, kZero4, sizeof(kZero4));
        const size_t pad = (16 - (out.size() % 16)) & 15;
        for (size_t i = 0; i < pad; ++i)
            append_u8(out, 0);
        append_le<uint32_t>(out, kFbxVersion);
        out.resize(out.size() + 120, 0);
        append_bytes(out, kFooterMagic, sizeof(kFooterMagic));
        require(out.size() <= kMaxFbxBytes, "FBX file exceeds 2 GiB binary limit",
                ErrorCode::LimitExceeded);
    }
};

struct Connection {
    int64_t child = 0;
    int64_t parent = 0;
    std::string prop; // empty = "OO", non-empty = "OP"
};

struct MaterialDef {
    int64_t id = 0;
    std::string name;
};

struct BoneAttrDef {
    int64_t id = 0;
    int64_t node_id = 0;
    std::string name;
};

struct PreparedMesh {
    int64_t node_id = 0;
    int64_t geom_id = 0;
    const DecodedMesh *mesh = nullptr;
    std::vector<MaterialDef> materials;
    std::vector<int32_t> tri_indices;
    std::vector<int32_t> tri_materials;
    std::array<double, 16> mesh_world = identity_matrix();

    struct Cluster {
        int64_t id = 0;
        int64_t bone_node_id = 0;
        std::string name;
        std::vector<int32_t> indexes;
        std::vector<double> weights;
        std::array<double, 16> transform = identity_matrix();
        std::array<double, 16> transform_link = identity_matrix();
    };
    int64_t skin_id = 0;
    std::vector<Cluster> clusters;

    struct Morph {
        int64_t channel_id = 0;
        int64_t shape_id = 0;
        std::string name;
        double full_weight = 100.0;
        std::vector<int32_t> indexes;
        std::vector<double> deltas;
        std::vector<double> normals;
    };
    int64_t blend_shape_id = 0;
    std::vector<Morph> morphs;
};

struct PreparedAnimCurve {
    int64_t id = 0;
    double default_value = 0.0;
    std::vector<int64_t> times;
    std::vector<float> values;
};

struct PreparedCurveNode {
    int64_t id = 0;
    std::string name; // "T", "R", "S", or "DeformPercent"
    std::vector<std::pair<std::string, double>> props;
    std::vector<PreparedAnimCurve> curves;
};

struct PreparedAnimStack {
    int64_t stack_id = 0;
    int64_t layer_id = 0;
    std::string name;
    int64_t stop_time = 0;
    std::vector<PreparedCurveNode> curve_nodes;
};

void compute_world_matrices(std::vector<FbxNode> &nodes) {
    std::vector<uint8_t> state(nodes.size(), 0);
    auto eval = [&](auto &&self, size_t idx) -> std::array<double, 16> {
        if (state[idx] == 2)
            return nodes[idx].world_matrix;
        if (state[idx] == 1)
            return FbxExporter::trs_to_matrix(nodes[idx].translation, nodes[idx].rotation_deg,
                                              nodes[idx].scale);
        state[idx] = 1;
        auto local = FbxExporter::trs_to_matrix(nodes[idx].translation, nodes[idx].rotation_deg,
                                                nodes[idx].scale);
        const int p = nodes[idx].parent;
        if (p >= 0 && static_cast<size_t>(p) < nodes.size() && static_cast<size_t>(p) != idx) {
            nodes[idx].world_matrix = FbxExporter::multiply_matrix(self(self, size_t(p)), local);
        } else {
            nodes[idx].world_matrix = local;
        }
        state[idx] = 2;
        return nodes[idx].world_matrix;
    };
    for (size_t i = 0; i < nodes.size(); ++i)
        eval(eval, i);
}

void write_header_extension(BinaryWriter &w) {
    const size_t ext = w.begin_node("FBXHeaderExtension");
    w.leaf_i32("FBXHeaderVersion", 1003);
    w.leaf_i32("FBXVersion", static_cast<int32_t>(kFbxVersion));
    w.leaf_i32("EncryptionType", 0);
    {
        const size_t ts = w.begin_node("CreationTimeStamp");
        w.leaf_i32("Version", 1000);
        w.leaf_i32("Year", 2026);
        w.leaf_i32("Month", 1);
        w.leaf_i32("Day", 1);
        w.leaf_i32("Hour", 0);
        w.leaf_i32("Minute", 0);
        w.leaf_i32("Second", 0);
        w.leaf_i32("Millisecond", 0);
        w.end_node(ts, true);
    }
    w.leaf_str("Creator", "AssetStudio Native FBX Exporter");
    w.end_node(ext, true);
}

void write_global_settings(BinaryWriter &w, bool is_60fps) {
    const size_t gs = w.begin_node("GlobalSettings");
    w.leaf_i32("Version", 1000);
    {
        const size_t p70 = w.begin_node("Properties70");
        w.p70_int("UpAxis", "int", "Integer", "", 1);
        w.p70_int("UpAxisSign", "int", "Integer", "", 1);
        w.p70_int("FrontAxis", "int", "Integer", "", 2);
        w.p70_int("FrontAxisSign", "int", "Integer", "", 1);
        w.p70_int("CoordAxis", "int", "Integer", "", 0);
        w.p70_int("CoordAxisSign", "int", "Integer", "", 1);
        w.p70_int("OriginalUpAxis", "int", "Integer", "", 1);
        w.p70_int("OriginalUpAxisSign", "int", "Integer", "", 1);
        w.p70_double("UnitScaleFactor", "double", "Number", "", 100.0);
        w.p70_double("OriginalUnitScaleFactor", "double", "Number", "", 100.0);
        w.p70_enum("TimeMode", is_60fps ? 10 : 6); // 10=eFrames60, 6=eFrames30
        w.end_node(p70, true);
    }
    w.end_node(gs, true);
}

void write_documents(BinaryWriter &w, int64_t doc_id, std::string_view name,
                     std::string_view active_anim_stack) {
    const size_t docs = w.begin_node("Documents");
    w.leaf_i32("Count", 1);
    {
        FbxProp dp;
        dp.i64(doc_id);
        dp.str(name);
        dp.str("Scene");
        const size_t doc = w.begin_node("Document", dp);
        {
            const size_t p70 = w.begin_node("Properties70");
            FbxProp src;
            src.str("SourceObject"); src.str("object"); src.str(""); src.str("");
            w.leaf("P", src);
            FbxProp anim;
            anim.str("ActiveAnimStackName"); anim.str("KString"); anim.str(""); anim.str("");
            anim.str(active_anim_stack);
            w.leaf("P", anim);
            w.end_node(p70, true);
        }
        w.leaf_i64("RootNode", 0);
        w.end_node(doc, true);
    }
    w.end_node(docs, true);
}

void write_definition_entry(BinaryWriter &w, std::string_view type, int32_t count) {
    if (count <= 0)
        return;
    FbxProp p;
    p.str(type);
    const size_t ot = w.begin_node("ObjectType", p);
    w.leaf_i32("Count", count);
    w.end_node(ot, true);
}

std::vector<FbxKeyframeVec3> sort_dedup_vec3(std::vector<FbxKeyframeVec3> keys) {
    std::stable_sort(keys.begin(), keys.end(),
                     [](const auto &a, const auto &b) { return a.time < b.time; });
    std::vector<FbxKeyframeVec3> out;
    out.reserve(keys.size());
    for (const auto &k : keys) {
        if (!std::isfinite(k.time) || !is_finite_vec3(k.value))
            continue;
        const int64_t t = to_fbx_time(k.time);
        if (!out.empty() && to_fbx_time(out.back().time) == t)
            out.back() = k;
        else
            out.push_back(k);
    }
    return out;
}

std::vector<FbxKeyframeScalar> sort_dedup_scalar(std::vector<FbxKeyframeScalar> keys) {
    std::stable_sort(keys.begin(), keys.end(),
                     [](const auto &a, const auto &b) { return a.time < b.time; });
    std::vector<FbxKeyframeScalar> out;
    out.reserve(keys.size());
    for (const auto &k : keys) {
        if (!std::isfinite(k.time) || !std::isfinite(k.value))
            continue;
        const int64_t t = to_fbx_time(k.time);
        if (!out.empty() && to_fbx_time(out.back().time) == t)
            out.back() = k;
        else
            out.push_back(k);
    }
    return out;
}

} // namespace

std::array<double, 3> FbxExporter::quat_to_euler_xyz_deg(std::array<double, 4> xyzw) {
    double x = xyzw[0], y = xyzw[1], z = xyzw[2], w = xyzw[3];
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (!std::isfinite(n) || n < 1e-12)
        return {0.0, 0.0, 0.0};
    x /= n; y /= n; z /= n; w /= n;

    const double r00 = 1.0 - 2.0 * (y * y + z * z);
    const double r10 = 2.0 * (x * y + z * w);
    const double r20 = 2.0 * (x * z - y * w);
    const double r21 = 2.0 * (y * z + x * w);
    const double r22 = 1.0 - 2.0 * (x * x + y * y);
    const double r01 = 2.0 * (x * y - z * w);
    const double r11 = 1.0 - 2.0 * (x * x + z * z);

    const double sin_y = std::clamp(-r20, -1.0, 1.0);
    const double ry = std::asin(sin_y);
    double rx = 0.0, rz = 0.0;
    if (std::abs(sin_y) < 0.999999) {
        rx = std::atan2(r21, r22);
        rz = std::atan2(r10, r00);
    } else {
        rx = 0.0;
        rz = std::atan2(-r01, r11);
    }
    return {rx * kRadToDeg, ry * kRadToDeg, rz * kRadToDeg};
}

std::array<double, 16> FbxExporter::trs_to_matrix(std::array<double, 3> t,
                                                  std::array<double, 3> r_deg,
                                                  std::array<double, 3> s) {
    const double rx = r_deg[0] * kDegToRad;
    const double ry = r_deg[1] * kDegToRad;
    const double rz = r_deg[2] * kDegToRad;
    const double cx = std::cos(rx), sx = std::sin(rx);
    const double cy = std::cos(ry), sy = std::sin(ry);
    const double cz = std::cos(rz), sz = std::sin(rz);

    const double r00 = cz * cy, r10 = sz * cy, r20 = -sy;
    const double r01 = cz * sy * sx - sz * cx, r11 = sz * sy * sx + cz * cx, r21 = cy * sx;
    const double r02 = cz * sy * cx + sz * sx, r12 = sz * sy * cx - cz * sx, r22 = cy * cx;

    return {r00 * s[0], r10 * s[0], r20 * s[0], 0.0,
            r01 * s[1], r11 * s[1], r21 * s[1], 0.0,
            r02 * s[2], r12 * s[2], r22 * s[2], 0.0,
            t[0],       t[1],       t[2],       1.0};
}

std::array<double, 16> FbxExporter::multiply_matrix(const std::array<double, 16> &a,
                                                    const std::array<double, 16> &b) {
    std::array<double, 16> out{};
    for (size_t col = 0; col < 4; ++col) {
        for (size_t row = 0; row < 4; ++row) {
            double sum = 0.0;
            for (size_t k = 0; k < 4; ++k)
                sum += a[k * 4 + row] * b[col * 4 + k];
            out[col * 4 + row] = sum;
        }
    }
    return out;
}

core::Result<std::array<double, 16>> FbxExporter::invert_matrix(const std::array<double, 16> &m) {
    return checked([&] {
        double rows[4][8]{};
        for (size_t r = 0; r < 4; ++r) {
            for (size_t c = 0; c < 4; ++c)
                rows[r][c] = m[c * 4 + r];
            rows[r][4 + r] = 1.0;
        }
        for (size_t i = 0; i < 4; ++i) {
            size_t pivot = i;
            for (size_t r = i + 1; r < 4; ++r)
                if (std::abs(rows[r][i]) > std::abs(rows[pivot][i]))
                    pivot = r;
            if (pivot != i)
                std::swap(rows[i], rows[pivot]);
            const double scale = rows[i][i];
            require(std::isfinite(scale) && std::abs(scale) > 1e-15, "Singular matrix");
            for (double &x : rows[i])
                x /= scale;
            for (size_t r = 0; r < 4; ++r) {
                if (r == i)
                    continue;
                const double factor = rows[r][i];
                for (size_t c = 0; c < 8; ++c)
                    rows[r][c] -= factor * rows[i][c];
            }
        }
        std::array<double, 16> out{};
        for (size_t c = 0; c < 4; ++c)
            for (size_t r = 0; r < 4; ++r)
                out[c * 4 + r] = rows[r][4 + c];
        require(is_finite_matrix(out), "Non-finite inverted matrix");
        return out;
    });
}

void FbxExporter::decompose_trs(const std::array<double, 16> &m, std::array<double, 3> &t,
                                std::array<double, 3> &r_deg, std::array<double, 3> &s) {
    t = {m[12], m[13], m[14]};
    auto len3 = [](double x, double y, double z) { return std::sqrt(x * x + y * y + z * z); };
    double sx = len3(m[0], m[1], m[2]);
    double sy = len3(m[4], m[5], m[6]);
    double sz = len3(m[8], m[9], m[10]);
    if (sx < 1e-12) sx = 1.0;
    if (sy < 1e-12) sy = 1.0;
    if (sz < 1e-12) sz = 1.0;

    double r00 = m[0] / sx, r10 = m[1] / sx, r20 = m[2] / sx;
    double r01 = m[4] / sy, r11 = m[5] / sy, r21 = m[6] / sy;
    double r02 = m[8] / sz, r12 = m[9] / sz, r22 = m[10] / sz;

    const double det = r00 * (r11 * r22 - r12 * r21) - r01 * (r10 * r22 - r12 * r20) +
                       r02 * (r10 * r21 - r11 * r20);
    if (det < 0.0) {
        sx = -sx; r00 = -r00; r10 = -r10; r20 = -r20;
    }
    s = {sx, sy, sz};

    const double sin_y = std::clamp(-r20, -1.0, 1.0);
    const double ry = std::asin(sin_y);
    double rx = 0.0, rz = 0.0;
    if (std::abs(sin_y) < 0.999999) {
        rx = std::atan2(r21, r22);
        rz = std::atan2(r10, r00);
    } else {
        rx = 0.0;
        rz = std::atan2(-r01, r11);
    }
    r_deg = {rx * kRadToDeg, ry * kRadToDeg, rz * kRadToDeg};
}

core::Result<std::vector<uint8_t>> FbxExporter::export_mesh(const DecodedMesh &mesh) {
    return checked([&] {
        FbxScene scene;
        scene.name = mesh.name.empty() ? "Mesh" : mesh.name;
        FbxNode mesh_node;
        mesh_node.name = scene.name;
        scene.nodes.push_back(std::move(mesh_node));
        FbxMeshBinding binding;
        binding.node_index = 0;
        binding.mesh = mesh;
        if (!mesh.bind_poses.empty() && !mesh.joints.empty() && !mesh.weights.empty()) {
            binding.bone_nodes.reserve(mesh.bind_poses.size());
            for (size_t b = 0; b < mesh.bind_poses.size(); ++b) {
                auto inv = invert_matrix(float_to_double_matrix(mesh.bind_poses[b]));
                if (!inv) {
                    binding.bone_nodes.push_back(-1);
                    continue;
                }
                FbxNode joint;
                joint.name = "Joint_" + std::to_string(b);
                joint.is_bone = true;
                decompose_trs(*inv, joint.translation, joint.rotation_deg, joint.scale);
                joint.world_matrix = *inv;
                binding.bone_nodes.push_back(static_cast<int>(scene.nodes.size()));
                scene.nodes.push_back(std::move(joint));
            }
        }
        scene.meshes.push_back(std::move(binding));
        return take(export_scene(scene));
    });
}

core::Result<std::vector<uint8_t>> FbxExporter::export_scene(const FbxScene &input_scene) {
    return checked([&] {
        require(!input_scene.meshes.empty() ||
                    (!input_scene.nodes.empty() && !input_scene.animations.empty()),
                "FBX scene has no meshes or animations");

        std::vector<FbxNode> nodes = input_scene.nodes;
        for (auto &n : nodes) {
            if (!is_finite_vec3(n.translation)) n.translation = {0.0, 0.0, 0.0};
            if (!is_finite_vec3(n.rotation_deg)) n.rotation_deg = {0.0, 0.0, 0.0};
            if (!is_finite_vec3(n.scale)) n.scale = {1.0, 1.0, 1.0};
        }

        std::vector<int> mesh_node_indices;
        std::vector<std::vector<int>> resolved_bone_nodes;
        mesh_node_indices.reserve(input_scene.meshes.size());
        resolved_bone_nodes.reserve(input_scene.meshes.size());

        for (size_t mi = 0; mi < input_scene.meshes.size(); ++mi) {
            const auto &b = input_scene.meshes[mi];
            const auto &m = b.mesh;
            require(!m.positions.empty() && m.positions.size() <= (1u << 20),
                    "Invalid mesh vertex count for FBX export");
            int node_idx = b.node_index;
            if (node_idx < 0 || static_cast<size_t>(node_idx) >= nodes.size()) {
                FbxNode mn;
                mn.name = m.name.empty() ? ("Mesh_" + std::to_string(mi)) : m.name;
                node_idx = static_cast<int>(nodes.size());
                nodes.push_back(std::move(mn));
            }
            mesh_node_indices.push_back(node_idx);

            std::vector<int> bones(m.bind_poses.size(), -1);
            for (size_t bi = 0; bi < m.bind_poses.size(); ++bi) {
                if (bi < b.bone_nodes.size() && b.bone_nodes[bi] >= 0 &&
                    static_cast<size_t>(b.bone_nodes[bi]) < nodes.size()) {
                    bones[bi] = b.bone_nodes[bi];
                    nodes[size_t(bones[bi])].is_bone = true;
                }
            }
            resolved_bone_nodes.push_back(std::move(bones));
        }

        compute_world_matrices(nodes);

        int64_t next_id = 100000;
        const int64_t doc_id = next_id++;
        std::vector<int64_t> node_ids(nodes.size());
        for (size_t i = 0; i < nodes.size(); ++i)
            node_ids[i] = next_id++;

        std::unordered_set<int> mesh_node_set(mesh_node_indices.begin(), mesh_node_indices.end());
        std::vector<uint8_t> direct_bone(nodes.size(), 0);
        for (size_t i = 0; i < nodes.size(); ++i)
            direct_bone[i] = nodes[i].is_bone ? 1 : 0;
        // Match AsFbxSetJointsNode_BoneInPath: promote immediate parent of each skin bone
        // to LimbNode, but never promote a top-level root (parent < 0) or a mesh node.
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (!direct_bone[i])
                continue;
            const int p = nodes[i].parent;
            if (p >= 0 && static_cast<size_t>(p) < nodes.size() && static_cast<size_t>(p) != i &&
                !mesh_node_set.contains(p) && nodes[static_cast<size_t>(p)].parent >= 0) {
                nodes[static_cast<size_t>(p)].is_bone = true;
            }
        }
        // Close any multi-hop unskinned gap between two bones so a skeleton never splits.
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (!nodes[i].is_bone)
                continue;
            int anc = nodes[i].parent;
            size_t hops = 0;
            bool found_bone_anc = false;
            while (anc >= 0 && static_cast<size_t>(anc) < nodes.size() && hops < nodes.size()) {
                if (nodes[static_cast<size_t>(anc)].is_bone) {
                    found_bone_anc = true;
                    break;
                }
                const int next = nodes[static_cast<size_t>(anc)].parent;
                if (next == anc)
                    break;
                anc = next;
                ++hops;
            }
            if (found_bone_anc) {
                int cur = nodes[i].parent;
                size_t fill_hops = 0;
                while (cur != anc && cur >= 0 && static_cast<size_t>(cur) < nodes.size() &&
                       fill_hops < nodes.size()) {
                    if (!mesh_node_set.contains(cur))
                        nodes[static_cast<size_t>(cur)].is_bone = true;
                    const int next = nodes[static_cast<size_t>(cur)].parent;
                    if (next == cur)
                        break;
                    cur = next;
                    ++fill_hops;
                }
            }
        }
        std::vector<BoneAttrDef> bone_attrs;
        std::vector<Connection> connections;
        for (size_t i = 0; i < nodes.size(); ++i) {
            const int64_t parent_id =
                (nodes[i].parent >= 0 && static_cast<size_t>(nodes[i].parent) < nodes.size() &&
                 static_cast<size_t>(nodes[i].parent) != i)
                    ? node_ids[size_t(nodes[i].parent)]
                    : 0;
            connections.push_back({node_ids[i], parent_id, {}});
            if (nodes[i].is_bone && !mesh_node_set.contains(static_cast<int>(i))) {
                const int64_t attr_id = next_id++;
                bone_attrs.push_back(
                    {attr_id, node_ids[i], sanitize_fbx_name(nodes[i].name, "Bone")});
                connections.push_back({attr_id, node_ids[i], {}});
            }
        }

        std::vector<PreparedMesh> prepared;
        prepared.reserve(input_scene.meshes.size());
        std::vector<int64_t> pose_node_ids;
        std::unordered_set<int64_t> pose_node_seen;
        auto add_pose_node = [&](int64_t id) {
            if (pose_node_seen.insert(id).second)
                pose_node_ids.push_back(id);
        };
        std::unordered_map<int64_t, std::array<double, 16>> pose_matrices;
        for (size_t i = 0; i < nodes.size(); ++i)
            pose_matrices[node_ids[i]] = nodes[i].world_matrix;

        int32_t total_materials = 0;
        int32_t total_deformers = 0;
        int32_t total_geometries = 0;
        std::unordered_map<int64_t, int64_t> mesh_node_geom;
        std::unordered_map<std::string, int64_t> shape_channel_ids;

        for (size_t mi = 0; mi < input_scene.meshes.size(); ++mi) {
            const auto &binding = input_scene.meshes[mi];
            const auto &m = binding.mesh;
            PreparedMesh pm;
            pm.node_id = node_ids[size_t(mesh_node_indices[mi])];
            pm.geom_id = next_id++;
            pm.mesh = &m;
            pm.mesh_world = nodes[size_t(mesh_node_indices[mi])].world_matrix;
            mesh_node_geom[pm.node_id] = pm.geom_id;
            connections.push_back({pm.geom_id, pm.node_id, {}});
            ++total_geometries;

            const size_t prim_count = m.primitives.size();
            pm.materials.reserve(prim_count);
            for (size_t pi = 0; pi < prim_count; ++pi) {
                std::string mname;
                if (pi < binding.materials.size() && !binding.materials[pi].empty())
                    mname = binding.materials[pi];
                else if (!m.primitives[pi].material.empty())
                    mname = m.primitives[pi].material;
                else
                    mname = "Material_" + std::to_string(pi);
                const int64_t mat_id = next_id++;
                pm.materials.push_back({mat_id, sanitize_fbx_name(mname, "Material")});
                connections.push_back({mat_id, pm.node_id, {}});
                ++total_materials;
            }

            const size_t vcount = m.positions.size();
            for (size_t pi = 0; pi < prim_count; ++pi) {
                const auto &prim = m.primitives[pi];
                if (prim.mode != 4)
                    continue;
                for (size_t k = 0; k + 2 < prim.indices.size(); k += 3) {
                    const uint32_t i0 = prim.indices[k];
                    const uint32_t i1 = prim.indices[k + 1];
                    const uint32_t i2 = prim.indices[k + 2];
                    if (i0 >= vcount || i1 >= vcount || i2 >= vcount)
                        continue;
                    pm.tri_indices.push_back(static_cast<int32_t>(i0));
                    pm.tri_indices.push_back(static_cast<int32_t>(i1));
                    pm.tri_indices.push_back(~static_cast<int32_t>(i2));
                    pm.tri_materials.push_back(static_cast<int32_t>(pi));
                }
            }
            require(!pm.tri_indices.empty(), "Mesh has no triangle faces for FBX export");

            const bool has_skin = !m.joints.empty() && m.joints.size() == vcount &&
                                  !m.weights.empty() && m.weights.size() == vcount &&
                                  !m.bind_poses.empty();
            if (has_skin) {
                const size_t bone_count = m.bind_poses.size();
                std::vector<std::unordered_map<uint32_t, double>> per_bone(bone_count);
                for (size_t vi = 0; vi < vcount; ++vi) {
                    const auto &j = m.joints[vi];
                    const auto &w = m.weights[vi];
                    for (size_t k = 0; k < 4; ++k) {
                        const double weight = static_cast<double>(w[k]);
                        const size_t bi = j[k];
                        if (weight > 0.0 && std::isfinite(weight) && bi < bone_count)
                            per_bone[bi][static_cast<uint32_t>(vi)] += weight;
                    }
                }

                auto &mapped = resolved_bone_nodes[mi];
                for (size_t bi = 0; bi < bone_count; ++bi) {
                    if (per_bone[bi].empty())
                        continue;
                    const auto bind_pose = float_to_double_matrix(m.bind_poses[bi]);
                    auto inv_bind = invert_matrix(bind_pose);
                    if (!inv_bind)
                        continue;
                    const auto link_matrix = multiply_matrix(pm.mesh_world, *inv_bind);

                    int bnode_idx = mapped[bi];
                    if (bnode_idx < 0 || static_cast<size_t>(bnode_idx) >= nodes.size()) {
                        FbxNode joint;
                        joint.name = "Joint_" + std::to_string(bi);
                        joint.parent = -1;
                        joint.is_bone = true;
                        decompose_trs(link_matrix, joint.translation, joint.rotation_deg,
                                      joint.scale);
                        joint.world_matrix = link_matrix;
                        const int64_t new_node_id = next_id++;
                        const int64_t attr_id = next_id++;
                        nodes.push_back(joint);
                        node_ids.push_back(new_node_id);
                        pose_matrices[new_node_id] = link_matrix;
                        bone_attrs.push_back({attr_id, new_node_id, joint.name});
                        connections.push_back({new_node_id, 0, {}});
                        connections.push_back({attr_id, new_node_id, {}});
                        bnode_idx = static_cast<int>(nodes.size() - 1);
                        mapped[bi] = bnode_idx;
                    }

                    PreparedMesh::Cluster cluster;
                    cluster.id = next_id++;
                    cluster.bone_node_id = node_ids[size_t(bnode_idx)];
                    cluster.name = sanitize_fbx_name(nodes[size_t(bnode_idx)].name, "Bone");
                    // FBX binary Cluster.Transform = inv(TransformLink) * mesh_world == bind_pose
                    cluster.transform = bind_pose;
                    cluster.transform_link = link_matrix;

                    std::vector<uint32_t> sorted_verts;
                    sorted_verts.reserve(per_bone[bi].size());
                    for (const auto &kv : per_bone[bi])
                        sorted_verts.push_back(kv.first);
                    std::sort(sorted_verts.begin(), sorted_verts.end());
                    cluster.indexes.reserve(sorted_verts.size());
                    cluster.weights.reserve(sorted_verts.size());
                    for (uint32_t vi : sorted_verts) {
                        cluster.indexes.push_back(static_cast<int32_t>(vi));
                        cluster.weights.push_back(per_bone[bi].at(vi));
                    }
                    pm.clusters.push_back(std::move(cluster));
                    add_pose_node(node_ids[size_t(bnode_idx)]);
                }

                if (!pm.clusters.empty()) {
                    pm.skin_id = next_id++;
                    ++total_deformers;
                    connections.push_back({pm.skin_id, pm.geom_id, {}});
                    for (const auto &cl : pm.clusters) {
                        ++total_deformers;
                        connections.push_back({cl.id, pm.skin_id, {}});
                        connections.push_back({cl.bone_node_id, cl.id, {}});
                    }
                    add_pose_node(pm.node_id);
                }
            }

            if (!m.morph_targets.empty()) {
                for (size_t ti = 0; ti < m.morph_targets.size(); ++ti) {
                    const auto &mt = m.morph_targets[ti];
                    if (mt.positions.size() != vcount)
                        continue;
                    PreparedMesh::Morph mp;
                    mp.name = sanitize_fbx_name(mt.name, "Shape_" + std::to_string(ti));
                    mp.full_weight = std::isfinite(mt.full_weight) ? mt.full_weight : 100.0;
                    const bool has_n = mt.normals.size() == vcount;
                    for (size_t vi = 0; vi < vcount; ++vi) {
                        const auto &dp = mt.positions[vi];
                        const bool pn = std::abs(dp[0]) > 1e-7f || std::abs(dp[1]) > 1e-7f ||
                                        std::abs(dp[2]) > 1e-7f;
                        const bool nn = has_n && (std::abs(mt.normals[vi][0]) > 1e-7f ||
                                                  std::abs(mt.normals[vi][1]) > 1e-7f ||
                                                  std::abs(mt.normals[vi][2]) > 1e-7f);
                        if (!pn && !nn)
                            continue;
                        mp.indexes.push_back(static_cast<int32_t>(vi));
                        mp.deltas.push_back(dp[0]);
                        mp.deltas.push_back(dp[1]);
                        mp.deltas.push_back(dp[2]);
                        if (has_n) {
                            mp.normals.push_back(mt.normals[vi][0]);
                            mp.normals.push_back(mt.normals[vi][1]);
                            mp.normals.push_back(mt.normals[vi][2]);
                        }
                    }
                    if (mp.indexes.empty())
                        continue;
                    mp.channel_id = next_id++;
                    mp.shape_id = next_id++;
                    shape_channel_ids[std::to_string(mi) + "|" + mp.name] = mp.channel_id;
                    pm.morphs.push_back(std::move(mp));
                }
                if (!pm.morphs.empty()) {
                    pm.blend_shape_id = next_id++;
                    ++total_deformers;
                    connections.push_back({pm.blend_shape_id, pm.geom_id, {}});
                    for (const auto &mp : pm.morphs) {
                        ++total_deformers;
                        ++total_geometries;
                        connections.push_back({mp.channel_id, pm.blend_shape_id, {}});
                        connections.push_back({mp.shape_id, mp.channel_id, {}});
                    }
                }
            }

            prepared.push_back(std::move(pm));
        }

        // Prepare AnimationStacks / Layers / CurveNodes / Curves
        std::vector<PreparedAnimStack> anim_stacks;
        std::unordered_set<std::string> used_stack_names;
        int32_t total_curve_nodes = 0;
        int32_t total_curves = 0;
        bool is_60fps = false;

        if (!input_scene.animations.empty()) {
            is_60fps = input_scene.animations.front().sample_rate >= 55.0;
            anim_stacks.reserve(input_scene.animations.size());
            for (size_t ci = 0; ci < input_scene.animations.size(); ++ci) {
                const auto &clip = input_scene.animations[ci];
                std::string sname = sanitize_fbx_name(clip.name, "Take_" + std::to_string(ci));
                if (!used_stack_names.insert(sname).second) {
                    for (size_t suffix = 1;; ++suffix) {
                        std::string candidate = sname + "_" + std::to_string(suffix);
                        if (used_stack_names.insert(candidate).second) {
                            sname = std::move(candidate);
                            break;
                        }
                    }
                }

                PreparedAnimStack st;
                st.stack_id = next_id++;
                st.layer_id = next_id++;
                st.name = std::move(sname);
                double max_t = std::max(0.0, std::isfinite(clip.duration) ? clip.duration : 0.0);

                auto add_vec3_channel = [&](int node_idx, const char *node_name,
                                            const char *target_prop,
                                            const std::array<double, 3> &rest,
                                            const std::vector<FbxKeyframeVec3> &raw_keys) {
                    if (raw_keys.empty() || node_idx < 0 ||
                        static_cast<size_t>(node_idx) >= node_ids.size())
                        return;
                    auto keys = sort_dedup_vec3(raw_keys);
                    if (keys.empty())
                        return;
                    max_t = std::max(max_t, keys.back().time);

                    PreparedCurveNode cn;
                    cn.id = next_id++;
                    cn.name = node_name;
                    cn.props = {{"d|X", rest[0]}, {"d|Y", rest[1]}, {"d|Z", rest[2]}};
                    static constexpr const char *kAxisProps[3] = {"d|X", "d|Y", "d|Z"};

                    connections.push_back({cn.id, st.layer_id, {}});
                    connections.push_back({cn.id, node_ids[size_t(node_idx)], target_prop});
                    ++total_curve_nodes;

                    cn.curves.resize(3);
                    for (size_t axis = 0; axis < 3; ++axis) {
                        auto &cv = cn.curves[axis];
                        cv.id = next_id++;
                        cv.default_value = rest[axis];
                        cv.times.reserve(keys.size());
                        cv.values.reserve(keys.size());
                        for (const auto &k : keys) {
                            cv.times.push_back(to_fbx_time(k.time));
                            cv.values.push_back(static_cast<float>(k.value[axis]));
                        }
                        connections.push_back({cv.id, cn.id, kAxisProps[axis]});
                        ++total_curves;
                    }
                    st.curve_nodes.push_back(std::move(cn));
                };

                for (const auto &tr : clip.tracks) {
                    if (tr.node_index < 0 || static_cast<size_t>(tr.node_index) >= nodes.size())
                        continue;
                    const auto &rest = nodes[size_t(tr.node_index)];
                    add_vec3_channel(tr.node_index, "T", "Lcl Translation", rest.translation,
                                     tr.translations);
                    add_vec3_channel(tr.node_index, "R", "Lcl Rotation", rest.rotation_deg,
                                     tr.rotations_deg);
                    add_vec3_channel(tr.node_index, "S", "Lcl Scaling", rest.scale, tr.scales);
                }

                for (const auto &bs : clip.blend_shapes) {
                    if (bs.weights.empty() || bs.mesh_index < 0)
                        continue;
                    auto it = shape_channel_ids.find(
                        std::to_string(bs.mesh_index) + "|" +
                        sanitize_fbx_name(bs.channel_name, "Shape"));
                    if (it == shape_channel_ids.end())
                        continue;
                    auto keys = sort_dedup_scalar(bs.weights);
                    if (keys.empty())
                        continue;
                    max_t = std::max(max_t, keys.back().time);

                    PreparedCurveNode cn;
                    cn.id = next_id++;
                    cn.name = "DeformPercent";
                    cn.props = {{"d|DeformPercent", 0.0}};
                    connections.push_back({cn.id, st.layer_id, {}});
                    connections.push_back({cn.id, it->second, "DeformPercent"});
                    ++total_curve_nodes;

                    PreparedAnimCurve cv;
                    cv.id = next_id++;
                    cv.default_value = 0.0;
                    cv.times.reserve(keys.size());
                    cv.values.reserve(keys.size());
                    for (const auto &k : keys) {
                        cv.times.push_back(to_fbx_time(k.time));
                        cv.values.push_back(static_cast<float>(k.value));
                    }
                    connections.push_back({cv.id, cn.id, "d|DeformPercent"});
                    ++total_curves;
                    cn.curves.push_back(std::move(cv));
                    st.curve_nodes.push_back(std::move(cn));
                }

                if (st.curve_nodes.empty())
                    continue;
                st.stop_time = to_fbx_time(max_t);
                connections.push_back({st.layer_id, st.stack_id, {}});
                anim_stacks.push_back(std::move(st));
            }
        }

        const bool any_bone =
            std::any_of(nodes.begin(), nodes.end(), [](const FbxNode &n) { return n.is_bone; });
        if (!pose_node_ids.empty() || any_bone) {
            for (size_t i = 0; i < nodes.size(); ++i)
                add_pose_node(node_ids[i]);
        }

        const bool has_pose = !pose_node_ids.empty();
        const int64_t pose_id = has_pose ? next_id++ : 0;

        BinaryWriter w;
        write_header_extension(w);
        write_global_settings(w, is_60fps);
        write_documents(w, doc_id, sanitize_fbx_name(input_scene.name, "Scene"),
                        anim_stacks.empty() ? std::string_view{} : anim_stacks.front().name);

        {
            const size_t refs = w.begin_node("References");
            w.end_node(refs, true);
        }

        {
            const size_t defs = w.begin_node("Definitions");
            w.leaf_i32("Version", 100);
            const int32_t anim_count = static_cast<int32_t>(anim_stacks.size());
            const int32_t total_objs = 1 + static_cast<int32_t>(nodes.size()) +
                                       static_cast<int32_t>(bone_attrs.size()) + total_geometries +
                                       total_materials + total_deformers + (has_pose ? 1 : 0) +
                                       anim_count * 2 + total_curve_nodes + total_curves;
            w.leaf_i32("Count", total_objs);
            write_definition_entry(w, "GlobalSettings", 1);
            write_definition_entry(w, "NodeAttribute", static_cast<int32_t>(bone_attrs.size()));
            write_definition_entry(w, "Model", static_cast<int32_t>(nodes.size()));
            write_definition_entry(w, "Geometry", total_geometries);
            write_definition_entry(w, "Material", total_materials);
            write_definition_entry(w, "Deformer", total_deformers);
            write_definition_entry(w, "Pose", has_pose ? 1 : 0);
            write_definition_entry(w, "AnimationStack", anim_count);
            write_definition_entry(w, "AnimationLayer", anim_count);
            write_definition_entry(w, "AnimationCurveNode", total_curve_nodes);
            write_definition_entry(w, "AnimationCurve", total_curves);
            w.end_node(defs, true);
        }

        {
            const size_t objs = w.begin_node("Objects");

            for (const auto &attr : bone_attrs) {
                FbxProp ap;
                ap.i64(attr.id);
                ap.str(fbx_obj_name(attr.name, "NodeAttribute"));
                ap.str("LimbNode");
                const size_t na = w.begin_node("NodeAttribute", ap);
                w.leaf_str("TypeFlags", "Skeleton");
                {
                    const size_t p70 = w.begin_node("Properties70");
                    w.p70_double("Size", "double", "Number", "", 1.0);
                    w.end_node(p70, true);
                }
                w.end_node(na, true);
            }

            for (size_t i = 0; i < nodes.size(); ++i) {
                const auto &n = nodes[i];
                const int64_t nid = node_ids[i];
                const bool is_mesh = mesh_node_geom.contains(nid);
                const char *subtype = is_mesh ? "Mesh" : (n.is_bone ? "LimbNode" : "Null");
                FbxProp mp;
                mp.i64(nid);
                mp.str(fbx_obj_name(sanitize_fbx_name(n.name, subtype), "Model"));
                mp.str(subtype);
                const size_t model = w.begin_node("Model", mp);
                w.leaf_i32("Version", 232);
                {
                    const size_t p70 = w.begin_node("Properties70");
                    w.p70_enum("RotationOrder", 0);
                    w.p70_enum("InheritType", 1);
                    w.p70_vec3("Lcl Translation", "Lcl Translation", "", "A", n.translation);
                    w.p70_vec3("Lcl Rotation", "Lcl Rotation", "", "A", n.rotation_deg);
                    w.p70_vec3("Lcl Scaling", "Lcl Scaling", "", "A", n.scale);
                    w.end_node(p70, true);
                }
                w.leaf_str("Shading", "Y");
                w.leaf_str("Culling", "CullingOff");
                w.end_node(model, true);
            }

            for (const auto &pm : prepared) {
                const auto &m = *pm.mesh;
                const size_t vcount = m.positions.size();
                {
                    FbxProp gp;
                    gp.i64(pm.geom_id);
                    gp.str(fbx_obj_name(sanitize_fbx_name(m.name, "Mesh"), "Geometry"));
                    gp.str("Mesh");
                    const size_t geom = w.begin_node("Geometry", gp);
                    w.leaf_i32("GeometryVersion", 124);

                    std::vector<double> verts;
                    verts.reserve(vcount * 3);
                    for (const auto &p : m.positions) {
                        verts.push_back(p[0]); verts.push_back(p[1]); verts.push_back(p[2]);
                    }
                    w.leaf_d_array("Vertices", verts);
                    w.leaf_i_array("PolygonVertexIndex", pm.tri_indices);

                    const bool has_normals = m.normals.size() == vcount;
                    if (has_normals) {
                        FbxProp lp; lp.i32(0);
                        const size_t ln = w.begin_node("LayerElementNormal", lp);
                        w.leaf_i32("Version", 101);
                        w.leaf_str("Name", "");
                        w.leaf_str("MappingInformationType", "ByVertice");
                        w.leaf_str("ReferenceInformationType", "Direct");
                        std::vector<double> norms; norms.reserve(vcount * 3);
                        for (const auto &nv : m.normals) {
                            norms.push_back(nv[0]); norms.push_back(nv[1]); norms.push_back(nv[2]);
                        }
                        w.leaf_d_array("Normals", norms);
                        w.end_node(ln, true);
                    }

                    const bool has_tangents = m.tangents.size() == vcount;
                    if (has_tangents) {
                        FbxProp lp; lp.i32(0);
                        const size_t lt = w.begin_node("LayerElementTangent", lp);
                        w.leaf_i32("Version", 101);
                        w.leaf_str("Name", "");
                        w.leaf_str("MappingInformationType", "ByVertice");
                        w.leaf_str("ReferenceInformationType", "Direct");
                        std::vector<double> tans; tans.reserve(vcount * 3);
                        for (const auto &tv : m.tangents) {
                            tans.push_back(tv[0]); tans.push_back(tv[1]); tans.push_back(tv[2]);
                        }
                        w.leaf_d_array("Tangents", tans);
                        w.end_node(lt, true);
                    }

                    const bool has_colors = m.colors.size() == vcount;
                    if (has_colors) {
                        FbxProp lp; lp.i32(0);
                        const size_t lc = w.begin_node("LayerElementColor", lp);
                        w.leaf_i32("Version", 101);
                        w.leaf_str("Name", "VertexColor");
                        w.leaf_str("MappingInformationType", "ByVertice");
                        w.leaf_str("ReferenceInformationType", "Direct");
                        std::vector<double> cols; cols.reserve(vcount * 4);
                        for (const auto &cv : m.colors) {
                            cols.push_back(cv[0]); cols.push_back(cv[1]);
                            cols.push_back(cv[2]); cols.push_back(cv[3]);
                        }
                        w.leaf_d_array("Colors", cols);
                        w.end_node(lc, true);
                    }

                    std::vector<int32_t> uv_slots;
                    for (int32_t u = 0; u < 8; ++u) {
                        if (m.uv[size_t(u)].size() != vcount)
                            continue;
                        uv_slots.push_back(u);
                        FbxProp lp; lp.i32(u);
                        const size_t lu = w.begin_node("LayerElementUV", lp);
                        w.leaf_i32("Version", 101);
                        w.leaf_str("Name", "UV" + std::to_string(u));
                        w.leaf_str("MappingInformationType", "ByVertice");
                        w.leaf_str("ReferenceInformationType", "Direct");
                        std::vector<double> uvs; uvs.reserve(vcount * 2);
                        for (const auto &uv : m.uv[size_t(u)]) {
                            uvs.push_back(uv[0]);
                            uvs.push_back(1.0 - uv[1]);
                        }
                        w.leaf_d_array("UV", uvs);
                        w.end_node(lu, true);
                    }

                    if (!pm.materials.empty()) {
                        FbxProp lp; lp.i32(0);
                        const size_t lm = w.begin_node("LayerElementMaterial", lp);
                        w.leaf_i32("Version", 101);
                        w.leaf_str("Name", "");
                        w.leaf_str("MappingInformationType", "ByPolygon");
                        w.leaf_str("ReferenceInformationType", "IndexToDirect");
                        w.leaf_i_array("Materials", pm.tri_materials);
                        w.end_node(lm, true);
                    }

                    auto write_layer_elem = [&](std::string_view type, int32_t index) {
                        const size_t le = w.begin_node("LayerElement");
                        w.leaf_str("Type", type);
                        w.leaf_i32("TypedIndex", index);
                        w.end_node(le, true);
                    };
                    FbxProp layer0_p; layer0_p.i32(0);
                    const size_t layer0 = w.begin_node("Layer", layer0_p);
                    w.leaf_i32("Version", 100);
                    if (has_normals) write_layer_elem("LayerElementNormal", 0);
                    if (has_tangents) write_layer_elem("LayerElementTangent", 0);
                    if (has_colors) write_layer_elem("LayerElementColor", 0);
                    for (int32_t u : uv_slots) write_layer_elem("LayerElementUV", u);
                    if (!pm.materials.empty()) write_layer_elem("LayerElementMaterial", 0);
                    w.end_node(layer0, true);
                    w.end_node(geom, true);
                }

                for (const auto &mat : pm.materials) {
                    FbxProp mp;
                    mp.i64(mat.id);
                    mp.str(fbx_obj_name(mat.name, "Material"));
                    mp.str("");
                    const size_t mn = w.begin_node("Material", mp);
                    w.leaf_i32("Version", 102);
                    w.leaf_str("ShadingModel", "Phong");
                    w.leaf_i32("MultiLayer", 0);
                    {
                        const size_t p70 = w.begin_node("Properties70");
                        w.p70_vec3("DiffuseColor", "Color", "", "A", {0.8, 0.8, 0.8});
                        w.end_node(p70, true);
                    }
                    w.end_node(mn, true);
                }

                if (pm.skin_id != 0) {
                    FbxProp sp;
                    sp.i64(pm.skin_id);
                    sp.str(fbx_obj_name("Skin", "Deformer"));
                    sp.str("Skin");
                    const size_t sn = w.begin_node("Deformer", sp);
                    w.leaf_i32("Version", 101);
                    w.leaf_f64("Link_DeformAcuracy", 50.0);
                    w.end_node(sn, true);

                    for (const auto &cl : pm.clusters) {
                        FbxProp cp;
                        cp.i64(cl.id);
                        cp.str(fbx_obj_name(cl.name, "SubDeformer"));
                        cp.str("Cluster");
                        const size_t cn = w.begin_node("Deformer", cp);
                        w.leaf_i32("Version", 100);
                        FbxProp ud; ud.str(""); ud.str("");
                        w.leaf("UserData", ud);
                        w.leaf_i_array("Indexes", cl.indexes);
                        w.leaf_d_array("Weights", cl.weights);
                        w.leaf_d_array("Transform",
                                       std::vector<double>(cl.transform.begin(), cl.transform.end()));
                        w.leaf_d_array("TransformLink",
                                       std::vector<double>(cl.transform_link.begin(),
                                                           cl.transform_link.end()));
                        w.end_node(cn, true);
                    }
                }

                if (pm.blend_shape_id != 0) {
                    FbxProp bp;
                    bp.i64(pm.blend_shape_id);
                    bp.str(fbx_obj_name("BlendShape", "Deformer"));
                    bp.str("BlendShape");
                    const size_t bn = w.begin_node("Deformer", bp);
                    w.leaf_i32("Version", 100);
                    w.end_node(bn, true);

                    for (const auto &mp : pm.morphs) {
                        FbxProp chp;
                        chp.i64(mp.channel_id);
                        chp.str(fbx_obj_name(mp.name, "SubDeformer"));
                        chp.str("BlendShapeChannel");
                        const size_t chn = w.begin_node("Deformer", chp);
                        w.leaf_i32("Version", 100);
                        w.leaf_f64("DeformPercent", 0.0);
                        w.leaf_d_array("FullWeights", {mp.full_weight});
                        w.end_node(chn, true);

                        FbxProp shp;
                        shp.i64(mp.shape_id);
                        shp.str(fbx_obj_name(mp.name, "Geometry"));
                        shp.str("Shape");
                        const size_t shn = w.begin_node("Geometry", shp);
                        w.leaf_i32("Version", 100);
                        w.leaf_i_array("Indexes", mp.indexes);
                        w.leaf_d_array("Vertices", mp.deltas);
                        if (!mp.normals.empty())
                            w.leaf_d_array("Normals", mp.normals);
                        w.end_node(shn, true);
                    }
                }
            }

            if (has_pose) {
                FbxProp pp;
                pp.i64(pose_id);
                pp.str(fbx_obj_name("BindPose", "Pose"));
                pp.str("BindPose");
                const size_t pn = w.begin_node("Pose", pp);
                w.leaf_str("Type", "BindPose");
                w.leaf_i32("Version", 100);
                w.leaf_i32("NbPoseNodes", static_cast<int32_t>(pose_node_ids.size()));
                for (int64_t nid : pose_node_ids) {
                    const size_t pnode = w.begin_node("PoseNode");
                    w.leaf_i64("Node", nid);
                    const auto &mat = pose_matrices.at(nid);
                    w.leaf_d_array("Matrix", std::vector<double>(mat.begin(), mat.end()));
                    w.end_node(pnode, true);
                }
                w.end_node(pn, true);
            }

            for (const auto &st : anim_stacks) {
                FbxProp sp;
                sp.i64(st.stack_id);
                sp.str(fbx_obj_name(st.name, "AnimStack"));
                sp.str("");
                const size_t sn = w.begin_node("AnimationStack", sp);
                {
                    const size_t p70 = w.begin_node("Properties70");
                    w.p70_ktime("LocalStart", 0);
                    w.p70_ktime("LocalStop", st.stop_time);
                    w.p70_ktime("ReferenceStart", 0);
                    w.p70_ktime("ReferenceStop", st.stop_time);
                    w.end_node(p70, true);
                }
                w.end_node(sn, true);

                FbxProp lp;
                lp.i64(st.layer_id);
                lp.str(fbx_obj_name("BaseLayer", "AnimLayer"));
                lp.str("");
                const size_t ln = w.begin_node("AnimationLayer", lp);
                w.end_node(ln, true);

                for (const auto &cn : st.curve_nodes) {
                    FbxProp cnp;
                    cnp.i64(cn.id);
                    cnp.str(fbx_obj_name(cn.name, "AnimCurveNode"));
                    cnp.str("");
                    const size_t cnn = w.begin_node("AnimationCurveNode", cnp);
                    {
                        const size_t p70 = w.begin_node("Properties70");
                        for (const auto &[pname, pval] : cn.props)
                            w.p70_double(pname, "Number", "", "A", pval);
                        w.end_node(p70, true);
                    }
                    w.end_node(cnn, true);

                    for (const auto &cv : cn.curves) {
                        FbxProp cvp;
                        cvp.i64(cv.id);
                        cvp.str(fbx_obj_name("", "AnimCurve"));
                        cvp.str("");
                        const size_t cvn = w.begin_node("AnimationCurve", cvp);
                        w.leaf_f64("Default", cv.default_value);
                        w.leaf_i32("KeyVer", 4008);
                        w.leaf_l_array("KeyTime", cv.times);
                        w.leaf_f_array("KeyValueFloat", cv.values);
                        w.leaf_i_array("KeyAttrFlags", {2}); // linear interpolation
                        w.leaf_f_array("KeyAttrDataFloat", {0.0f, 0.0f, 0.0f, 0.0f});
                        w.leaf_i_array("KeyAttrRefCount",
                                       {static_cast<int32_t>(cv.times.size())});
                        w.end_node(cvn, true);
                    }
                }
            }

            w.end_node(objs, true);
        }

        {
            const size_t cons = w.begin_node("Connections");
            for (const auto &c : connections) {
                FbxProp cp;
                if (c.prop.empty()) {
                    cp.str("OO");
                    cp.i64(c.child);
                    cp.i64(c.parent);
                } else {
                    cp.str("OP");
                    cp.i64(c.child);
                    cp.i64(c.parent);
                    cp.str(c.prop);
                }
                w.leaf("C", cp);
            }
            w.end_node(cons, true);
        }

        w.finish();
        if (w.out.capacity() > w.out.size()) {
            std::vector<uint8_t> exact(w.out.begin(), w.out.end());
            w.out.swap(exact);
        }
        return std::move(w.out);
    });
}

} // namespace assetstudio::mesh
