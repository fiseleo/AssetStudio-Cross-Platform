#include <gtest/gtest.h>

#include "compression/Compression.hpp"
#include "core/Error.hpp"
#include "core/MemoryBudget.hpp"
#include "exporter/ExportOptions.hpp"
#include "exporter/PipelineExporter.hpp"
#include "io/Endian.hpp"
#include "texture/MultiSliceTexture.hpp"
#include "texture/TextureDecoder.hpp"
#include "unity/addressables/AddressablesCatalog.hpp"
#include "unity/assets/AssetDatabase.hpp"
#include "unity/objects/CoreObjects.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace core = assetstudio::core;
namespace compression = assetstudio::compression;
namespace io = assetstudio::io;
namespace texture = assetstudio::texture;
namespace unity = assetstudio::unity;
namespace exporter = assetstudio::exporter;
namespace fs = std::filesystem;
using core::ErrorCode;
using Bytes = std::vector<uint8_t>;
using Json = nlohmann::json;

std::span<const std::byte> byte_view(const Bytes& bytes) {
    return std::as_bytes(std::span<const uint8_t>(bytes.data(), bytes.size()));
}

template <class T>
void put_le(Bytes& out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    io::write_le(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

template <class T>
void put_be(Bytes& out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    io::write_be(buffer.data(), value);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

void append_zeros(Bytes& out, size_t count) {
    out.resize(out.size() + count, 0);
}

void pad_to(Bytes& out, size_t alignment) {
    const size_t remainder = out.size() % alignment;
    if (remainder) append_zeros(out, alignment - remainder);
}

void append_text(Bytes& out, std::string_view text) {
    for (const char c : text) out.push_back(static_cast<uint8_t>(c));
}

void append_cstr(Bytes& out, std::string_view text) {
    append_text(out, text);
    out.push_back(0);
}

void append_aligned_string(Bytes& out, std::string_view text) {
    put_le<uint32_t>(out, static_cast<uint32_t>(text.size()));
    append_text(out, text);
    pad_to(out, 4);
}

Bytes bytes_from_text(std::string_view text) {
    Bytes out;
    out.reserve(text.size());
    append_text(out, text);
    return out;
}

class TempDir {
  public:
    TempDir() {
        static std::atomic<uint64_t> counter{0};
        const uint64_t id =
            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
            (counter.fetch_add(1) * uint64_t{0x9e3779b97f4a7c15ULL});
        path_ = fs::temp_directory_path() / ("assetstudio_phase6_parity_" + std::to_string(id));
        std::error_code ec;
        fs::create_directories(path_, ec);
        if (ec) path_.clear();
    }
    ~TempDir() {
        if (path_.empty()) return;
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const fs::path& path() const { return path_; }

  private:
    fs::path path_;
};

bool write_file(const fs::path& path, const Bytes& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (!data.empty()) {
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    out.close();
    return out.good();
}

bool write_text_file(const fs::path& path, std::string_view text) {
    return write_file(path, bytes_from_text(text));
}

Bytes read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// ---------------------------------------------------------------------------
// Texture image helpers
// ---------------------------------------------------------------------------

texture::DecodedImage solid_image(uint32_t width, uint32_t height, std::array<uint8_t, 4> color) {
    texture::DecodedImage image{width, height, Bytes(static_cast<size_t>(width) * height * 4, 0)};
    for (size_t i = 0; i < image.rgba.size(); i += 4) {
        for (size_t c = 0; c < 4; ++c) image.rgba[i + c] = color[c];
    }
    return image;
}

void append_solid_pixels(Bytes& out, uint32_t count, std::array<uint8_t, 4> color) {
    for (uint32_t i = 0; i < count; ++i)
        for (const uint8_t value : color) out.push_back(value);
}

void expect_region_color(const texture::DecodedImage& image, uint32_t x0, uint32_t y0,
                         uint32_t width, uint32_t height, std::array<uint8_t, 4> color) {
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t px = x0 + x;
            const uint32_t py = y0 + y;
            const size_t index = (static_cast<size_t>(py) * image.width + px) * 4;
            ASSERT_LE(index + 4, image.rgba.size());
            for (size_t c = 0; c < 4; ++c) {
                EXPECT_EQ(static_cast<int>(image.rgba[index + c]), static_cast<int>(color[c]))
                    << "pixel (" << px << ", " << py << ") channel " << c;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Base64 and Addressables table helpers
// ---------------------------------------------------------------------------

std::string base64_encode(const Bytes& data) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        const uint32_t value = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) |
                               uint32_t(data[i + 2]);
        out.push_back(alphabet[(value >> 18) & 63u]);
        out.push_back(alphabet[(value >> 12) & 63u]);
        out.push_back(alphabet[(value >> 6) & 63u]);
        out.push_back(alphabet[value & 63u]);
        i += 3;
    }
    const size_t remaining = data.size() - i;
    if (remaining == 1) {
        const uint32_t value = uint32_t(data[i]) << 16;
        out.push_back(alphabet[(value >> 18) & 63u]);
        out.push_back(alphabet[(value >> 12) & 63u]);
        out.push_back('=');
        out.push_back('=');
    } else if (remaining == 2) {
        const uint32_t value = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
        out.push_back(alphabet[(value >> 18) & 63u]);
        out.push_back(alphabet[(value >> 12) & 63u]);
        out.push_back(alphabet[(value >> 6) & 63u]);
        out.push_back('=');
    }
    return out;
}

Bytes utf16le(std::string_view text) {
    Bytes out;
    out.reserve(text.size() * 2);
    for (const char ch : text) {
        out.push_back(static_cast<uint8_t>(ch));
        out.push_back(0);
    }
    return out;
}

Bytes typed_ascii(std::string_view text) {
    Bytes out;
    out.push_back(0);
    put_le<int32_t>(out, static_cast<int32_t>(text.size()));
    append_text(out, text);
    return out;
}

Bytes typed_bundle_options(std::string_view class_name, std::string_view json_text) {
    Bytes out;
    out.push_back(7);
    const auto short_string = [&out](std::string_view value) {
        out.push_back(static_cast<uint8_t>(value.size()));
        append_text(out, value);
    };
    short_string("Unity.Addressables");
    short_string(class_name);
    const Bytes text = utf16le(json_text);
    put_le<int32_t>(out, static_cast<int32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    return out;
}

constexpr std::string_view kBundleOptionsJson =
    R"({"m_Hash":"0123456789abcdef0123456789abcdef","m_BundleName":"sample.bundle","m_Crc":123,"m_BundleSize":4096})";

Json build_catalog_json() {
    Bytes key_data;
    const auto add_key = [&key_data](std::string_view key) -> int32_t {
        const int32_t offset = static_cast<int32_t>(key_data.size());
        const Bytes encoded = typed_ascii(key);
        key_data.insert(key_data.end(), encoded.begin(), encoded.end());
        return offset;
    };
    const int32_t key_address = add_key("widget-address");
    const int32_t key_ui = add_key("ui");
    const int32_t key_featured = add_key("featured");
    const int32_t key_bundle_address = add_key("sample-bundle");
    const int32_t key_bundles = add_key("bundles");

    struct BucketSpec {
        int32_t key_offset;
        std::vector<int32_t> entries;
    };
    const std::vector<BucketSpec> buckets{
        {key_address, {0}},
        {key_ui, {0}},
        {key_featured, {0}},
        {key_bundle_address, {1}},
        {key_bundles, {1}},
    };
    Bytes bucket_data;
    put_le<int32_t>(bucket_data, static_cast<int32_t>(buckets.size()));
    for (const auto& bucket : buckets) {
        put_le<int32_t>(bucket_data, bucket.key_offset);
        put_le<int32_t>(bucket_data, static_cast<int32_t>(bucket.entries.size()));
        for (const int32_t entry : bucket.entries) put_le<int32_t>(bucket_data, entry);
    }

    // Entry fields: internal id, provider, dependency bucket, unused hash field,
    // extra data offset, primary key bucket, resource type index.
    Bytes entry_data;
    put_le<int32_t>(entry_data, 2);
    const std::array<std::array<int32_t, 7>, 2> entries{{
        {0, 0, 3, 0, -1, 0, 0},
        {1, 1, -1, 0, 0, 3, 1},
    }};
    for (const auto& entry : entries)
        for (const int32_t field : entry) put_le<int32_t>(entry_data, field);

    Bytes extra_data =
        typed_bundle_options("UnityEngine.AddressableAssets.AssetBundleRequestOptions",
                             kBundleOptionsJson);

    Json root = Json::object();
    root["m_LocatorId"] = "AddressablesMainContentCatalog";
    root["m_InternalIds"] = Json::array();
    root["m_InternalIds"].push_back("Assets/Prefabs/Widget.prefab");
    root["m_InternalIds"].push_back("0#bundles/sample.bundle");
    root["m_InternalIdPrefixes"] = Json::array();
    root["m_InternalIdPrefixes"].push_back("http://example.invalid/cdn/");
    root["m_ProviderIds"] = Json::array();
    root["m_ProviderIds"].push_back("AssetProvider");
    root["m_ProviderIds"].push_back("AssetBundleProvider");
    root["m_resourceTypes"] = Json::array();
    root["m_resourceTypes"].push_back("UnityEngine.GameObject");
    root["m_resourceTypes"].push_back("UnityEngine.AssetBundle");
    root["m_BucketDataString"] = base64_encode(bucket_data);
    root["m_KeyDataString"] = base64_encode(key_data);
    root["m_EntryDataString"] = base64_encode(entry_data);
    root["m_ExtraDataString"] = base64_encode(extra_data);
    return root;
}

Json empty_catalog_json() {
    Bytes entry_data;
    put_le<int32_t>(entry_data, 0);
    Bytes bucket_data;
    put_le<int32_t>(bucket_data, 0);
    Json root = Json::object();
    root["m_InternalIds"] = Json::array();
    root["m_ProviderIds"] = Json::array();
    root["m_resourceTypes"] = Json::array();
    root["m_BucketDataString"] = base64_encode(bucket_data);
    root["m_KeyDataString"] = "";
    root["m_EntryDataString"] = base64_encode(entry_data);
    root["m_ExtraDataString"] = "";
    return root;
}

// ---------------------------------------------------------------------------
// Synthetic SerializedFile and UnityFS builders
// ---------------------------------------------------------------------------

struct SynthObject {
    int64_t path_id = 1;
    int32_t class_id = 0;
    Bytes data;
};

Bytes build_serialized(const std::string& unity_version, int32_t target_platform,
                       const std::vector<SynthObject>& objects) {
    std::vector<int32_t> types;
    std::vector<int32_t> type_ids;
    for (const auto& object : objects) {
        const auto it = std::find(types.begin(), types.end(), object.class_id);
        if (it == types.end()) {
            types.push_back(object.class_id);
            type_ids.push_back(static_cast<int32_t>(types.size() - 1));
        } else {
            type_ids.push_back(static_cast<int32_t>(it - types.begin()));
        }
    }

    Bytes metadata;
    append_cstr(metadata, unity_version);
    put_le<int32_t>(metadata, target_platform);
    metadata.push_back(0); // enable_type_tree = false
    put_le<uint32_t>(metadata, static_cast<uint32_t>(types.size()));
    for (const int32_t class_id : types) {
        put_le<int32_t>(metadata, class_id);
        metadata.push_back(0); // stripped
        put_le<int16_t>(metadata, int16_t{-1});
        if (class_id == 114) append_zeros(metadata, 16);
        append_zeros(metadata, 16); // old type hash
    }
    put_le<uint32_t>(metadata, static_cast<uint32_t>(objects.size()));
    uint64_t cursor = 0;
    for (size_t i = 0; i < objects.size(); ++i) {
        pad_to(metadata, 4);
        put_le<int64_t>(metadata, objects[i].path_id);
        put_le<uint32_t>(metadata, static_cast<uint32_t>(cursor));
        put_le<uint32_t>(metadata, static_cast<uint32_t>(objects[i].data.size()));
        put_le<int32_t>(metadata, type_ids[i]);
        cursor += static_cast<uint64_t>(objects[i].data.size());
    }
    put_le<uint32_t>(metadata, 0); // scripts
    put_le<uint32_t>(metadata, 0); // externals
    append_cstr(metadata, "");     // user information

    const size_t data_offset = (size_t{20} + metadata.size() + 15) & ~size_t{15};
    const size_t file_size = data_offset + static_cast<size_t>(cursor);
    Bytes bytes;
    put_be<uint32_t>(bytes, static_cast<uint32_t>(metadata.size()));
    put_be<uint32_t>(bytes, static_cast<uint32_t>(file_size));
    put_be<uint32_t>(bytes, uint32_t{17});
    put_be<uint32_t>(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(0);
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(data_offset, 0);
    for (const auto& object : objects)
        bytes.insert(bytes.end(), object.data.begin(), object.data.end());
    return bytes;
}

Bytes make_text_asset_object(const std::string& name, const Bytes& script) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, static_cast<uint32_t>(script.size()));
    out.insert(out.end(), script.begin(), script.end());
    pad_to(out, 4);
    return out;
}

Bytes make_slice_texture_object(const std::string& name, int32_t width, int32_t height,
                                int32_t depth, int32_t mip_count, int32_t graphics_format,
                                const Bytes& image_data) {
    Bytes out;
    append_aligned_string(out, name);
    // Version 2019.4 layout: pre-graphics-format bytes and alignment.
    append_zeros(out, 5);
    pad_to(out, 4);
    append_zeros(out, 4); // buffer size / unused field before graphics format
    put_le<int32_t>(out, graphics_format);
    put_le<int32_t>(out, width);
    put_le<int32_t>(out, height);
    put_le<int32_t>(out, depth);
    put_le<int32_t>(out, mip_count);
    append_zeros(out, 4);  // m_DataSize
    append_zeros(out, 24); // texture settings block
    append_zeros(out, 1);  // readable / usage byte
    pad_to(out, 4);
    put_le<uint32_t>(out, static_cast<uint32_t>(image_data.size()));
    out.insert(out.end(), image_data.begin(), image_data.end());
    pad_to(out, 4);
    return out;
}

Bytes compress_bytes(compression::CompressionType codec, const Bytes& input) {
    auto compressed = compression::compress(codec, byte_view(input));
    if (!compressed) {
        throw std::runtime_error("Synthetic compression failed: " + compressed.error().message);
    }
    Bytes out(compressed->size());
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = std::to_integer<uint8_t>((*compressed)[i]);
    return out;
}

Bytes build_single_block_bundle(const Bytes& payload, std::string_view node_path,
                                compression::CompressionType codec) {
    const Bytes stored = compress_bytes(codec, payload);
    Bytes directory(16, 0);
    put_be<uint32_t>(directory, uint32_t{1});
    put_be<uint32_t>(directory, static_cast<uint32_t>(payload.size()));
    put_be<uint32_t>(directory, static_cast<uint32_t>(stored.size()));
    put_be<uint16_t>(directory, static_cast<uint16_t>(static_cast<uint8_t>(codec)));

    put_be<uint32_t>(directory, uint32_t{1});
    put_be<uint64_t>(directory, uint64_t{0});
    put_be<uint64_t>(directory, static_cast<uint64_t>(payload.size()));
    put_be<uint32_t>(directory, uint32_t{0});
    append_cstr(directory, node_path);

    Bytes header;
    append_cstr(header, "UnityFS");
    put_be<uint32_t>(header, uint32_t{8});
    append_cstr(header, "5.x.x");
    append_cstr(header, "2022.3.10f1");
    const size_t size_field_offset = header.size();
    put_be<uint64_t>(header, uint64_t{0});
    put_be<uint32_t>(header, static_cast<uint32_t>(directory.size()));
    put_be<uint32_t>(header, static_cast<uint32_t>(directory.size()));
    put_be<uint32_t>(header, uint32_t{0}); // uncompressed info block
    pad_to(header, 16);

    const uint64_t total =
        static_cast<uint64_t>(header.size() + directory.size() + stored.size());
    io::write_be<uint64_t>(header.data() + size_field_offset, total);
    Bytes bytes(static_cast<size_t>(total), 0);
    std::copy(header.begin(), header.end(), bytes.begin());
    std::copy(directory.begin(), directory.end(),
              bytes.begin() + static_cast<std::ptrdiff_t>(header.size()));
    std::copy(stored.begin(), stored.end(),
              bytes.begin() + static_cast<std::ptrdiff_t>(header.size() + directory.size()));
    return bytes;
}

constexpr std::array<std::array<uint8_t, 4>, 6> kFaceColors{{
    {255, 0, 0, 255},     // +X red
    {0, 255, 0, 255},     // -X green
    {0, 0, 255, 255},     // +Y blue
    {255, 255, 0, 255},   // -Y yellow
    {0, 255, 255, 255},   // +Z cyan
    {255, 0, 255, 255},   // -Z magenta
}};

constexpr std::array<std::array<uint8_t, 4>, 3> kSliceColors{{
    {255, 0, 0, 255},
    {0, 255, 0, 255},
    {0, 0, 255, 255},
}};

} // namespace

// ===========================================================================
// compose_cubemap_cross
// ===========================================================================

TEST(CubemapCrossTest, PlacesSixFacesInExact4x3CrossLayout) {
    constexpr uint32_t face_size = 2;
    std::vector<texture::DecodedImage> faces;
    faces.reserve(6);
    for (const auto& color : kFaceColors)
        faces.push_back(solid_image(face_size, face_size, color));

    auto composed = texture::compose_cubemap_cross(faces);
    ASSERT_TRUE(composed) << composed.error().message;
    const texture::DecodedImage& cross = *composed;
    EXPECT_EQ(cross.width, face_size * 4);
    EXPECT_EQ(cross.height, face_size * 3);
    EXPECT_EQ(cross.rgba.size(), static_cast<size_t>(cross.width) * cross.height * 4);

    // Columns left-to-right, rows top-to-bottom. -1 marks transparent empty cells.
    // Faces are supplied in Unity order: +X, -X, +Y, -Y, +Z, -Z.
    constexpr int cell_face[3][4] = {
        {-1, 2, -1, -1},
        {1, 4, 0, 5},
        {-1, 3, -1, -1},
    };
    for (uint32_t cell_y = 0; cell_y < 3; ++cell_y) {
        for (uint32_t cell_x = 0; cell_x < 4; ++cell_x) {
            const uint32_t x = cell_x * face_size;
            const uint32_t y = cell_y * face_size;
            const int face = cell_face[cell_y][cell_x];
            const std::array<uint8_t, 4> color =
                face >= 0 ? kFaceColors[static_cast<size_t>(face)]
                          : std::array<uint8_t, 4>{0, 0, 0, 0};
            expect_region_color(cross, x, y, face_size, face_size, color);
        }
    }
}

TEST(CubemapCrossTest, RejectsInvalidAndMismatchedFaces) {
    const std::array<uint8_t, 4> color{10, 20, 30, 255};

    auto empty = texture::compose_cubemap_cross(std::span<const texture::DecodedImage>{});
    EXPECT_FALSE(empty);
    EXPECT_EQ(empty.error().code, ErrorCode::CorruptData);

    std::vector<texture::DecodedImage> five(5, solid_image(1, 1, color));
    auto too_few = texture::compose_cubemap_cross(five);
    EXPECT_FALSE(too_few);
    EXPECT_EQ(too_few.error().code, ErrorCode::CorruptData);

    std::vector<texture::DecodedImage> seven(7, solid_image(1, 1, color));
    auto too_many = texture::compose_cubemap_cross(seven);
    EXPECT_FALSE(too_many);

    auto zero_sized = texture::compose_cubemap_cross(
        std::vector<texture::DecodedImage>(6, texture::DecodedImage{0, 0, {}}));
    EXPECT_FALSE(zero_sized);

    std::vector<texture::DecodedImage> mismatched(6, solid_image(2, 2, color));
    mismatched[3] = solid_image(1, 1, color);
    auto different_size = texture::compose_cubemap_cross(mismatched);
    EXPECT_FALSE(different_size);
    EXPECT_EQ(different_size.error().code, ErrorCode::CorruptData);

    std::vector<texture::DecodedImage> mismatched_height(6, solid_image(2, 2, color));
    mismatched_height[2] =
        texture::DecodedImage{2, 1, Bytes(static_cast<size_t>(2 * 1 * 4), 0)};
    auto non_square = texture::compose_cubemap_cross(mismatched_height);
    EXPECT_FALSE(non_square);

    std::vector<texture::DecodedImage> short_buffer(6, solid_image(2, 2, color));
    short_buffer[4].rgba.resize(short_buffer[4].rgba.size() - 1);
    auto truncated_face = texture::compose_cubemap_cross(short_buffer);
    EXPECT_FALSE(truncated_face);
    EXPECT_EQ(truncated_face.error().code, ErrorCode::CorruptData);
}

// ===========================================================================
// decode_texture_array_slices / slice_pitch
// ===========================================================================

TEST(MultiSliceTextureTest, ComputesArrayAndVolumePitchesWithMipChains) {
    auto array = texture::slice_pitch(texture::TextureFormat::RGBA32, 2, 2, 3, 2,
                                      texture::SliceLayout::Array);
    ASSERT_TRUE(array) << array.error().message;
    EXPECT_EQ(array->base_bytes, size_t{16});
    EXPECT_EQ(array->stride, size_t{20});
    EXPECT_EQ(array->total_bytes, size_t{60});

    auto volume = texture::slice_pitch(texture::TextureFormat::RGBA32, 2, 2, 3, 2,
                                       texture::SliceLayout::Volume);
    ASSERT_TRUE(volume) << volume.error().message;
    EXPECT_EQ(volume->base_bytes, size_t{16});
    EXPECT_EQ(volume->stride, size_t{16});
    EXPECT_EQ(volume->total_bytes, size_t{52});

    EXPECT_FALSE(texture::slice_pitch(texture::TextureFormat::RGBA32, 2, 2, 0, 1));
    EXPECT_FALSE(texture::slice_pitch(texture::TextureFormat::RGBA32, 2, 2, 3, 0));
    EXPECT_FALSE(texture::slice_pitch(texture::TextureFormat::RGBA32, 2, 2, 3, 3));
}

TEST(MultiSliceTextureTest, DecodesArraySlicesWithMipChainAndPerSliceColors) {
    constexpr uint32_t width = 2, height = 2, depth = 3, mips = 2;
    Bytes raw;
    for (uint32_t slice = 0; slice < depth; ++slice) {
        append_solid_pixels(raw, width * height, kSliceColors[slice]);
        const std::array<uint8_t, 4> mip_color{
            static_cast<uint8_t>(slice + 10), static_cast<uint8_t>(slice + 20),
            static_cast<uint8_t>(slice + 30), 255};
        append_solid_pixels(raw, 1, mip_color);
    }
    ASSERT_EQ(raw.size(), size_t{60});

    auto slices = texture::decode_texture_array_slices(
        byte_view(raw), texture::TextureFormat::RGBA32, width, height, depth, mips, false,
        texture::SliceLayout::Array);
    ASSERT_TRUE(slices) << slices.error().message;
    ASSERT_EQ(slices->size(), size_t{depth});
    for (uint32_t slice = 0; slice < depth; ++slice) {
        const auto& image = (*slices)[slice];
        EXPECT_EQ(image.width, width);
        EXPECT_EQ(image.height, height);
        EXPECT_EQ(image.rgba.size(), static_cast<size_t>(width) * height * 4);
        expect_region_color(image, 0, 0, width, height, kSliceColors[slice]);
    }
}

TEST(MultiSliceTextureTest, DecodesVolumeSlicesWithMipChainAndPerSliceColors) {
    constexpr uint32_t width = 2, height = 2, depth = 3, mips = 2;
    Bytes raw;
    for (uint32_t slice = 0; slice < depth; ++slice)
        append_solid_pixels(raw, width * height, kSliceColors[slice]);
    // Volume mip 1 has max(1, depth >> 1) = 1 slice.
    append_solid_pixels(raw, 1, std::array<uint8_t, 4>{9, 8, 7, 255});
    ASSERT_EQ(raw.size(), size_t{52});

    auto slices = texture::decode_texture_array_slices(
        byte_view(raw), texture::TextureFormat::RGBA32, width, height, depth, mips, false,
        texture::SliceLayout::Volume);
    ASSERT_TRUE(slices) << slices.error().message;
    ASSERT_EQ(slices->size(), size_t{depth});
    for (uint32_t slice = 0; slice < depth; ++slice) {
        const auto& image = (*slices)[slice];
        EXPECT_EQ(image.width, width);
        EXPECT_EQ(image.height, height);
        expect_region_color(image, 0, 0, width, height, kSliceColors[slice]);
    }
}

TEST(MultiSliceTextureTest, RejectsTruncatedInputAndInvalidSliceLayouts) {
    constexpr uint32_t width = 2, height = 2, depth = 3, mips = 2;
    Bytes raw(59, 0); // one byte short of the 60-byte array layout
    auto truncated = texture::decode_texture_array_slices(
        byte_view(raw), texture::TextureFormat::RGBA32, width, height, depth, mips, false,
        texture::SliceLayout::Array);
    ASSERT_FALSE(truncated);
    EXPECT_EQ(truncated.error().code, ErrorCode::BoundsError);

    Bytes volume_raw(51, 0);
    auto truncated_volume = texture::decode_texture_array_slices(
        byte_view(volume_raw), texture::TextureFormat::RGBA32, width, height, depth, mips, true,
        texture::SliceLayout::Volume);
    ASSERT_FALSE(truncated_volume);
    EXPECT_EQ(truncated_volume.error().code, ErrorCode::BoundsError);

    auto bad_depth = texture::decode_texture_array_slices(
        byte_view(raw), texture::TextureFormat::RGBA32, width, height, 0, mips, false,
        texture::SliceLayout::Array);
    EXPECT_FALSE(bad_depth);

    auto bad_mips = texture::decode_texture_array_slices(
        byte_view(raw), texture::TextureFormat::RGBA32, width, height, depth, 9, false,
        texture::SliceLayout::Array);
    EXPECT_FALSE(bad_mips);
}

TEST(MultiSliceTextureTest, DecodesSyntheticTexture2DArrayAndTexture3DObjects) {
    constexpr int32_t width = 2, height = 2, depth = 3, mips = 2;
    constexpr int32_t graphics_rgba32 = 8;

    Bytes array_raw;
    for (uint32_t slice = 0; slice < static_cast<uint32_t>(depth); ++slice) {
        append_solid_pixels(array_raw, static_cast<uint32_t>(width * height), kSliceColors[slice]);
        append_solid_pixels(array_raw, 1,
                            std::array<uint8_t, 4>{static_cast<uint8_t>(slice), 1, 2, 255});
    }
    Bytes volume_raw;
    for (uint32_t slice = 0; slice < static_cast<uint32_t>(depth); ++slice)
        append_solid_pixels(volume_raw, static_cast<uint32_t>(width * height), kSliceColors[slice]);
    append_solid_pixels(volume_raw, 1, std::array<uint8_t, 4>{7, 6, 5, 255});

    const Bytes array_object =
        make_slice_texture_object("ArrayTexture", width, height, depth, mips, graphics_rgba32,
                                  array_raw);
    const Bytes volume_object =
        make_slice_texture_object("VolumeTexture", width, height, depth, mips, graphics_rgba32,
                                  volume_raw);

    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    const fs::path path = temp.path() / "slice_textures.assets";
    ASSERT_TRUE(write_file(
        path, build_serialized("2019.4.0f1", 5,
                               {{1, 187, array_object}, {2, 117, volume_object}})));

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(path);
    ASSERT_TRUE(loaded) << loaded.error().message;
    ASSERT_EQ(db.records().size(), size_t{2});
    EXPECT_EQ(db.records()[0].class_id, 187);
    EXPECT_EQ(db.records()[0].class_name, "Texture2DArray");
    EXPECT_EQ(db.records()[1].class_id, 117);
    EXPECT_EQ(db.records()[1].class_name, "Texture3D");

    struct Expected {
        size_t record;
        texture::SliceLayout layout;
        const Bytes* raw;
    };
    const std::array<Expected, 2> cases{{
        {0, texture::SliceLayout::Array, &array_raw},
        {1, texture::SliceLayout::Volume, &volume_raw},
    }};
    for (const auto& test_case : cases) {
        const auto& record = db.records()[test_case.record];
        auto object = db.object(record.asset_id);
        ASSERT_TRUE(object) << object.error().message;
        const auto* texture = std::get_if<unity::Texture2D>(&(*object)->value);
        ASSERT_NE(texture, nullptr) << record.name;
        EXPECT_EQ(texture->width, width);
        EXPECT_EQ(texture->height, height);
        EXPECT_EQ(texture->depth, depth);
        EXPECT_EQ(texture->mip_count, mips);
        EXPECT_TRUE(texture->graphics_format);
        EXPECT_EQ(texture->image_data.size(), test_case.raw->size());

        const auto format = texture::graphics_format_to_texture_format(texture->format);
        EXPECT_EQ(static_cast<int32_t>(format),
                  static_cast<int32_t>(texture::TextureFormat::RGBA32));
        auto slices = texture::decode_texture_array_slices(
            texture->image_data, format, static_cast<uint32_t>(width),
            static_cast<uint32_t>(height), static_cast<uint32_t>(depth),
            static_cast<uint32_t>(mips), false, test_case.layout);
        ASSERT_TRUE(slices) << slices.error().message;
        ASSERT_EQ(slices->size(), static_cast<size_t>(depth));
        for (uint32_t slice = 0; slice < static_cast<uint32_t>(depth); ++slice) {
            expect_region_color((*slices)[slice], 0, 0, static_cast<uint32_t>(width),
                                static_cast<uint32_t>(height), kSliceColors[slice]);
        }
    }
}

// ===========================================================================
// AddressablesCatalog and AssetDatabase integration
// ===========================================================================

TEST(AddressablesCatalogTest, ParsesLocationsKeysLabelsAddressesAndDependencies) {
    const Json json = build_catalog_json();
    auto parsed = unity::AddressablesCatalog::parse(json.dump());
    ASSERT_TRUE(parsed) << parsed.error().message;
    const unity::AddressablesCatalog& catalog = *parsed;

    EXPECT_EQ(catalog.locator_id, "AddressablesMainContentCatalog");
    EXPECT_EQ(catalog.layout.groups, size_t{0});
    EXPECT_EQ(catalog.layout.bundles, size_t{1});
    EXPECT_EQ(catalog.layout.assets, size_t{1});
    ASSERT_EQ(catalog.locations.size(), size_t{2});

    const auto& asset = catalog.locations[0];
    EXPECT_EQ(asset.internal_id, "Assets/Prefabs/Widget.prefab");
    EXPECT_EQ(asset.address, "widget-address");
    EXPECT_EQ(asset.provider, "AssetProvider");
    EXPECT_EQ(asset.resource_type, "UnityEngine.GameObject");
    EXPECT_TRUE(asset.extra_data.empty());
    EXPECT_EQ(asset.labels.size(), size_t{2});
    EXPECT_TRUE(std::ranges::find(asset.labels, "ui") != asset.labels.end());
    EXPECT_TRUE(std::ranges::find(asset.labels, "featured") != asset.labels.end());
    ASSERT_EQ(asset.dependencies.size(), size_t{1});
    EXPECT_EQ(asset.dependencies.front(), size_t{1});

    const auto& bundle = catalog.locations[1];
    EXPECT_EQ(bundle.internal_id, "http://example.invalid/cdn/bundles/sample.bundle");
    EXPECT_EQ(bundle.address, "sample-bundle");
    EXPECT_EQ(bundle.provider, "AssetBundleProvider");
    EXPECT_EQ(bundle.resource_type, "UnityEngine.AssetBundle");
    EXPECT_EQ(bundle.extra_data, kBundleOptionsJson);
    ASSERT_EQ(bundle.labels.size(), size_t{1});
    EXPECT_EQ(bundle.labels.front(), "bundles");
    EXPECT_TRUE(bundle.dependencies.empty());

    EXPECT_EQ(catalog.find("widget-address"), &catalog.locations[0]);
    EXPECT_EQ(catalog.find("ui"), &catalog.locations[0]);
    EXPECT_EQ(catalog.find("Assets/Prefabs/Widget.prefab"), &catalog.locations[0]);
    EXPECT_EQ(catalog.find("widget-address", "sample.bundle"), &catalog.locations[0]);
    EXPECT_EQ(catalog.find("sample-bundle"), &catalog.locations[1]);
    EXPECT_EQ(catalog.find("sample.bundle"), &catalog.locations[1]);
    EXPECT_EQ(catalog.find("http://example.invalid/cdn/bundles/sample.bundle"),
              &catalog.locations[1]);
    EXPECT_EQ(catalog.find("does-not-exist"), nullptr);
}

TEST(AddressablesCatalogTest, RejectsCorruptBase64AndTruncatedTablesGracefully) {
    {
        Json json = empty_catalog_json();
        json["m_BucketDataString"] = "ABC"; // not a multiple of four base64 chars
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
        EXPECT_NE(parsed.error().message.find("base64"), std::string::npos);
    }
    {
        Json json = empty_catalog_json();
        json["m_KeyDataString"] = "!!!!";
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
        EXPECT_NE(parsed.error().message.find("base64"), std::string::npos);
    }
    {
        Json json = empty_catalog_json();
        json["m_ExtraDataString"] = "AA=A"; // misplaced padding
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
        EXPECT_NE(parsed.error().message.find("padding"), std::string::npos);
    }
    {
        Json json = empty_catalog_json();
        json["m_BucketDataString"] = base64_encode(Bytes{1, 0}); // shorter than count header
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
        EXPECT_NE(parsed.error().message.find("Truncated"), std::string::npos);
    }
    {
        Json json = empty_catalog_json();
        Bytes entry_data;
        put_le<int32_t>(entry_data, 1);
        append_zeros(entry_data, 8);
        json["m_EntryDataString"] = base64_encode(entry_data);
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        // Valid base64 tables, but trailing bytes after the bucket list.
        Json json = empty_catalog_json();
        Bytes bucket_data;
        put_le<int32_t>(bucket_data, 0);
        bucket_data.push_back(0);
        json["m_BucketDataString"] = base64_encode(bucket_data);
        auto parsed = unity::AddressablesCatalog::parse(json.dump());
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().code, ErrorCode::CorruptData);
    }
    {
        auto invalid_json = unity::AddressablesCatalog::parse("{not valid json");
        ASSERT_FALSE(invalid_json);
        EXPECT_EQ(invalid_json.error().code, ErrorCode::CorruptData);
        auto array_root = unity::AddressablesCatalog::parse("[]");
        ASSERT_FALSE(array_root);
        EXPECT_EQ(array_root.error().code, ErrorCode::CorruptData);
        auto empty = unity::AddressablesCatalog::parse("");
        ASSERT_FALSE(empty);
        EXPECT_EQ(empty.error().code, ErrorCode::CorruptData);
    }
}

TEST(AddressablesCatalogTest, SummarizesBuildLayoutReferencesAndGroupsFallback) {
    Json layout = Json::object();
    layout["BuildResultHash"] = "layout-hash-123";
    Json refs = Json::array();
    const auto add_ref = [&refs](const char* class_name) {
        Json ref = Json::object();
        ref["type"] = Json::object();
        ref["type"]["class"] = class_name;
        refs.push_back(std::move(ref));
    };
    add_ref("BuildLayout/Group");
    add_ref("BuildLayout/Bundle");
    add_ref("BuildLayout/Bundle");
    add_ref("BuildLayout/ExplicitAsset");
    add_ref("BuildLayout/ExplicitAsset");
    add_ref("BuildLayout/ExplicitAsset");
    add_ref("Other/Class");
    Json incomplete_ref = Json::object();
    incomplete_ref["type"] = Json::object();
    refs.push_back(std::move(incomplete_ref));
    layout["references"] = Json::object();
    layout["references"]["RefIds"] = std::move(refs);

    auto parsed = unity::AddressablesCatalog::parse(layout.dump());
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(parsed->locator_id, "layout-hash-123");
    EXPECT_EQ(parsed->layout.groups, size_t{1});
    EXPECT_EQ(parsed->layout.bundles, size_t{2});
    EXPECT_EQ(parsed->layout.assets, size_t{3});
    EXPECT_TRUE(parsed->locations.empty());

    Json groups = Json::object();
    groups["references"] = Json::object();
    groups["Groups"] = Json::array();
    for (size_t group_index = 0; group_index < 2; ++group_index) {
        Json group = Json::object();
        group["Bundles"] = Json::array();
        const size_t bundle_count = group_index == 0 ? size_t{2} : size_t{1};
        for (size_t bundle_index = 0; bundle_index < bundle_count; ++bundle_index) {
            Json bundle = Json::object();
            bundle["AssetCount"] = uint64_t{group_index == 0 ? (bundle_index + 2) : 1};
            group["Bundles"].push_back(std::move(bundle));
        }
        groups["Groups"].push_back(std::move(group));
    }
    auto fallback = unity::AddressablesCatalog::parse(groups.dump());
    ASSERT_TRUE(fallback) << fallback.error().message;
    EXPECT_TRUE(fallback->locator_id.empty());
    EXPECT_EQ(fallback->layout.groups, size_t{2});
    EXPECT_EQ(fallback->layout.bundles, size_t{3});
    EXPECT_EQ(fallback->layout.assets, size_t{6});
}

TEST(AssetDatabaseAddressablesTest, AttachesCatalogAndResolvesAssetAddress) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());
    const Bytes script = bytes_from_text("attached catalog asset");
    const fs::path asset_path = temp.path() / "sample.bundle";
    ASSERT_TRUE(write_file(
        asset_path,
        build_serialized("2019.4.0f1", 5,
                         {{1, 49, make_text_asset_object("widget-address", script)}})));

    const fs::path catalog_path = temp.path() / "catalog.json";
    ASSERT_TRUE(write_text_file(catalog_path, build_catalog_json().dump()));

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(asset_path);
    ASSERT_TRUE(loaded) << loaded.error().message;
    ASSERT_EQ(db.records().size(), size_t{1});
    const unity::AssetRecord& record = db.records().front();
    EXPECT_EQ(record.name, "widget-address");
    EXPECT_EQ(db.address(record), nullptr);

    auto attached = db.attach_addressables_catalog(catalog_path);
    ASSERT_TRUE(attached) << attached.error().message;
    const unity::AddressablesCatalog::Location* location = db.address(record);
    ASSERT_NE(location, nullptr);
    EXPECT_EQ(location->internal_id, "Assets/Prefabs/Widget.prefab");
    EXPECT_EQ(location->address, "widget-address");
    EXPECT_EQ(location->provider, "AssetProvider");
    EXPECT_TRUE(std::ranges::find(location->labels, "ui") != location->labels.end());
    ASSERT_EQ(location->dependencies.size(), size_t{1});
    EXPECT_EQ(location->dependencies.front(), size_t{1});

    unity::AssetQuery query;
    query.container = "widget";
    auto matches = db.query(query);
    ASSERT_TRUE(matches) << matches.error().message;
    ASSERT_EQ(matches->size(), size_t{1});
    EXPECT_EQ((*matches)[0], &record);

    auto missing = db.attach_addressables_catalog(temp.path() / "missing-catalog.json");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::IoError);
}

