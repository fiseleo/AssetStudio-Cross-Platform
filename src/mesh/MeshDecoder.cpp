#include "MeshDecoder.hpp"
#include "core/Half.hpp"
#include "unity/Parse.hpp"
namespace assetstudio::mesh {
using namespace unity::detail;
namespace {
size_t width(VertexFormat f) {
    constexpr unsigned sizes[]{4, 2, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4};
    require(unsigned(f) < std::size(sizes), "Unknown vertex format");
    return sizes[unsigned(f)];
}
float component(Cursor &r, VertexFormat f) {
    using enum VertexFormat;
    switch (f) {
    case Float32:
        return r.get<float>();
    case Float16:
        return half_to_float(r.get<uint16_t>());
    case UNorm8:
        return r.byte() / 255.f;
    case SNorm8:
        return std::max(-1.f, r.get<int8_t>() / 127.f);
    case UNorm16:
        return r.get<uint16_t>() / 65535.f;
    case SNorm16:
        return std::max(-1.f, r.get<int16_t>() / 32767.f);
    case UInt8:
        return r.byte();
    case SInt8:
        return r.get<int8_t>();
    case UInt16:
        return r.get<uint16_t>();
    case SInt16:
        return r.get<int16_t>();
    case UInt32:
        return float(r.u32());
    case SInt32:
        return float(r.i32());
    }
    throw Error{ErrorCode::CorruptData, "Bad vertex format"};
}
void indices(const VertexData &d, DecodedMesh &out, bool rh) {
    unsigned stride = d.indices32 ? 4 : 2;
    require(d.indices.size() % stride == 0 && d.indices.size() <= 64u << 20, "Invalid index buffer");
    SubMesh all{0, uint32_t(d.indices.size() / stride)};
    auto parts = d.submeshes.empty() ? std::span<const SubMesh>(&all, 1) : d.submeshes;
    require(parts.size() <= 16384, "Too many submeshes");
    size_t total = 0;
    for (auto s : parts) {
        if (!s.count)
            continue;
        total += s.count;
        require(total <= d.indices.size() / stride && s.first_byte % stride == 0,
                "Invalid submesh range");
        range(s.first_byte, size_t(s.count) * stride, d.indices.size());
        Cursor r(d.indices.subspan(s.first_byte), d.endian);
        auto &part = out.primitives.emplace_back();
        auto &idx = part.indices;
        auto next = [&] {
            auto i = d.indices32 ? r.u32() : r.get<uint16_t>();
            require(s.base_vertex < d.count && i < d.count - s.base_vertex, "Mesh index out of bounds");
            return i + s.base_vertex;
        };
        auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
            idx.push_back(a);
            idx.push_back(rh ? c : b);
            idx.push_back(rh ? b : c);
        };
        if (s.topology == 0 || s.topology == 2) {
            unsigned n = s.topology == 0 ? 3 : 4;
            require(s.count % n == 0, "Truncated faces");
            for (unsigned i = 0; i < s.count; i += n) {
                auto a = next(), b = next(), c = next();
                tri(a, b, c);
                if (n == 4)
                    tri(a, c, next());
            }
        } else if (s.topology == 1) {
            require(s.count >= 3, "Short triangle strip");
            auto a = next(), b = next();
            for (unsigned i = 2; i < s.count; i++) {
                auto c = next();
                if (a != b && a != c && b != c)
                    tri(i % 2 ? b : a, i % 2 ? a : b, c);
                a = b;
                b = c;
            }
        } else {
            require(s.topology <= 5 && (s.topology != 3 || s.count % 2 == 0) &&
                        (s.topology != 4 || s.count >= 2),
                    "Unsupported topology");
            part.mode = s.topology == 3 ? 1u : s.topology == 4 ? 3u : 0u;
            for (unsigned i = 0; i < s.count; i++)
                idx.push_back(next());
        }
        require(!idx.empty(), "Empty primitive");
    }
    require(!out.primitives.empty(), "No mesh primitives");
}
void shapes(Cursor &r, DecodedMesh &m, size_t limit, std::endian endian) {
    auto count = r.count(40, 1 << 23);
    auto vertices = r.bytes(size_t(count) * 40);
    auto frames = r.count(12, 4096);
    require(frames * m.positions.size() <= limit / 36, "Morph target budget exceeded");
    size_t work = 0;
    for (unsigned i = 0; i < frames; i++) {
        auto first = r.u32(), n = r.u32();
        bool normal = r.boolean(), tangent = r.boolean();
        r.align();
        range(first, n, count);
        work += n;
        require(work <= count, "Overlapping shape ranges");
        auto &t = m.morph_targets.emplace_back();
        t.positions.resize(m.positions.size());
        if (normal && !m.normals.empty())
            t.normals.resize(m.positions.size());
        if (tangent && !m.tangents.empty())
            t.tangents.resize(m.positions.size());
        Cursor v(vertices.subspan(size_t(first) * 40), endian);
        while (n--) {
            Vec3 values[3];
            for (auto &vec : values) {
                for (auto &f : vec) {
                    f = v.get<float>();
                    require(std::isfinite(f), "Invalid shape");
                }
                vec[0] = -vec[0];
            }
            auto index = v.u32();
            range(index, 1, m.positions.size());
            t.positions[index] = values[0];
            if (!t.normals.empty())
                t.normals[index] = values[1];
            if (!t.tangents.empty())
                t.tangents[index] = values[2];
        }
    }
    size_t names = 0;
    for (auto k = r.count(16, 4096); k; k--) {
        auto name = r.aligned(1024);
        r.skip(4);
        auto first = r.u32(), n = r.u32();
        range(first, n, frames);
        names += n;
        require(names <= frames, "Invalid blend channels");
        for (unsigned i = 0; i < n; i++)
            m.morph_targets[first + i].name = name + (i ? "_" + std::to_string(i) : "");
    }
    auto weights = r.count(4, frames);
    for (unsigned i = 0; i < weights; i++) {
        auto f = r.get<float>();
        require(std::isfinite(f), "Invalid shape weight");
        m.morph_targets[i].full_weight = f;
    }
}
} // namespace
Result<DecodedMesh> MeshDecoder::decode(const VertexData &d, bool rh) {
    return checked([&] {
        require(d.count && d.count <= 1u << 20 && d.channels.size() <= 14 && !d.channels.empty() &&
                    d.channels[0].dimension >= 3,
                "Invalid vertex data");
        std::array<Stream, 16> streams{};
        for (auto c : d.channels)
            if (c.dimension) {
                require(c.stream < streams.size() && c.dimension <= 4, "Invalid channel");
                auto &stride = streams[c.stream].stride;
                stride = std::max(stride, c.offset + width(c.format) * c.dimension);
            }
        size_t offset = 0;
        for (auto &s : streams) {
            s.offset = offset;
            offset = (offset + s.stride * d.count + 15) & ~size_t(15);
        }
        DecodedMesh m;
        for (size_t k = 0; k < d.channels.size(); k++) {
            auto c = d.channels[k];
            if (!c.dimension)
                continue;
            if (!d.streams.empty())
                range(c.stream, 1, d.streams.size());
            auto s = d.streams.empty() ? streams[c.stream] : d.streams[c.stream];
            auto len = width(c.format) * c.dimension;
            range(c.offset, len, s.stride);
            range(s.offset, 0, d.bytes.size());
            require(s.stride <= d.bytes.size() &&
                        (d.count - 1) <= (d.bytes.size() - s.offset) / s.stride,
                    "Invalid stream stride");
            range(s.offset + s.stride * (d.count - 1), c.offset + len, d.bytes.size());
            for (size_t i = 0; i < d.count; i++) {
                Cursor r(d.bytes.subspan(s.offset + i * s.stride + c.offset, len), d.endian);
                Vec4 v{0, 0, 0, k == 3 || k == 2 ? 1.f : 0.f};
                for (unsigned j = 0; j < c.dimension; j++) {
                    v[j] = component(r, c.format);
                    require(std::isfinite(v[j]), "Non-finite vertex attribute");
                }
                if (rh && k <= 2)
                    v[0] = -v[0];
                if (k == 0 || k == 1)
                    (k ? m.normals : m.positions).push_back({v[0], v[1], v[2]});
                else if (k == 2) {
                    if (rh)
                        v[3] = -v[3];
                    m.tangents.push_back(v);
                } else if (k == 3)
                    m.colors.push_back(v);
                else if (k < 12)
                    m.uv[k - 4].push_back({v[0], rh ? 1 - v[1] : v[1]});
                else if (k == 12) {
                    float sum = 0;
                    for (auto a : v) {
                        require(a >= 0, "Negative bone weight");
                        sum += a;
                    }
                    require(std::isfinite(sum), "Invalid weight sum");
                    if (sum > 0)
                        for (auto &a : v)
                            a /= sum;
                    else
                        v[0] = 1;
                    m.weights.push_back(v);
                } else {
                    auto &joints = m.joints.emplace_back();
                    for (unsigned j = 0; j < 4; j++) {
                        require(v[j] >= 0 && v[j] <= 65535 && v[j] == std::floor(v[j]), "Invalid joint");
                        joints[j] = uint16_t(v[j]);
                    }
                }
            }
        }
        // Unity omits the weight channel for rigid (one influence) skinning.
        if (!m.joints.empty() && m.weights.empty() && d.channels[13].dimension == 1)
            m.weights.assign(d.count, Vec4{1, 0, 0, 0});
        indices(d, m, rh);
        return m;
    });
}
Result<DecodedMesh> MeshDecoder::decode(const unity::CoreObject &o, Bytes streamed, size_t limit) {
    return checked([&] {
        auto &m = std::get<unity::Mesh>(o.value);
        auto &file = o.reader.file();
        auto endian = file.header.endian;
        auto &v = file.version;
        Bytes sub, channels, blend, bind, skin;
        auto tree = file.tree(o.reader.info());
        if (tree && !tree->nodes.empty()) {
            for (auto field : take(unity::TypeTreeSerializer::fields(*tree, o.reader.reader()))) {
                if (field.name == "m_SubMeshes")
                    sub = field.data;
                if (field.name == "m_Channels")
                    channels = field.data;
                if (field.name == "m_Shapes")
                    blend = field.data;
                if (field.name == "m_BindPose")
                    bind = field.data;
                if (field.name == "m_Skin")
                    skin = field.data;
            }
        } else {
            Cursor r(o.reader.raw(), endian);
            if (file.target_platform == -2)
                r.skip(file.header.version >= 14 ? 28 : 20);
            r.aligned();
            sub = o.reader.raw().subspan(r.r.pos());
            r.skip(4 + size_t(m.sub_mesh_count) * (v.at_least(2017, 3) ? 48 : 44));
            blend = o.reader.raw().subspan(r.r.pos());
            r.skip(40 * r.count(40));
            r.skip(12 * r.count(12));
            for (auto k = r.count(16); k; k--) {
                r.aligned();
                r.skip(12);
            }
            r.skip(4 * r.count(4));
            bind = o.reader.raw().subspan(r.r.pos());
            auto at = size_t(m.index_buffer.data() - o.reader.raw().data()) + m.index_buffer.size();
            take(r.r.seek(at));
            r.align();
            if (!v.at_least(2018, 2)) {
                skin = o.reader.raw().subspan(r.r.pos());
                r.skip(32 * r.count(32));
            }
            r.skip(v.at_least(2018) ? 4 : 8);
            channels = o.reader.raw().subspan(r.r.pos());
        }
        Cursor s(sub, endian), c(channels, endian);
        std::vector<SubMesh> parts;
        for (auto n = s.count(44, 16384); n; n--) {
            SubMesh p{s.u32(), s.u32(), s.u32()};
            if (v.at_least(2017, 3))
                p.base_vertex = s.u32();
            s.skip(32);
            parts.push_back(p);
        }
        std::array<Channel, 14> cs{};
        auto count = c.count(4, 14);
        for (unsigned i = 0; i < count; i++) {
            auto stream = c.byte(), off = c.byte(), fmt = c.byte(), dim = uint8_t(c.byte() & 15);
            if (!dim)
                continue;
            unsigned slot = i;
            if (!v.at_least(2018)) {
                constexpr unsigned slots[]{0, 1, 3, 4, 5, 6, 7, 2};
                require(i < 8, "Legacy channel");
                slot = slots[i];
            }
            if (!v.at_least(2019)) {
                if (fmt == 2) {
                    fmt = 2;
                    dim = 4;
                } else if (v.at_least(2017) && fmt >= 3)
                    --fmt;
                else if (fmt == 3)
                    fmt = 6;
                else if (fmt == 4)
                    fmt = 10;
            }
            cs[slot] = {stream, off, VertexFormat(fmt), dim};
        }
        require(m.index_format <= 1, "Unknown mesh index format");
        size_t base = size_t(m.vertex_count) * 192 + m.index_buffer.size() * 12;
        require(base <= limit, "Mesh exceeds decode budget");
        auto out = take(decode({m.vertex_count,
                                cs,
                                m.vertex_buffer.empty() ? streamed : m.vertex_buffer,
                                m.index_buffer,
                                m.index_format == 1,
                                parts,
                                {},
                                endian}));
        out.name = m.name;
        if (!skin.empty()) {
            Cursor r(skin, endian);
            auto n = r.count(32);
            require(!n || n == m.vertex_count, "Invalid skin count");
            while (n--) {
                auto &w = out.weights.emplace_back();
                for (auto &f : w) {
                    f = r.get<float>();
                    require(std::isfinite(f) && f >= 0, "Invalid weights");
                }
                auto &j = out.joints.emplace_back();
                for (auto &i : j) {
                    auto x = r.u32();
                    require(x <= 65535, "Invalid joint");
                    i = uint16_t(x);
                }
            }
        }
        if (!bind.empty()) {
            Cursor r(bind, endian);
            for (auto n = r.count(64, 16384); n; n--) {
                auto &mat = out.bind_poses.emplace_back();
                for (unsigned i = 0; i < 16; i++) {
                    float a = r.get<float>();
                    require(std::isfinite(a), "Invalid bind pose");
                    // Serialized Unity matrices are row-major. glTF stores columns.
                    mat[(i % 4) * 4 + i / 4] = (i % 4 == 0) != (i / 4 == 0) ? -a : a;
                }
            }
        }
        if (!blend.empty()) {
            Cursor r(blend, endian);
            shapes(r, out, limit - base, endian);
        }
        return out;
    });
}
} // namespace assetstudio::mesh
