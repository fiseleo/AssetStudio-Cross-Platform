#pragma once
#include "unity/objects/CoreObjects.hpp"
namespace assetstudio::mesh {
enum class VertexFormat : uint8_t {
    Float32,
    Float16,
    UNorm8,
    SNorm8,
    UNorm16,
    SNorm16,
    UInt8,
    SInt8,
    UInt16,
    SInt16,
    UInt32,
    SInt32
};
struct Channel {
    uint8_t stream, offset;
    VertexFormat format;
    uint8_t dimension;
};
struct Stream {
    size_t offset, stride;
};
struct SubMesh {
    uint32_t first_byte, count, topology = 0, base_vertex = 0;
};
struct VertexData {
    uint32_t count;
    std::span<const Channel> channels;
    unity::ByteView bytes, indices;
    bool indices32 = false;
    std::span<const SubMesh> submeshes{};
    std::span<const Stream> streams{};
    std::endian endian = std::endian::little;
};
using Vec3 = std::array<float, 3>;
using Vec4 = std::array<float, 4>;
struct MorphTarget {
    std::string name;
    std::vector<Vec3> positions, normals, tangents;
    float full_weight = 100;
};
struct Primitive {
    std::vector<uint32_t> indices;
    unsigned mode = 4;
    std::string material, texture_uri;
};
struct DecodedMesh {
    std::string name;
    std::vector<Vec3> positions, normals;
    std::vector<Vec4> tangents, colors, weights;
    std::array<std::vector<std::array<float, 2>>, 8> uv;
    std::vector<std::array<uint16_t, 4>> joints;
    std::vector<std::array<float, 16>> bind_poses;
    std::vector<Primitive> primitives;
    std::vector<MorphTarget> morph_targets;
};
class MeshDecoder {
  public:
    // PackedQuatVector uses one 32-bit word per quaternion.
    static core::Result<Vec4> unpack_quaternion(const unity::PackedQuatVector &, size_t index);
    // Reflect X, reverse triangle winding and convert UVs to top-left origin.
    static core::Result<DecodedMesh> decode(const VertexData &, bool right_handed = true);
    static core::Result<DecodedMesh> decode(const unity::CoreObject &, unity::ByteView streamed = {},
                                            size_t max_bytes = 256u << 20);
};
} // namespace assetstudio::mesh
