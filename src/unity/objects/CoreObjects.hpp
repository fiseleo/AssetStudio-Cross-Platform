#pragma once
#include "ObjectBase.hpp"
#include <variant>
namespace assetstudio::unity {
using ByteView = std::span<const std::byte>;
struct NamedObject {
    std::string name;
};
struct AssetInfo {
    int32_t preload_index, preload_size;
    PPtr<> asset;
};
struct AssetBundle : NamedObject {
    std::vector<PPtr<>> preload;
    std::multimap<std::string, AssetInfo> container;
};
struct Texture2D : NamedObject {
    int32_t width = 0, height = 0, format = 0, mip_count = 0;
    ByteView image_data;
    StreamingInfo stream;
    int32_t depth = 1;
    bool graphics_format = false;
    std::vector<uint8_t> platform_blob;
    int32_t target_platform = 0;
};
struct Sprite : NamedObject {
    std::array<float, 4> rect{}, border{};
    std::array<float, 2> offset{}, pivot{};
    float pixels_to_units = 0;
    PPtr<> atlas;
    PPtr<Texture2D> texture;
    PPtr<> alpha_texture;
    std::array<float, 4> texture_rect{};
    bool has_texture_rect = false;
    uint32_t settings_raw = 0;
    float downscale_multiplier = 1.0f;
    std::vector<uint8_t> render_data_key;
};
struct PackedIntVector {
    uint32_t num_items = 0;
    ByteView data;
    uint8_t bit_size = 0;
};
struct PackedFloatVector : PackedIntVector {
    float range = 0, start = 0;
};
struct PackedQuatVector {
    uint32_t num_items = 0;
    ByteView data;
};
struct CompressedMesh {
    PackedFloatVector vertices, uv, bind_poses, normals, tangents, float_colors;
    PackedIntVector weights, normal_signs, tangent_signs, bone_indices, triangles, colors;
    uint32_t uv_info = 0;
};
struct Mesh : NamedObject {
    uint32_t sub_mesh_count = 0, vertex_count = 0, index_format = 0;
    ByteView index_buffer, vertex_buffer;
    StreamingInfo stream;
    CompressedMesh compressed_mesh;
    ByteView sub_meshes, channels, blend_shapes, bind_poses, skin;
    std::vector<uint32_t> bone_name_hashes;
};
using ShaderTable = std::vector<std::vector<uint32_t>>;
struct ShaderSubProgram {
    uint32_t blob_index = 0;
    int gpu_type = 0, hardware_tier = 0;
};
struct SerializedProgram {
    std::string stage;
    std::vector<ShaderSubProgram> sub_programs;
    std::vector<std::vector<ShaderSubProgram>> player_sub_programs;
    ShaderTable parameter_blob_indices;
};
struct ShaderPass {
    std::string name;
    int32_t type = 0;
    std::vector<SerializedProgram> programs;
};
struct Shader : NamedObject {
    std::vector<std::string> properties;
    uint32_t sub_shader_count = 0;
    ByteView script, compressed_blob;
    std::vector<ShaderPass> passes;
    std::vector<uint32_t> platforms;
    ShaderTable offsets, compressed_lengths, decompressed_lengths;
    bool segmented = false;
};
struct Material : NamedObject {
    PPtr<Shader> shader;
    std::vector<std::string> keywords;
    uint32_t lightmap_flags = 0;
};
struct AudioClip : NamedObject {
    int32_t channels = 0, frequency = 0, bits_per_sample = 0, format = 0;
    int32_t sound_type = 0; // Pre-5 FMODSoundType
    float length = 0;
    StreamingInfo stream;
    ByteView audio_data;
};
struct MonoBehaviour : NamedObject {
    PPtr<> game_object, script;
    bool enabled = false;
    ByteView script_data;
};
struct UnknownObject {
    ByteView bytes;
};
using ObjectValue = std::variant<NamedObject, AssetBundle, Texture2D, Sprite, Mesh, Material, Shader,
                                 AudioClip, MonoBehaviour, UnknownObject>;
// The reader pins all spans in value.
struct CoreObject {
    ObjectReader reader;
    ObjectValue value;
    core::Result<nlohmann::json> dump() const { return reader.dump(); }
};
// Parse only a media header. An empty stream path means an offset within the object.
using MediaHeader = std::variant<Texture2D, AudioClip>;
core::Result<MediaHeader> media_header(const SerializedFile &, const ResourceFile &, int32_t class_id);
core::Result<CoreObject> parse_object(ObjectReader);
core::Result<std::string> object_name(const SerializedFile &, const ObjectInfo &);
} // namespace assetstudio::unity
