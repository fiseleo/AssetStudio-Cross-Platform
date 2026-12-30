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
// Packed vectors are little-endian bit streams even in big-endian assets.
void validate(const unity::PackedIntVector &p) {
    if (p.num_items)
        require(p.bit_size && p.bit_size <= 32 &&
                    (uint64_t(p.num_items) * p.bit_size + 7) / 8 <= p.data.size(),
                "Invalid packed vector");
}
uint32_t unpack(const unity::PackedIntVector &p, size_t i) {
    require(i < p.num_items, "Packed item out of bounds");
    unsigned bits = p.bit_size;
    uint64_t bit = uint64_t(i) * bits, value = 0;
    unsigned shift = unsigned(bit % 8);
    for (unsigned b = 0; b < bits + shift; b += 8)
        value |= uint64_t(p.data[size_t(bit / 8) + b / 8]) << b;
    return uint32_t((value >> shift) & ((uint64_t(1) << bits) - 1));
}
float unpack(const unity::PackedFloatVector &p, size_t i) {
    auto sample = unpack(static_cast<const unity::PackedIntVector &>(p), i);
    auto maximum = (uint64_t(1) << p.bit_size) - 1;
    auto f = float(p.start + double(sample) * p.range / double(maximum));
    require(std::isfinite(f), "Invalid packed float");
    return f;
}
Vec3 direction(const unity::PackedFloatVector &values, size_t i, bool positive) {
    float x = -unpack(values, 2 * i), y = unpack(values, 2 * i + 1);
    double length2 = double(x) * x + double(y) * y;
    if (length2 > 1) {
        auto length = std::sqrt(length2);
        return {float(x / length), float(y / length), 0};
    }
    float z = float(std::sqrt(1 - length2));
    return {x, y, positive ? z : -z};
}
void unpack_attributes(const unity::CompressedMesh &p, DecodedMesh &m, uint32_t n) {
    if (p.vertices.num_items) {
        m.positions.resize(n);
        for (size_t i = 0; i < n; ++i)
            m.positions[i] = {-unpack(p.vertices, 3 * i), unpack(p.vertices, 3 * i + 1),
                              unpack(p.vertices, 3 * i + 2)};
    }
    if (p.uv.num_items) {
        size_t offset = 0;
        for (unsigned k = 0; k < 8; ++k) {
            auto info = (p.uv_info >> (4 * k)) & 15;
            if (!p.uv_info && (k == 0 || (k == 1 && p.uv.num_items >= 4 * n)))
                info = 5; // legacy UV0 and optional UV1, both two-dimensional
            if (!(info & 4))
                continue;
            auto dim = 1 + (info & 3);
            range(offset, dim * n, p.uv.num_items);
            m.uv[k].resize(n);
            for (auto &uv : m.uv[k]) {
                uv = {unpack(p.uv, offset), dim > 1 ? 1 - unpack(p.uv, offset + 1) : 1.f};
                offset += dim;
            }
        }
        require(offset == p.uv.num_items, "Invalid packed UV dimensions");
    }
    if (p.normals.num_items) {
        require(p.normals.num_items == 2 * n && p.normal_signs.num_items == n, "Invalid normals");
        m.normals.resize(n);
        for (size_t i = 0; i < n; ++i)
            m.normals[i] = direction(p.normals, i, unpack(p.normal_signs, i) != 0);
    }
    if (p.tangents.num_items) {
        require(p.tangents.num_items == 2 * n && p.tangent_signs.num_items == 2 * n, "Invalid tangents");
        m.tangents.resize(n);
        for (size_t i = 0; i < n; ++i) {
            auto xyz = direction(p.tangents, i, unpack(p.tangent_signs, 2 * i) != 0);
            m.tangents[i] = {xyz[0], xyz[1], xyz[2], unpack(p.tangent_signs, 2 * i + 1) ? -1.f : 1.f};
        }
    }
    if (p.float_colors.num_items || p.colors.num_items) {
        auto colors = p.colors;
        if (p.float_colors.num_items)
            require(p.float_colors.num_items == n * 4, "Invalid float colors");
        else {
            require(colors.num_items == n && colors.bit_size == 32, "Invalid packed colors");
            colors.num_items *= 4;
            colors.bit_size = 8;
        }
        m.colors.resize(n);
        for (size_t i = 0; i < 4 * n; ++i)
            m.colors[i / 4][i % 4] = p.float_colors.num_items ? unpack(p.float_colors, i)
                                                               : float(unpack(colors, i)) / 255;
    }
    if (p.weights.num_items) {
        size_t weight = 0, bone = 0;
        m.weights.assign(n, {});
        m.joints.assign(n, {});
        for (size_t i = 0; i < n; ++i) {
            unsigned left = 31;
            for (unsigned k = 0; k < 4 && left; ++k) {
                unsigned w = k == 3 ? left : unpack(p.weights, weight++);
                auto joint = unpack(p.bone_indices, bone++);
                require(w <= left && joint <= 65535, "Invalid packed skin");
                m.weights[i][k] = float(w) / 31;
                m.joints[i][k] = uint16_t(joint);
                left -= w;
            }
        }
        require(weight == p.weights.num_items && bone == p.bone_indices.num_items, "Invalid skin count");
    }
}
void indices(const VertexData &d, DecodedMesh &out, bool rh) {
    unsigned stride = d.indices32 ? 4 : 2;
    require(d.indices.size() % stride == 0 && d.indices.size() <= 64u << 20, "Invalid index buffer");
    SubMesh all{0, uint32_t(d.indices.size() / stride)};
    auto parts = d.submeshes.empty() ? std::span<const SubMesh>(&all, 1) : d.submeshes;
    require(parts.size() <= 16384, "Too many submeshes");
    out.primitives.reserve(parts.size());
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
        idx.reserve(size_t(s.count) * (s.topology == 1 ? 3 : s.topology == 2 ? 2 : 1));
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
    auto per_frame = 36ull * m.positions.size() + sizeof(MorphTarget);
    require(frames <= limit / per_frame, "Morph target budget exceeded", ErrorCode::LimitExceeded);
    limit -= size_t(frames * per_frame);
    m.morph_targets.reserve(frames);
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
        require(n <= limit / (name.size() + 8), "Morph name budget exceeded", ErrorCode::LimitExceeded);
        limit -= n * (name.size() + 8);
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
Result<Vec4> MeshDecoder::unpack_quaternion(const unity::PackedQuatVector &p, size_t index) {
    return checked([&] {
        require(index < p.num_items && p.num_items <= p.data.size() / 4, "Invalid packed quaternion");
        auto word = io::read_le<uint32_t>(p.data.data() + index * 4);
        unsigned omitted = word & 3;
        bool negative = word & 4;
        word >>= 3;
        Vec4 q{};
        float sum = 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (i == omitted)
                continue;
            auto bits = i == (omitted + 1) % 4 ? 9u : 10u;
            auto mask = (1u << bits) - 1;
            q[i] = 2.f * float(word & mask) / float(mask) - 1.f;
            sum += q[i] * q[i];
            word >>= bits;
        }
        require(sum <= 1.01f, "Invalid packed quaternion magnitude");
        q[omitted] = std::sqrt(std::max(0.f, 1 - sum)) * (negative ? -1.f : 1.f);
        return q;
    });
}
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
            if (k == 0 || k == 1)
                (k ? m.normals : m.positions).reserve(d.count);
            else if (k == 2 || k == 3)
                (k == 2 ? m.tangents : m.colors).reserve(d.count);
            else if (k < 12)
                m.uv[k - 4].reserve(d.count);
            else if (k == 12)
                m.weights.reserve(d.count);
            else
                m.joints.reserve(d.count);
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
        const auto &packed = m.compressed_mesh;
        for (auto p : {&packed.vertices, &packed.uv, &packed.bind_poses, &packed.normals,
                       &packed.tangents, &packed.float_colors})
            validate(*p);
        for (auto p : {&packed.weights, &packed.normal_signs, &packed.tangent_signs,
                       &packed.bone_indices, &packed.colors})
            validate(*p);
        require(packed.vertices.num_items % 3 == 0, "Invalid packed position count");
        auto vertices = packed.vertices.num_items ? packed.vertices.num_items / 3 : m.vertex_count;
        require(vertices && vertices <= 1u << 20, "Invalid mesh vertex count");
        auto charge = [&](size_t count, size_t stride) {
            require(count <= limit / stride, "Mesh exceeds decode budget", ErrorCode::LimitExceeded);
            limit -= count * stride;
        };
        charge(vertices, 192);
        charge(m.name.size(), 1);
        Cursor s(m.sub_meshes, endian), c(m.channels, endian);
        std::vector<SubMesh> parts;
        auto num_parts = m.sub_meshes.empty() ? 0u : s.count(44, 16384);
        charge(std::max(num_parts, 1u), sizeof(SubMesh) + sizeof(Primitive));
        parts.reserve(num_parts);
        uint64_t index_count = 0;
        for (auto n = num_parts; n; n--) {
            SubMesh p{s.u32(), s.u32(), s.u32()};
            if (!v.at_least(4))
                s.skip(4);
            if (v.at_least(2017, 3))
                p.base_vertex = s.u32();
            s.skip(32);
            index_count += p.count;
            parts.push_back(p);
        }
        std::array<Channel, 14> cs{};
        auto count = m.channels.empty() ? 0u : c.count(4, 14);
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
        Bytes index_data = m.index_buffer;
        io::ByteBuffer decoded_indices;
        auto triangles = packed.triangles;
        if (triangles.num_items) {
            if (m.index_format && index_count * 2 == triangles.num_items) {
                // Some 32-bit buffers are stored as raw pairs of 16-bit items.
                triangles.num_items /= 2;
                triangles.bit_size = 32;
            }
            unsigned stride = m.index_format ? 4 : 2;
            charge(triangles.num_items, stride + 24);
            require(triangles.num_items <= (64u << 20) / stride, "Packed index buffer too large");
            validate(triangles);
            decoded_indices.resize(size_t(triangles.num_items) * stride);
            for (size_t i = 0; i < triangles.num_items; ++i) {
                auto value = unpack(triangles, i);
                auto dst = decoded_indices.data() + i * stride;
                if (m.index_format)
                    io::write_endian(dst, value, endian);
                else {
                    require(value <= 65535, "Invalid 16-bit mesh index");
                    io::write_endian(dst, uint16_t(value), endian);
                }
            }
            index_data = decoded_indices;
        } else
            charge(index_data.size(), 12);
        VertexData data{vertices, cs, m.vertex_buffer.empty() ? streamed : m.vertex_buffer,
                        index_data, m.index_format == 1, parts, {}, endian};
        DecodedMesh out;
        if (packed.vertices.num_items && (data.bytes.empty() || !cs[0].dimension))
            indices(data, out, true);
        else
            out = take(decode(data));
        unpack_attributes(packed, out, vertices);
        out.name = m.name;
        if (!m.skin.empty() && !packed.weights.num_items && out.weights.empty() && out.joints.empty()) {
            Cursor r(m.skin, endian);
            auto n = r.count(32);
            require(!n || n == vertices, "Invalid skin count");
            out.weights.reserve(n);
            out.joints.reserve(n);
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
        if (!m.bind_poses.empty() || packed.bind_poses.num_items) {
            Cursor r(m.bind_poses, endian);
            auto items = packed.bind_poses.num_items;
            require(items % 16 == 0 && items / 16 <= 16384, "Invalid packed bind poses");
            auto matrices = items ? items / 16 : r.count(64, 16384);
            charge(matrices, 64);
            out.bind_poses.reserve(matrices);
            size_t element = 0;
            for (auto n = matrices; n; n--) {
                auto &mat = out.bind_poses.emplace_back();
                for (unsigned i = 0; i < 16; i++) {
                    float a = items ? unpack(packed.bind_poses, element++) : r.get<float>();
                    require(std::isfinite(a), "Invalid bind pose");
                    // Serialized Unity matrices are row-major. glTF stores columns.
                    mat[(i % 4) * 4 + i / 4] = (i % 4 == 0) != (i / 4 == 0) ? -a : a;
                }
            }
        }
        if (!m.blend_shapes.empty() && v.at_least(4, 3)) {
            Cursor r(m.blend_shapes, endian);
            shapes(r, out, limit, endian);
        }
        return out;
    });
}
} // namespace assetstudio::mesh
