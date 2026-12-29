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
};
struct Sprite : NamedObject {
    std::array<float, 4> rect{}, border{};
    std::array<float, 2> offset{}, pivot{};
    float pixels_to_units = 0;
    PPtr<> atlas;
    PPtr<Texture2D> texture;
};
struct Mesh : NamedObject {
    uint32_t sub_mesh_count = 0, vertex_count = 0, index_format = 0;
    ByteView index_buffer, vertex_buffer;
    StreamingInfo stream;
};
struct Shader : NamedObject {
    std::vector<std::string> properties;
    uint32_t sub_shader_count = 0;
    ByteView script, compressed_blob;
};
struct Material : NamedObject {
    PPtr<Shader> shader;
    std::vector<std::string> keywords;
    uint32_t lightmap_flags = 0;
};
struct AudioClip : NamedObject {
    int32_t channels = 0, frequency = 0, bits_per_sample = 0, format = 0;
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