// ===========================================================================
// Same-bundle compressed block reuse in PipelineExporter
// ===========================================================================

TEST(PipelineExporterBlockReuseTest, ReusesCompressedBlockAcrossObjectsInOneBundle) {
    TempDir temp;
    ASSERT_FALSE(temp.path().empty());

    std::vector<SynthObject> objects;
    std::vector<std::pair<std::string, Bytes>> expected;
    for (uint32_t i = 0; i < 4; ++i) {
        const std::string name = "SharedObject" + std::to_string(i);
        const Bytes script = bytes_from_text("payload-" + std::to_string(i) + "-shared-block");
        objects.push_back(
            {static_cast<int64_t>(i + 1), 49, make_text_asset_object(name, script)});
        expected.emplace_back(name, script);
    }
    const Bytes serialized = build_serialized("2019.4.0f1", 5, objects);
    const fs::path bundle_path = temp.path() / "shared_block.bundle";
    ASSERT_TRUE(write_file(bundle_path,
                           build_single_block_bundle(serialized, "CAB-parity-shared",
                                                     compression::CompressionType::LZ4)));

    unity::AssetDatabase db(core::MemoryBudget(64u << 20));
    auto loaded = db.load(bundle_path);
    ASSERT_TRUE(loaded) << loaded.error().message;
    ASSERT_EQ(db.records().size(), expected.size());
    EXPECT_EQ(db.cache_stats().hits.load(), uint64_t{0});
    EXPECT_EQ(db.cache_stats().misses.load(), uint64_t{0});

    exporter::ExportOptions options;
    options.output_dir = temp.path() / "out";
    options.format = "txt";
    options.threads = 2;
    options.io_threads = 2;
    options.memory_limit_bytes = 32u << 20;
    auto report = exporter::PipelineExporter::run(db, options);
    ASSERT_TRUE(report) << report.error().message;
    EXPECT_EQ(report->exported, static_cast<uint64_t>(expected.size()));
    EXPECT_EQ(report->failed, uint64_t{0});
    EXPECT_EQ(report->skipped, uint64_t{0});
    EXPECT_TRUE(report->errors.empty());
    EXPECT_GT(report->block_cache_hits, uint64_t{0});
    EXPECT_GT(report->block_cache_misses, uint64_t{0});

    uint64_t expected_bytes = 0;
    for (const auto& entry : expected) {
        const fs::path output_path = options.output_dir / "TextAsset" / (entry.first + ".txt");
        ASSERT_TRUE(fs::is_regular_file(output_path)) << output_path;
        EXPECT_EQ(read_file(output_path), entry.second);
        expected_bytes += entry.second.size();
    }
    EXPECT_EQ(report->bytes_written, expected_bytes);
}
