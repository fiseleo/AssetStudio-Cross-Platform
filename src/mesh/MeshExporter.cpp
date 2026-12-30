#include "MeshExporter.hpp"
#include "FbxExporter.hpp"
#include "unity/Parse.hpp"
#include <sstream>
#include <iomanip>
namespace assetstudio::mesh {
using namespace unity::detail;
namespace {
using Json = nlohmann::json;
using Buffer = std::vector<uint8_t>;
void check(const DecodedMesh &m) {
    auto n = m.positions.size();
    require(n && n <= 1u << 20 && !m.primitives.empty() && m.primitives.size() <= 16384,
            "Invalid mesh size");
    auto validate = [&](auto &v) {
        require(v.empty() || v.size() == n, "Attribute count mismatch");
        for (auto &a : v)
            for (auto f : a)
                require(std::isfinite(f), "Invalid vertex");
    };
    validate(m.positions);
    validate(m.normals);
    validate(m.tangents);
    validate(m.colors);
    validate(m.weights);
    validate(m.joints);
    for (auto &uv : m.uv)
        validate(uv);
    require(m.weights.size() == m.joints.size() && m.bind_poses.size() <= 16384, "Invalid skin");
    require(m.morph_targets.size() * n <= 8000000 &&
                m.morph_targets.size() * m.primitives.size() <= 65536,
            "Too many morph targets");
    for (auto &t : m.morph_targets) {
        require(!t.positions.empty(), "Empty morph");
        validate(t.positions);
        validate(t.normals);
        validate(t.tangents);
    }
    size_t total = 0;
    for (auto &p : m.primitives) {
        require(!p.indices.empty() && (p.mode == 0 || (p.mode == 1 && p.indices.size() % 2 == 0) ||
                                       (p.mode == 3 && p.indices.size() > 1) ||
                                       (p.mode == 4 && p.indices.size() % 3 == 0)),
                "Invalid primitive");
        total += p.indices.size();
        require(total <= 32000000, "Index limit exceeded");
        for (auto i : p.indices)
            require(i < n, "Index out of bounds");
    }
}
std::string base64(const Buffer &b) {
    constexpr char map[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out = "data:application/octet-stream;base64,";
    out.reserve(out.size() + 4 * ((b.size() + 2) / 3));
    for (size_t i = 0; i < b.size(); i += 3) {
        unsigned x = unsigned(b[i]) << 16;
        if (i + 1 < b.size())
            x |= unsigned(b[i + 1]) << 8;
        if (i + 2 < b.size())
            x |= b[i + 2];
        out += map[x >> 18];
        out += map[(x >> 12) & 63];
        out += i + 1 < b.size() ? map[(x >> 6) & 63] : '=';
        out += i + 2 < b.size() ? map[x & 63] : '=';
    }
    return out;
}
// Mesh assets contain inverse bind poses, but no Transform hierarchy.
// Reconstruct model-space joint nodes so the bind pose preserves the mesh.
std::array<float, 16> joint_matrix(const std::array<float, 16> &bind) {
    double rows[4][8]{};
    for (unsigned r = 0; r < 4; r++) {
        for (unsigned c = 0; c < 4; c++)
            rows[r][c] = bind[4 * c + r];
        rows[r][4 + r] = 1;
    }
    for (unsigned i = 0; i < 4; i++) {
        unsigned pivot = i;
        for (unsigned r = i + 1; r < 4; r++)
            if (std::abs(rows[r][i]) > std::abs(rows[pivot][i]))
                pivot = r;
        if (pivot != i)
            std::swap(rows[i], rows[pivot]);
        double scale = rows[i][i];
        require(std::isfinite(scale) && std::abs(scale) > 1e-15, "Singular bind pose");
        for (double &x : rows[i])
            x /= scale;
        for (unsigned r = 0; r < 4; r++)
            if (r != i) {
                double factor = rows[r][i];
                for (unsigned c = 0; c < 8; c++)
                    rows[r][c] -= factor * rows[i][c];
            }
    }
    std::array<float, 16> result{};
    for (unsigned i = 0; i < 16; i++) {
        double x = rows[i % 4][4 + i / 4];
        require(std::abs(x) <= std::numeric_limits<float>::max(), "Invalid joint transform");
        result[i] = float(x);
    }
    return result;
}
struct Document {
    Json root;
    Buffer bin;
    template <class V>
    size_t accessor(const V &v, std::string_view type, int component = 5126, bool bounds = false) {
        auto &views = root["bufferViews"];
        auto &acc = root["accessors"];
        while (bin.size() % 4)
            bin.push_back(0);
        auto offset = bin.size(), len = v.size() * sizeof(v[0]);
        range(offset, len, 512u << 20);
        bin.resize(offset + len);
        std::memcpy(bin.data() + offset, v.data(), len);
        if constexpr (std::endian::native == std::endian::big) {
            size_t step = component == 5123 ? 2 : 4;
            for (size_t i = offset; i < bin.size(); i += step)
                std::reverse(bin.data() + i, bin.data() + i + step);
        }
        Json a = {{"bufferView", views.size()},
                  {"componentType", component},
                  {"type", type},
                  {"count", v.size()}};
        views.push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", len}});
        if constexpr (std::is_same_v<typename V::value_type, Vec3>) {
            if (bounds) {
                auto lo = v.front(), hi = lo;
                for (auto &p : v)
                    for (unsigned i = 0; i < 3; i++) {
                        lo[i] = std::min(lo[i], p[i]);
                        hi[i] = std::max(hi[i], p[i]);
                    }
                a["min"] = lo;
                a["max"] = hi;
            }
        }
        acc.push_back(std::move(a));
        return acc.size() - 1;
    }
    Document(const DecodedMesh &m) {
        check(m);
        root["asset"] = {{"version", "2.0"}, {"generator", "AssetStudio Native"}};
        root["scene"] = 0;
        Json nodes = Json::array({0});
        root["nodes"].push_back({{"mesh", 0}, {"name", m.name}});
        Json mesh = {{"name", m.name}}, attrs;
        attrs["POSITION"] = accessor(m.positions, "VEC3", 5126, true);
        if (!m.normals.empty())
            attrs["NORMAL"] = accessor(m.normals, "VEC3");
        if (!m.tangents.empty())
            attrs["TANGENT"] = accessor(m.tangents, "VEC4");
        if (!m.colors.empty())
            attrs["COLOR_0"] = accessor(m.colors, "VEC4");
        for (size_t i = 0; i < 8; i++)
            if (!m.uv[i].empty())
                attrs["TEXCOORD_" + std::to_string(i)] = accessor(m.uv[i], "VEC2");
        if (!m.joints.empty()) {
            attrs["WEIGHTS_0"] = accessor(m.weights, "VEC4");
            attrs["JOINTS_0"] = accessor(m.joints, "VEC4", 5123);
            size_t count = 1;
            for (auto &j : m.joints)
                for (auto id : j)
                    count = std::max(count, size_t(id) + 1);
            require(count <= 16384, "Too many joints");
            Json skin;
            if (!m.bind_poses.empty()) {
                require(count <= m.bind_poses.size(), "Missing bind pose");
                count = m.bind_poses.size();
                skin["inverseBindMatrices"] = accessor(m.bind_poses, "MAT4");
            }
            for (size_t i = 0; i < count; i++) {

                skin["joints"].push_back(i + 1);
                Json joint = {{"name", "Joint_" + std::to_string(i)}};
                if (!m.bind_poses.empty())
                    joint["matrix"] = joint_matrix(m.bind_poses[i]);
                root["nodes"].push_back(std::move(joint));
            }
            auto skeleton = root["nodes"].size();
            nodes.push_back(skeleton);
            skin["skeleton"] = skeleton;
            root["nodes"].push_back({{"name", "Skeleton"}, {"children", skin["joints"]}});
            root["skins"].push_back(std::move(skin));
            root["nodes"][0]["skin"] = 0;
        }
        root["scenes"].push_back({{"nodes", nodes}});
        Json targets;
        for (auto &t : m.morph_targets) {
            Json a = {{"POSITION", accessor(t.positions, "VEC3", 5126, true)}};
            if (!t.normals.empty())
                a["NORMAL"] = accessor(t.normals, "VEC3");
            if (!t.tangents.empty())
                a["TANGENT"] = accessor(t.tangents, "VEC3");
            targets.push_back(std::move(a));
            mesh["weights"].push_back(0);
            mesh["extras"]["targetNames"].push_back(t.name);
        }
        for (auto &p : m.primitives) {
            auto id = root["materials"].size();
            Json mat = {{"name", p.material.empty() ? "Material_" + std::to_string(id) : p.material}};
            if (!p.texture_uri.empty()) {
                auto &uri = p.texture_uri;
                require(!m.uv[0].empty() && uri.size() < 256 && uri.find("..") == uri.npos &&
                            uri.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWX"
                                                  "YZ0123456789_.-") == uri.npos,
                        "Invalid texture URI");
                mat["pbrMetallicRoughness"]["baseColorTexture"]["index"] = root["textures"].size();
                root["textures"].push_back({{"source", root["images"].size()}});
                root["images"].push_back({{"uri", uri}});
            }
            root["materials"].push_back(std::move(mat));
            Json prim = {{"attributes", attrs},
                         {"indices", accessor(p.indices, "SCALAR", 5125)},
                         {"mode", p.mode},
                         {"material", id}};
            if (!targets.empty())
                prim["targets"] = targets;
            mesh["primitives"].push_back(std::move(prim));
        }
        root["meshes"].push_back(std::move(mesh));
        root["buffers"].push_back({{"byteLength", bin.size()}});
    }
    std::string json() { return root.dump(-1, ' ', false, Json::error_handler_t::replace); }
};
} // namespace
Result<std::string> MeshExporter::obj(const DecodedMesh &m) {
    return checked([&] {
        check(m);
        std::ostringstream o;
        o.imbue(std::locale::classic());
        o << std::setprecision(9);
        for (auto &p : m.positions)
            o << "v " << p[0] << ' ' << p[1] << ' ' << p[2] << '\n';
        for (auto &v : m.uv[0])
            o << "vt " << v[0] << ' ' << 1 - v[1] << '\n';
        for (auto &v : m.normals)
            o << "vn " << v[0] << ' ' << v[1] << ' ' << v[2] << '\n';
        unsigned group = 0;
        for (auto &p : m.primitives) {
            o << "g submesh_" << group++ << '\n';
            size_t step = p.mode == 4 ? 3 : p.mode == 1 ? 2 : p.mode == 3 ? p.indices.size() : 1;
            for (size_t i = 0; i < p.indices.size(); i += step) {
                o << (p.mode == 4 ? 'f' : p.mode ? 'l' : 'p');
                for (size_t j = 0; j < step; j++) {
                    auto n = p.indices[i + j] + 1;
                    o << ' ' << n;
                    if (p.mode == 4) {
                        if (!m.uv[0].empty())
                            o << '/' << n;
                        else if (!m.normals.empty())
                            o << '/';
                        if (!m.normals.empty())
                            o << '/' << n;
                    }
                }
                o << '\n';
                require(o.tellp() <= 512 << 20, "OBJ too large");
            }
        }
        return std::move(o).str();
    });
}
Result<std::string> MeshExporter::gltf(const DecodedMesh &m) {
    return checked([&] {
        Document doc(m);
        doc.root["buffers"][0]["uri"] = base64(doc.bin);
        return doc.json();
    });
}
Result<Buffer> MeshExporter::glb(const DecodedMesh &m) {
    return checked([&] {
        Document doc(m);
        auto s = doc.json();
        while (s.size() % 4)
            s += ' ';
        while (doc.bin.size() % 4)
            doc.bin.push_back(0);
        range(s.size(), doc.bin.size() + 28, UINT32_MAX);
        Buffer b(28 + s.size() + doc.bin.size());
        auto p = b.data();
        std::memcpy(p, "glTF", 4);
        io::write_le(p + 4, 2u);
        io::write_le(p + 8, uint32_t(b.size()));
        io::write_le(p + 12, uint32_t(s.size()));
        std::memcpy(p + 16, "JSON", 4);
        std::memcpy(p + 20, s.data(), s.size());
        p += 20 + s.size();
        io::write_le(p, uint32_t(doc.bin.size()));
        std::memcpy(p + 4, "BIN\0", 4);
        std::memcpy(p + 8, doc.bin.data(), doc.bin.size());
        return b;
    });
}
Result<Buffer> MeshExporter::fbx(const DecodedMesh &m) {
    return FbxExporter::export_mesh(m);
}
} // namespace assetstudio::mesh
