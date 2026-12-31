#include <gtest/gtest.h>

#include "audio/AudioDecoder.hpp"
#include "compression/Compression.hpp"
#include "core/BufferPool.hpp"
#include "core/Error.hpp"
#include "core/Half.hpp"
#include "core/MemoryBudget.hpp"
#include "exporter/ExportOptions.hpp"
#include "io/Endian.hpp"
#include "mesh/MeshDecoder.hpp"
#include "mesh/FbxExporter.hpp"
#include "mesh/MeshExporter.hpp"
#include "shader/ShaderDecompiler.hpp"
#include "shader/ShaderInspector.hpp"
#include "texture/ImageEncoder.hpp"
#include "texture/SimdTextureOps.hpp"
#include "texture/SpriteExtractor.hpp"
#include "texture/TextureDecoder.hpp"
#include "unity/assets/AssetDatabase.hpp"
#include "unity/bundles/BundleReader.hpp"
#include "unity/objects/CoreObjects.hpp"
#include "unity/objects/ObjectBase.hpp"
#include "unity/serialized/SerializedFile.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace core = assetstudio::core;
namespace compression = assetstudio::compression;
namespace io = assetstudio::io;
namespace unity = assetstudio::unity;
namespace texture = assetstudio::texture;
namespace mesh = assetstudio::mesh;
namespace audio = assetstudio::audio;
namespace shader = assetstudio::shader;
using core::ErrorCode;
using Json = nlohmann::json;
using Bytes = std::vector<uint8_t>;

std::span<const std::byte> byte_view(const Bytes& bytes) {
    return std::as_bytes(std::span<const uint8_t>(bytes.data(), bytes.size()));
}

std::vector<std::byte> byte_vec(const Bytes& bytes) {
    std::vector<std::byte> out(bytes.size());
    for (size_t i = 0; i < bytes.size(); ++i) out[i] = static_cast<std::byte>(bytes[i]);
    return out;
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
    while (out.size() % alignment) out.push_back(0);
}

void append_aligned_string(Bytes& out, std::string_view text) {
    put_le<uint32_t>(out, static_cast<uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    pad_to(out, 4);
}

void append_cstr(Bytes& out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

std::array<uint8_t, 4> pixel_at(const texture::DecodedImage& d, uint32_t x, uint32_t y) {
    const size_t i = (static_cast<size_t>(y) * d.width + x) * 4;
    return {d.rgba[i], d.rgba[i + 1], d.rgba[i + 2], d.rgba[i + 3]};
}

uint8_t normalized_float(float f) {
    return !(f > 0) ? 0 : f >= 1 ? 255 : static_cast<uint8_t>(f * 255 + 0.5f);
}

std::array<uint8_t, 4> rgb565_expected(uint16_t v) {
    const unsigned r = (v >> 11) & 31;
    const unsigned g = (v >> 5) & 63;
    const unsigned b = v & 31;
    return {static_cast<uint8_t>((r << 3) | (r >> 2)), static_cast<uint8_t>((g << 2) | (g >> 4)),
            static_cast<uint8_t>((b << 3) | (b >> 2)), 255};
}

struct BitWriter {
    std::array<uint8_t, 16> data{};
    unsigned bit = 0;

    void write(uint32_t value, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            if ((value >> i) & 1u) data[(bit + i) / 8] |= static_cast<uint8_t>(1u << ((bit + i) % 8));
        }
        bit += count;
    }
};

// ---------------------------------------------------------------------------
// Synthetic BC6H block helpers
// ---------------------------------------------------------------------------

void set_bc6h_bits(std::array<uint8_t, 16>& block, unsigned pos, uint32_t value, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        if ((value >> i) & 1u)
            block[(pos + i) / 8] |= static_cast<uint8_t>(1u << ((pos + i) % 8));
    }
}

struct Bc6hModeSpec {
    uint32_t descriptor;
    unsigned precision;
    std::array<unsigned, 3> delta;
};

// Builds a block whose endpoints are all equal to the base values (zero deltas
// and zero weights), with the mode's leading descriptor bits set correctly.
std::array<uint8_t, 16> make_bc6h_block(const Bc6hModeSpec& spec,
                                        std::array<uint32_t, 3> base) {
    std::array<uint8_t, 16> block{};
    set_bc6h_bits(block, 0, spec.descriptor, 5);
    const unsigned low_bits = std::min(spec.precision, 10u);
    for (unsigned c = 0; c < 3; ++c) {
        const unsigned base_pos = 5 + c * 10;
        const unsigned endpoint1_pos = 35 + c * 10;
        set_bc6h_bits(block, base_pos, base[c], low_bits);
        for (unsigned i = 10; i < spec.precision; ++i) {
            const unsigned pos = endpoint1_pos + spec.delta[c] + spec.precision - 1 - i;
            set_bc6h_bits(block, pos, (base[c] >> i) & 1u, 1);
        }
    }
    return block;
}

int bc6h_sign_extend(int value, unsigned width) {
    const int sign = 1 << (width - 1);
    return (value ^ sign) - sign;
}

int bc6h_unquantize(int value, unsigned width, bool is_signed) {
    if (width == 16 || value == 0) return value;
    if (!is_signed) {
        if (value == (1 << width) - 1) return 65535;
        return ((value << 16) + 32768) >> width;
    }
    const int magnitude = value < 0 ? -value : value;
    const int result = magnitude >= (1 << (width - 1)) - 1
                           ? 32767
                           : ((magnitude << 15) + 16384) >> (width - 1);
    return value < 0 ? -result : result;
}

float bc6h_reference_float(uint32_t encoded, unsigned width, bool is_signed) {
    int value = static_cast<int>(encoded);
    if (is_signed) value = bc6h_sign_extend(value, width);
    const int unquantized = bc6h_unquantize(value, width, is_signed);
    const int scaled = unquantized * 31 / (is_signed ? 32 : 64);
    const uint16_t half_bits = static_cast<uint16_t>(scaled < 0 ? 0x8000 | -scaled : scaled);
    return core::half_to_float(half_bits);
}

// ---------------------------------------------------------------------------
// CRC32 and PNG inspection
// ---------------------------------------------------------------------------

uint32_t crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (unsigned k = 0; k < 8; ++k)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

struct PngChunk {
    std::string type;
    Bytes data;
};

std::vector<PngChunk> inspect_png_chunks(const Bytes& out) {
    std::vector<PngChunk> chunks;
    const std::array<uint8_t, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
    if (out.size() < 8 || !std::equal(signature.begin(), signature.end(), out.begin())) {
        ADD_FAILURE() << "invalid PNG signature";
        return chunks;
    }
    size_t pos = 8;
    while (pos + 12 <= out.size()) {
        const uint32_t len = io::read_be<uint32_t>(out.data() + pos);
        if (static_cast<size_t>(len) + 12 > out.size() - pos) {
            ADD_FAILURE() << "truncated PNG chunk";
            return chunks;
        }
        std::string type(reinterpret_cast<const char*>(out.data() + pos + 4), 4);
        const uint32_t stored = io::read_be<uint32_t>(out.data() + pos + 8 + len);
        const uint32_t actual = crc32(out.data() + pos + 4, static_cast<size_t>(len) + 4);
        EXPECT_EQ(stored, actual) << "CRC mismatch in chunk " << type;
        chunks.push_back({std::move(type),
                          Bytes(out.begin() + static_cast<std::ptrdiff_t>(pos + 8),
                                out.begin() + static_cast<std::ptrdiff_t>(pos + 8 + len))});
        pos += static_cast<size_t>(len) + 12;
        if (chunks.back().type == "IEND") break;
    }
    EXPECT_EQ(pos, out.size()) << "trailing bytes after IEND";
    return chunks;
}

int paeth_predictor(int a, int b, int c) {
    const int x = std::abs(b - c), y = std::abs(a - c), z = std::abs(a + b - 2 * c);
    return x <= y && x <= z ? a : y <= z ? b : c;
}

void validate_png(const texture::DecodedImage& source, texture::ExportPreset preset,
                  const Bytes& out) {
    const auto chunks = inspect_png_chunks(out);
    ASSERT_GE(chunks.size(), 3u);
    EXPECT_EQ(chunks.front().type, "IHDR");
    EXPECT_EQ(chunks.back().type, "IEND");
    ASSERT_EQ(chunks.front().data.size(), 13u);
    const auto& ihdr = chunks.front().data;
    EXPECT_EQ(io::read_be<uint32_t>(ihdr.data()), source.width);
    EXPECT_EQ(io::read_be<uint32_t>(ihdr.data() + 4), source.height);
    EXPECT_EQ(ihdr[8], 8);
    EXPECT_EQ(ihdr[9], 6);
    EXPECT_EQ(ihdr[10], 0);
    EXPECT_EQ(ihdr[11], 0);
    EXPECT_EQ(ihdr[12], 0);
    Bytes idat;
    bool saw_iend = false;
    for (const auto& c : chunks) {
        if (c.type == "IDAT") idat.insert(idat.end(), c.data.begin(), c.data.end());
        if (c.type == "IEND") {
            saw_iend = true;
            EXPECT_TRUE(c.data.empty());
        }
    }
    EXPECT_TRUE(saw_iend);
    ASSERT_FALSE(idat.empty());
    const size_t row = static_cast<size_t>(source.width) * 4;
    const size_t scan_size = (row + 1) * source.height;
    auto decompressed =
        compression::decompress(compression::CompressionType::Zlib, byte_view(idat), scan_size);
    ASSERT_TRUE(decompressed) << decompressed.error().message;
    ASSERT_EQ(decompressed->size(), scan_size);
    Bytes scan(scan_size);
    for (size_t i = 0; i < scan_size; ++i) scan[i] = std::to_integer<uint8_t>((*decompressed)[i]);
    Bytes reconstructed(static_cast<size_t>(source.width) * source.height * 4);
    for (uint32_t y = 0; y < source.height; ++y) {
        const uint8_t filter = scan[static_cast<size_t>(y) * (row + 1)];
        const uint8_t expected_filter = preset == texture::ExportPreset::Fast
                                            ? 0
                                            : preset == texture::ExportPreset::Small
                                                ? 4
                                                : (y == 0 ? 1 : 2);
        EXPECT_EQ(filter, expected_filter) << "row " << y;
        for (size_t i = 0; i < row; ++i) {
            const int raw = scan[static_cast<size_t>(y) * (row + 1) + 1 + i];
            const int left = i >= 4 ? reconstructed[static_cast<size_t>(y) * row + i - 4] : 0;
            const int up = y ? reconstructed[static_cast<size_t>(y - 1) * row + i] : 0;
            const int upleft = (y && i >= 4) ? reconstructed[static_cast<size_t>(y - 1) * row + i - 4] : 0;
            int predictor = 0;
            switch (filter) {
            case 0: predictor = 0; break;
            case 1: predictor = left; break;
            case 2: predictor = up; break;
            case 3: predictor = (left + up) / 2; break;
            case 4: predictor = paeth_predictor(left, up, upleft); break;
            default: ADD_FAILURE() << "unsupported PNG filter " << filter; break;
            }
            reconstructed[static_cast<size_t>(y) * row + i] =
                static_cast<uint8_t>((raw + predictor) & 0xFF);
        }
    }
    EXPECT_EQ(reconstructed, source.rgba);
}

// ---------------------------------------------------------------------------
// Synthetic serialized file helper (for CoreObject-backed inspector tests)
// ---------------------------------------------------------------------------

Bytes build_serialized(const std::string& unity_version, int32_t target_platform,
                       std::pair<int32_t, Bytes> object) {
    Bytes metadata;
    append_cstr(metadata, unity_version);
    put_le<int32_t>(metadata, target_platform);
    metadata.push_back(0); // enable_type_tree = false
    put_le<uint32_t>(metadata, 1);
    put_le<int32_t>(metadata, object.first);
    metadata.push_back(0); // stripped
    put_le<int16_t>(metadata, -1);
    if (object.first == 114) append_zeros(metadata, 16);
    append_zeros(metadata, 16); // old type hash
    put_le<uint32_t>(metadata, 1);
    pad_to(metadata, 4);
    put_le<int64_t>(metadata, 1);
    put_le<uint32_t>(metadata, 0);
    put_le<uint32_t>(metadata, static_cast<uint32_t>(object.second.size()));
    put_le<int32_t>(metadata, 0);
    put_le<uint32_t>(metadata, 0); // scripts
    put_le<uint32_t>(metadata, 0); // externals
    append_cstr(metadata, "");     // user information

    const size_t data_offset = (20 + metadata.size() + 15) & ~size_t{15};
    const size_t file_size = data_offset + object.second.size();
    Bytes bytes;
    put_be<uint32_t>(bytes, static_cast<uint32_t>(metadata.size()));
    put_be<uint32_t>(bytes, static_cast<uint32_t>(file_size));
    put_be<uint32_t>(bytes, 17);
    put_be<uint32_t>(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(0);
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(data_offset, 0);
    bytes.insert(bytes.end(), object.second.begin(), object.second.end());
    return bytes;
}

std::optional<unity::CoreObject> make_core_object(const std::string& unity_version, int32_t class_id,
                                                  const Bytes& object) {
    auto file_bytes = build_serialized(unity_version, 5, {class_id, object});
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(byte_vec(file_bytes)));
    if (!parsed) {
        ADD_FAILURE() << "SerializedFile::parse failed: " << parsed.error().message;
        return std::nullopt;
    }
    auto file = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
    core::BufferPool pool(core::MemoryBudget(16u << 20));
    auto reader = unity::ObjectReader::open(file, 0, pool);
    if (!reader) {
        ADD_FAILURE() << "ObjectReader::open failed: " << reader.error().message;
        return std::nullopt;
    }
    auto value = unity::parse_object(std::move(*reader));
    if (!value) {
        ADD_FAILURE() << "parse_object failed: " << value.error().message;
        return std::nullopt;
    }
    return std::optional<unity::CoreObject>(std::move(*value));
}

// ===========================================================================
// TextureDecoder
// ===========================================================================

TEST(TextureDecoderTest, DecodesUncompressedPackedFormats) {
    const std::array<uint8_t, 16> rgba{10, 20, 30, 40, 50, 60, 70, 80,
                                       90, 100, 110, 120, 130, 140, 150, 160};
    auto decoded = texture::TextureDecoder::decode(texture::TextureFormat::RGBA32, 2, 2,
                                                   byte_view(Bytes(rgba.begin(), rgba.end())), false);
    ASSERT_TRUE(decoded) << decoded.error().message;
    EXPECT_EQ(decoded->width, 2u);
    EXPECT_EQ(decoded->height, 2u);
    EXPECT_EQ(decoded->rgba, Bytes(rgba.begin(), rgba.end()));

    auto flipped = texture::TextureDecoder::decode(texture::TextureFormat::RGBA32, 2, 2,
                                                   byte_view(Bytes(rgba.begin(), rgba.end())), true);
    ASSERT_TRUE(flipped);
    EXPECT_EQ(Bytes(flipped->rgba.begin(), flipped->rgba.begin() + 8), Bytes(rgba.begin() + 8, rgba.end()));
    EXPECT_EQ(Bytes(flipped->rgba.begin() + 8, flipped->rgba.end()), Bytes(rgba.begin(), rgba.begin() + 8));

    Bytes argb;
    for (size_t i = 0; i < rgba.size(); i += 4) {
        argb.insert(argb.end(), {rgba[i + 3], rgba[i], rgba[i + 1], rgba[i + 2]});
    }
    auto d_argb = texture::TextureDecoder::decode(texture::TextureFormat::ARGB32, 2, 2,
                                                  byte_view(argb), false);
    ASSERT_TRUE(d_argb);
    EXPECT_EQ(d_argb->rgba, Bytes(rgba.begin(), rgba.end()));

    Bytes bgra;
    for (size_t i = 0; i < rgba.size(); i += 4) {
        bgra.insert(bgra.end(), {rgba[i + 2], rgba[i + 1], rgba[i], rgba[i + 3]});
    }
    auto d_bgra = texture::TextureDecoder::decode(texture::TextureFormat::BGRA32, 2, 2,
                                                  byte_view(bgra), false);
    ASSERT_TRUE(d_bgra);
    EXPECT_EQ(d_bgra->rgba, Bytes(rgba.begin(), rgba.end()));

    Bytes rgb;
    Bytes rgb_expected;
    const std::array<std::array<uint8_t, 3>, 4> triples{{{1, 2, 3}, {4, 5, 6}, {7, 8, 9}, {10, 11, 12}}};
    for (auto t : triples) {
        rgb.insert(rgb.end(), t.begin(), t.end());
        rgb_expected.insert(rgb_expected.end(), {t[0], t[1], t[2], 255});
    }
    auto d_rgb = texture::TextureDecoder::decode(texture::TextureFormat::RGB24, 2, 2, byte_view(rgb), false);
    ASSERT_TRUE(d_rgb);
    EXPECT_EQ(d_rgb->rgba, rgb_expected);
}

TEST(TextureDecoderTest, DecodesSingleAndTwoChannelFormats) {
    Bytes r8{12, 34, 56, 78};
    auto d_r8 = texture::TextureDecoder::decode(texture::TextureFormat::R8, 2, 2, byte_view(r8), false);
    ASSERT_TRUE(d_r8);
    EXPECT_EQ(pixel_at(*d_r8, 0, 0), (std::array<uint8_t, 4>{12, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_r8, 1, 0), (std::array<uint8_t, 4>{34, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_r8, 0, 1), (std::array<uint8_t, 4>{56, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_r8, 1, 1), (std::array<uint8_t, 4>{78, 0, 0, 255}));

    Bytes alpha{0, 64, 128, 255};
    auto d_alpha = texture::TextureDecoder::decode(texture::TextureFormat::Alpha8, 2, 2,
                                                   byte_view(alpha), false);
    ASSERT_TRUE(d_alpha);
    EXPECT_EQ(pixel_at(*d_alpha, 0, 0), (std::array<uint8_t, 4>{255, 255, 255, 0}));
    EXPECT_EQ(pixel_at(*d_alpha, 1, 0), (std::array<uint8_t, 4>{255, 255, 255, 64}));
    EXPECT_EQ(pixel_at(*d_alpha, 0, 1), (std::array<uint8_t, 4>{255, 255, 255, 128}));
    EXPECT_EQ(pixel_at(*d_alpha, 1, 1), (std::array<uint8_t, 4>{255, 255, 255, 255}));

    Bytes r16;
    const std::array<uint16_t, 4> r16_values{0, 0x8080, 0xFFFF, 0x1234};
    for (auto v : r16_values) put_le<uint16_t>(r16, v);
    auto d_r16 = texture::TextureDecoder::decode(texture::TextureFormat::R16, 2, 2, byte_view(r16), false);
    ASSERT_TRUE(d_r16);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t expected = static_cast<uint8_t>((static_cast<unsigned>(r16_values[i]) + 128) / 257);
        const auto p = pixel_at(*d_r16, i % 2, i / 2);
        EXPECT_EQ(p, (std::array<uint8_t, 4>{expected, 0, 0, 255}));
    }

    Bytes rg16{10, 20, 30, 40, 50, 60, 70, 80};
    auto d_rg16 = texture::TextureDecoder::decode(texture::TextureFormat::RG16, 2, 2,
                                                  byte_view(rg16), false);
    ASSERT_TRUE(d_rg16);
    EXPECT_EQ(pixel_at(*d_rg16, 0, 0), (std::array<uint8_t, 4>{10, 20, 0, 255}));
    EXPECT_EQ(pixel_at(*d_rg16, 1, 0), (std::array<uint8_t, 4>{30, 40, 0, 255}));
    EXPECT_EQ(pixel_at(*d_rg16, 0, 1), (std::array<uint8_t, 4>{50, 60, 0, 255}));
    EXPECT_EQ(pixel_at(*d_rg16, 1, 1), (std::array<uint8_t, 4>{70, 80, 0, 255}));
}

TEST(TextureDecoderTest, DecodesPacked16BitFormats) {
    const std::array<uint16_t, 4> colors565{0xF800, 0x07E0, 0x001F, 0xFFFF};
    Bytes data565;
    for (auto v : colors565) put_le<uint16_t>(data565, v);
    auto d565 = texture::TextureDecoder::decode(texture::TextureFormat::RGB565, 2, 2,
                                                byte_view(data565), false);
    ASSERT_TRUE(d565);
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(pixel_at(*d565, i % 2, i / 2), rgb565_expected(colors565[i]));

    const std::array<uint16_t, 4> colors4444{0xF00F, 0x0F00, 0x1234, 0xFFFF};
    Bytes data4444;
    for (auto v : colors4444) put_le<uint16_t>(data4444, v);
    auto d4444 = texture::TextureDecoder::decode(texture::TextureFormat::RGBA4444, 2, 2,
                                                 byte_view(data4444), false);
    ASSERT_TRUE(d4444);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint16_t v = colors4444[i];
        const std::array<uint8_t, 4> expected{
            static_cast<uint8_t>(((v >> 12) & 15) * 17), static_cast<uint8_t>(((v >> 8) & 15) * 17),
            static_cast<uint8_t>(((v >> 4) & 15) * 17), static_cast<uint8_t>((v & 15) * 17)};
        EXPECT_EQ(pixel_at(*d4444, i % 2, i / 2), expected);
    }

    // ARGB4444 has alpha in the high nibble and blue in the low nibble.
    Bytes data_argb4444;
    put_le<uint16_t>(data_argb4444, 0x8F00);
    auto d_argb = texture::TextureDecoder::decode(texture::TextureFormat::ARGB4444, 1, 1,
                                                  byte_view(data_argb4444), false);
    ASSERT_TRUE(d_argb);
    EXPECT_EQ(pixel_at(*d_argb, 0, 0), (std::array<uint8_t, 4>{255, 0, 0, 136}));
}

TEST(TextureDecoderTest, DecodesFloatAndHalfFormats) {
    const std::array<float, 4> rf{0.0f, 0.25f, 0.5f, 1.0f};
    Bytes data_rf;
    for (float f : rf) put_le<float>(data_rf, f);
    auto d_rf = texture::TextureDecoder::decode(texture::TextureFormat::RFloat, 2, 2,
                                                byte_view(data_rf), false);
    ASSERT_TRUE(d_rf);
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(pixel_at(*d_rf, i % 2, i / 2),
                  (std::array<uint8_t, 4>{normalized_float(rf[i]), 0, 0, 255}));

    Bytes data_rgf;
    const std::array<std::array<float, 2>, 4> rgf{{{0.0f, 1.0f}, {0.5f, 0.25f}, {1.0f, 0.0f}, {0.75f, 0.5f}}};
    for (auto p : rgf) {
        put_le<float>(data_rgf, p[0]);
        put_le<float>(data_rgf, p[1]);
    }
    auto d_rgf = texture::TextureDecoder::decode(texture::TextureFormat::RGFloat, 2, 2,
                                                 byte_view(data_rgf), false);
    ASSERT_TRUE(d_rgf);
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(pixel_at(*d_rgf, i % 2, i / 2),
                  (std::array<uint8_t, 4>{normalized_float(rgf[i][0]), normalized_float(rgf[i][1]), 0, 255}));

    Bytes data_rgbaf;
    const std::array<std::array<float, 4>, 4> rgbaf{{{0, 0, 0, 0}, {0.25f, 0.5f, 0.75f, 1}, {1, 0.5f, 0, 0.25f}, {0.5f, 1, 0.25f, 0.75f}}};
    for (auto p : rgbaf)
        for (float f : p) put_le<float>(data_rgbaf, f);
    auto d_rgbaf = texture::TextureDecoder::decode(texture::TextureFormat::RGBAFloat, 2, 2,
                                                   byte_view(data_rgbaf), false);
    ASSERT_TRUE(d_rgbaf);
    for (uint32_t i = 0; i < 4; ++i) {
        const auto p = rgbaf[i];
        EXPECT_EQ(pixel_at(*d_rgbaf, i % 2, i / 2),
                  (std::array<uint8_t, 4>{normalized_float(p[0]), normalized_float(p[1]),
                                          normalized_float(p[2]), normalized_float(p[3])}));
    }

    const std::array<std::array<uint16_t, 4>, 4> half_pixels{{
        {0x0000, 0x3800, 0x3C00, 0x3400},
        {0x3C00, 0x3800, 0x0000, 0x3C00},
        {0x3800, 0x3400, 0x3C00, 0x3800},
        {0x3400, 0x3C00, 0x3800, 0x0000},
    }};
    Bytes data_half;
    for (auto p : half_pixels)
        for (uint16_t h : p) put_le<uint16_t>(data_half, h);
    auto d_half = texture::TextureDecoder::decode(texture::TextureFormat::RGBAHalf, 2, 2,
                                                  byte_view(data_half), false);
    ASSERT_TRUE(d_half);
    for (uint32_t i = 0; i < 4; ++i) {
        const auto p = half_pixels[i];
        std::array<uint8_t, 4> expected{};
        for (size_t c = 0; c < 4; ++c) expected[c] = normalized_float(core::half_to_float(p[c]));
        EXPECT_EQ(pixel_at(*d_half, i % 2, i / 2), expected);
    }
}

TEST(TextureDecoderTest, DecodesBCnFormats) {
    // DXT1/BC1: red and blue endpoints with 4-colour mode.
    Bytes dxt1;
    put_le<uint16_t>(dxt1, 0xF800);
    put_le<uint16_t>(dxt1, 0x001F);
    uint32_t indices = 0;
    for (uint32_t i = 0; i < 16; ++i) indices |= (i % 4u) << (2 * i);
    put_le<uint32_t>(dxt1, indices);
    auto d_dxt1 = texture::TextureDecoder::decode(texture::TextureFormat::DXT1, 4, 4,
                                                  byte_view(dxt1), false);
    ASSERT_TRUE(d_dxt1) << d_dxt1.error().message;
    EXPECT_EQ(d_dxt1->width, 4u);
    EXPECT_EQ(d_dxt1->height, 4u);
    EXPECT_EQ(pixel_at(*d_dxt1, 0, 0), (std::array<uint8_t, 4>{255, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_dxt1, 1, 0), (std::array<uint8_t, 4>{0, 0, 255, 255}));
    EXPECT_EQ(pixel_at(*d_dxt1, 2, 0), (std::array<uint8_t, 4>{170, 0, 85, 255}));
    EXPECT_EQ(pixel_at(*d_dxt1, 3, 0), (std::array<uint8_t, 4>{85, 0, 170, 255}));

    // Non-multiple-of-four dimensions consume one block per 4x4 tile.
    Bytes odd_blocks = dxt1;
    odd_blocks.insert(odd_blocks.end(), dxt1.begin(), dxt1.end());
    auto d_odd = texture::TextureDecoder::decode(texture::TextureFormat::BC1, 5, 3,
                                                 byte_view(odd_blocks), false);
    ASSERT_TRUE(d_odd);
    EXPECT_EQ(d_odd->width, 5u);
    EXPECT_EQ(d_odd->height, 3u);
    EXPECT_EQ(pixel_at(*d_odd, 4, 0), (std::array<uint8_t, 4>{255, 0, 0, 255}));

    // DXT5/BC3: alpha block with endpoints 255/0 and indices 0/1.
    Bytes dxt5;
    put_le<uint16_t>(dxt5, 0x00FF); // a0 = 255, a1 = 0
    dxt5.insert(dxt5.end(), {0x08, 0, 0, 0, 0, 0});
    put_le<uint16_t>(dxt5, 0xF800);
    put_le<uint16_t>(dxt5, 0x001F);
    put_le<uint32_t>(dxt5, indices);
    auto d_dxt5 = texture::TextureDecoder::decode(texture::TextureFormat::BC3, 4, 4,
                                                  byte_view(dxt5), false);
    ASSERT_TRUE(d_dxt5) << d_dxt5.error().message;
    EXPECT_EQ(pixel_at(*d_dxt5, 0, 0), (std::array<uint8_t, 4>{255, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_dxt5, 1, 0), (std::array<uint8_t, 4>{0, 0, 255, 0}));
    EXPECT_EQ(pixel_at(*d_dxt5, 2, 0), (std::array<uint8_t, 4>{170, 0, 85, 255}));

    // BC4: single red channel with interpolated indices.
    Bytes bc4;
    {
        uint64_t packed = 200u | (50u << 8);
        for (uint32_t i = 0; i < 16; ++i) packed |= uint64_t(i % 8u) << (16 + 3 * i);
        for (unsigned j = 0; j < 8; ++j) bc4.push_back(static_cast<uint8_t>((packed >> (8 * j)) & 0xFF));
    }
    auto d_bc4 = texture::TextureDecoder::decode(texture::TextureFormat::BC4, 4, 4,
                                                 byte_view(bc4), false);
    ASSERT_TRUE(d_bc4);
    EXPECT_EQ(pixel_at(*d_bc4, 0, 0), (std::array<uint8_t, 4>{200, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_bc4, 1, 0), (std::array<uint8_t, 4>{50, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_bc4, 2, 0), (std::array<uint8_t, 4>{178, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*d_bc4, 3, 1), (std::array<uint8_t, 4>{71, 0, 0, 255}));

    // BC5: two channels (R and G) from two BC4-like blocks.
    Bytes bc5 = bc4;
    Bytes green_block;
    {
        uint64_t packed = 10u | (220u << 8); // a0 <= a1 (6-value mode)
        for (uint32_t i = 0; i < 16; ++i) packed |= uint64_t((i + 1) % 6u) << (16 + 3 * i);
        for (unsigned j = 0; j < 8; ++j) green_block.push_back(static_cast<uint8_t>((packed >> (8 * j)) & 0xFF));
    }
    bc5.insert(bc5.end(), green_block.begin(), green_block.end());
    auto d_bc5 = texture::TextureDecoder::decode(texture::TextureFormat::BC5, 4, 4,
                                                 byte_view(bc5), false);
    ASSERT_TRUE(d_bc5);
    EXPECT_EQ(pixel_at(*d_bc5, 0, 0), (std::array<uint8_t, 4>{200, 220, 0, 255}));
    EXPECT_EQ(pixel_at(*d_bc5, 1, 0), (std::array<uint8_t, 4>{50, 52, 0, 255}));

    // BC7 mode 6 with 4-bit indices spanning the endpoint range.
    BitWriter bits;
    bits.write(1u << 6, 7); // mode 6
    const std::array<uint32_t, 8> endpoints{0, 127, 0, 127, 0, 127, 0, 127};
    for (uint32_t e : endpoints) bits.write(e, 7);
    bits.write(0, 1);
    bits.write(0, 1);
    bits.write(0, 3); // anchor pixel index
    for (uint32_t i = 1; i < 16; ++i) bits.write(i, 4);
    EXPECT_EQ(bits.bit, 128u);
    Bytes bc7(bits.data.begin(), bits.data.end());
    auto d_bc7 = texture::TextureDecoder::decode(texture::TextureFormat::BC7, 4, 4,
                                                 byte_view(bc7), false);
    ASSERT_TRUE(d_bc7) << d_bc7.error().message;
    std::vector<std::array<uint8_t, 4>> unique_pixels;
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x) {
            auto p = pixel_at(*d_bc7, x, y);
            if (std::find(unique_pixels.begin(), unique_pixels.end(), p) == unique_pixels.end())
                unique_pixels.push_back(p);
        }
    EXPECT_GE(unique_pixels.size(), 8u);
    const auto first = pixel_at(*d_bc7, 0, 0);
    const auto last = pixel_at(*d_bc7, 3, 3);
    EXPECT_NE(first, last);
    EXPECT_GT(last[3], first[3]);

    // Truncated block data is rejected with a bounds error.
    for (texture::TextureFormat f : {texture::TextureFormat::DXT1, texture::TextureFormat::DXT5,
                                     texture::TextureFormat::BC4, texture::TextureFormat::BC5,
                                     texture::TextureFormat::BC7}) {
        Bytes short_data(f == texture::TextureFormat::DXT1 || f == texture::TextureFormat::BC4 ? 7 : 15, 0);
        auto truncated = texture::TextureDecoder::decode(f, 4, 4, byte_view(short_data), false);
        ASSERT_FALSE(truncated);
        EXPECT_EQ(truncated.error().code, ErrorCode::BoundsError);
    }
}

TEST(TextureDecoderBC6HTest, DecodesTwoSubsetAndOneSubsetModesInBothApis) {
    const std::array<Bc6hModeSpec, 8> modes{{
        {0u, 10, {5, 5, 5}},    // mode 0, two-subset
        {1u, 7, {6, 6, 6}},     // mode 1, two-subset
        {2u, 11, {5, 4, 4}},    // mode 2, two-subset
        {18u, 8, {6, 5, 5}},    // mode 6, two-subset
        {3u, 10, {10, 10, 10}}, // mode 10, one-subset
        {7u, 11, {9, 9, 9}},    // mode 11, one-subset
        {11u, 12, {8, 8, 8}},   // mode 12, one-subset
        {15u, 16, {4, 4, 4}},   // mode 13, one-subset
    }};
    for (const auto& spec : modes) {
        const uint32_t max_value = (1u << spec.precision) - 1u;
        const std::array<uint32_t, 3> base{{max_value / 8u, max_value / 4u, max_value / 2u}};
        const auto block = make_bc6h_block(spec, base);
        const Bytes data(block.begin(), block.end());
        for (texture::TextureFormat format :
             {texture::TextureFormat::BC6H, texture::TextureFormat::BC6H_SF16}) {
            const bool is_signed = format == texture::TextureFormat::BC6H_SF16;
            const std::array<float, 3> expected{{
                bc6h_reference_float(base[0], spec.precision, is_signed),
                bc6h_reference_float(base[1], spec.precision, is_signed),
                bc6h_reference_float(base[2], spec.precision, is_signed),
            }};
            auto rgba = texture::TextureDecoder::decode(format, 4, 4, byte_view(data), false);
            ASSERT_TRUE(rgba) << "descriptor " << spec.descriptor;
            EXPECT_EQ(rgba->width, 4u);
            EXPECT_EQ(rgba->height, 4u);
            ASSERT_EQ(rgba->rgba.size(), 64u);
            auto hdr = texture::TextureDecoder::decode_hdr(format, 4, 4, byte_view(data), false);
            ASSERT_TRUE(hdr) << "descriptor " << spec.descriptor;
            EXPECT_EQ(hdr->width, 4u);
            EXPECT_EQ(hdr->height, 4u);
            ASSERT_EQ(hdr->rgba.size(), 64u);
            for (uint32_t i = 0; i < 16; ++i) {
                const auto p = pixel_at(*rgba, i % 4, i / 4);
                EXPECT_EQ(p[3], 255);
                EXPECT_LE(p[0], p[1]);
                EXPECT_LE(p[1], p[2]);
                EXPECT_GT(p[2], 0);
                EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 0], expected[0]) << "descriptor " << spec.descriptor;
                EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 1], expected[1]) << "descriptor " << spec.descriptor;
                EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 2], expected[2]) << "descriptor " << spec.descriptor;
                EXPECT_EQ(hdr->rgba[i * 4 + 3], 1.0f);
            }
        }
    }
}

TEST(TextureDecoderBC6HTest, ReservedModeReturnsSafeZeroOutput) {
    const Bytes reserved(16, 0xFF); // prefix 11 with suffix >= 100 is reserved.
    for (texture::TextureFormat format :
         {texture::TextureFormat::BC6H, texture::TextureFormat::BC6H_SF16}) {
        auto rgba = texture::TextureDecoder::decode(format, 4, 4, byte_view(reserved), false);
        ASSERT_TRUE(rgba);
        ASSERT_EQ(rgba->rgba.size(), 64u);
        auto hdr = texture::TextureDecoder::decode_hdr(format, 4, 4, byte_view(reserved), false);
        ASSERT_TRUE(hdr);
        ASSERT_EQ(hdr->rgba.size(), 64u);
        for (uint32_t i = 0; i < 16; ++i) {
            EXPECT_EQ(pixel_at(*rgba, i % 4, i / 4), (std::array<uint8_t, 4>{0, 0, 0, 255}));
            EXPECT_EQ(hdr->rgba[i * 4 + 0], 0.0f);
            EXPECT_EQ(hdr->rgba[i * 4 + 1], 0.0f);
            EXPECT_EQ(hdr->rgba[i * 4 + 2], 0.0f);
            EXPECT_EQ(hdr->rgba[i * 4 + 3], 1.0f);
        }
    }
}

TEST(TextureDecoderBC6HTest, DecodesNonMultipleOfFourDimensions) {
    const Bc6hModeSpec spec{7u, 11, {9, 9, 9}};
    const std::array<uint32_t, 3> left_base{{256u, 512u, 1024u}};
    const std::array<uint32_t, 3> right_base{{1024u, 512u, 256u}};
    const auto left = make_bc6h_block(spec, left_base);
    const auto right = make_bc6h_block(spec, right_base);
    Bytes data(left.begin(), left.end());
    data.insert(data.end(), right.begin(), right.end());

    auto rgba = texture::TextureDecoder::decode(texture::TextureFormat::BC6H, 5, 3,
                                                byte_view(data), false);
    ASSERT_TRUE(rgba) << rgba.error().message;
    EXPECT_EQ(rgba->width, 5u);
    EXPECT_EQ(rgba->height, 3u);
    ASSERT_EQ(rgba->rgba.size(), 5u * 3u * 4u);
    auto hdr = texture::TextureDecoder::decode_hdr(texture::TextureFormat::BC6H, 5, 3,
                                                   byte_view(data), false);
    ASSERT_TRUE(hdr) << hdr.error().message;
    EXPECT_EQ(hdr->width, 5u);
    EXPECT_EQ(hdr->height, 3u);
    ASSERT_EQ(hdr->rgba.size(), 5u * 3u * 4u);

    const std::array<float, 3> left_expected{{
        bc6h_reference_float(left_base[0], spec.precision, false),
        bc6h_reference_float(left_base[1], spec.precision, false),
        bc6h_reference_float(left_base[2], spec.precision, false),
    }};
    const std::array<float, 3> right_expected{{
        bc6h_reference_float(right_base[0], spec.precision, false),
        bc6h_reference_float(right_base[1], spec.precision, false),
        bc6h_reference_float(right_base[2], spec.precision, false),
    }};
    for (uint32_t y = 0; y < 3; ++y) {
        for (uint32_t x = 0; x < 5; ++x) {
            const auto& expected = x < 4 ? left_expected : right_expected;
            EXPECT_EQ(pixel_at(*rgba, x, y)[3], 255);
            const size_t hdr_index = (static_cast<size_t>(y) * 5u + x) * 4u;
            EXPECT_FLOAT_EQ(hdr->rgba[hdr_index + 0], expected[0]);
            EXPECT_FLOAT_EQ(hdr->rgba[hdr_index + 1], expected[1]);
            EXPECT_FLOAT_EQ(hdr->rgba[hdr_index + 2], expected[2]);
            EXPECT_EQ(hdr->rgba[hdr_index + 3], 1.0f);
        }
    }
}

TEST(TextureDecoderBC6HTest, ToneMappingIsMonotonicWithOpaqueAlpha) {
    // Mode 10 (one-subset): endpoint 0 is black, endpoint 1 is 511, and the
    // pixel weights ramp from index 0 to 15 across the block.
    std::array<uint8_t, 16> block{};
    set_bc6h_bits(block, 0, 3u, 5); // mode 10 descriptor
    for (unsigned c = 0; c < 3; ++c) set_bc6h_bits(block, 35 + c * 10, 511u, 10);
    set_bc6h_bits(block, 65, 0u, 3); // anchor pixel index 0
    for (unsigned i = 1; i < 16; ++i) set_bc6h_bits(block, 68 + (i - 1) * 4, i, 4);
    const Bytes data(block.begin(), block.end());

    for (texture::TextureFormat format :
         {texture::TextureFormat::BC6H, texture::TextureFormat::BC6H_SF16}) {
        auto rgba = texture::TextureDecoder::decode(format, 4, 4, byte_view(data), false);
        ASSERT_TRUE(rgba);
        auto hdr = texture::TextureDecoder::decode_hdr(format, 4, 4, byte_view(data), false);
        ASSERT_TRUE(hdr);

        int previous_rgba = -1;
        float previous_hdr = -1.0f;
        for (uint32_t i = 0; i < 16; ++i) {
            const auto p = pixel_at(*rgba, i % 4, i / 4);
            EXPECT_EQ(p[3], 255);
            EXPECT_EQ(p[0], p[1]);
            EXPECT_EQ(p[1], p[2]);
            EXPECT_GE(static_cast<int>(p[0]), previous_rgba);
            previous_rgba = static_cast<int>(p[0]);

            const float r = hdr->rgba[i * 4 + 0];
            EXPECT_EQ(r, hdr->rgba[i * 4 + 1]);
            EXPECT_EQ(r, hdr->rgba[i * 4 + 2]);
            EXPECT_EQ(hdr->rgba[i * 4 + 3], 1.0f);
            EXPECT_GE(r, previous_hdr);
            previous_hdr = r;
        }
        EXPECT_GE(previous_rgba, 180);
        EXPECT_LT(pixel_at(*rgba, 0, 0)[0], 255);
        EXPECT_GT(previous_hdr, 0.0f);
    }
}

TEST(TextureDecoderBC6HTest, SignedNegativeEndpointsPreservedAndClamped) {
    const Bc6hModeSpec spec{15u, 16, {4, 4, 4}}; // mode 13, one-subset
    const std::array<uint32_t, 3> base{{0x3C00u, 0xBC00u, 0x3800u}};
    const auto block = make_bc6h_block(spec, base);
    const Bytes data(block.begin(), block.end());

    auto rgb = texture::TextureDecoder::decode(texture::TextureFormat::BC6H_SF16, 4, 4,
                                               byte_view(data), false);
    ASSERT_TRUE(rgb) << rgb.error().message;
    auto hdr = texture::TextureDecoder::decode_hdr(texture::TextureFormat::BC6H_SF16, 4, 4,
                                                   byte_view(data), false);
    ASSERT_TRUE(hdr) << hdr.error().message;
    const std::array<float, 3> expected{{
        bc6h_reference_float(base[0], spec.precision, true),
        bc6h_reference_float(base[1], spec.precision, true),
        bc6h_reference_float(base[2], spec.precision, true),
    }};
    EXPECT_LT(expected[1], 0.0f);
    for (uint32_t i = 0; i < 16; ++i) {
        const auto p = pixel_at(*rgb, i % 4, i / 4);
        EXPECT_EQ(p[3], 255);
        EXPECT_GT(p[0], 0);
        EXPECT_EQ(p[1], 0);
        EXPECT_GT(p[2], 0);
        EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 0], expected[0]);
        EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 1], expected[1]);
        EXPECT_FLOAT_EQ(hdr->rgba[i * 4 + 2], expected[2]);
        EXPECT_EQ(hdr->rgba[i * 4 + 3], 1.0f);
    }
}

TEST(TextureDecoderBC6HTest, RejectsTruncatedAndInvalidInput) {
    const Bytes short_block(15, 0);
    const Bytes short_odd(31, 0); // 5x3 needs two 16-byte blocks.
    const Bytes full_block(16, 0);
    for (texture::TextureFormat format :
         {texture::TextureFormat::BC6H, texture::TextureFormat::BC6H_SF16}) {
        auto rgba = texture::TextureDecoder::decode(format, 4, 4, byte_view(short_block), false);
        ASSERT_FALSE(rgba);
        EXPECT_EQ(rgba.error().code, ErrorCode::BoundsError);
        auto hdr = texture::TextureDecoder::decode_hdr(format, 4, 4,
                                                       byte_view(short_block), false);
        ASSERT_FALSE(hdr);
        EXPECT_EQ(hdr.error().code, ErrorCode::BoundsError);

        auto odd_rgba = texture::TextureDecoder::decode(format, 5, 3, byte_view(short_odd), false);
        ASSERT_FALSE(odd_rgba);
        EXPECT_EQ(odd_rgba.error().code, ErrorCode::BoundsError);
        auto odd_hdr = texture::TextureDecoder::decode_hdr(format, 5, 3,
                                                           byte_view(short_odd), false);
        ASSERT_FALSE(odd_hdr);
        EXPECT_EQ(odd_hdr.error().code, ErrorCode::BoundsError);

        auto zero_width = texture::TextureDecoder::decode(format, 0, 4,
                                                          byte_view(full_block), false);
        ASSERT_FALSE(zero_width);
        EXPECT_EQ(zero_width.error().code, ErrorCode::LimitExceeded);
        auto zero_height = texture::TextureDecoder::decode_hdr(format, 4, 0,
                                                               byte_view(full_block), false);
        ASSERT_FALSE(zero_height);
        EXPECT_EQ(zero_height.error().code, ErrorCode::LimitExceeded);
    }
}

TEST(TextureDecoderTest, DecodesETCFormats) {
    Bytes block{0xF0, 0x80, 0x40, 0x00, 0xAA, 0xAA, 0x00, 0x00};
    auto etc1 = texture::TextureDecoder::decode(texture::TextureFormat::ETC1, 4, 4,
                                                byte_view(block), false);
    ASSERT_TRUE(etc1) << etc1.error().message;
    EXPECT_EQ(etc1->width, 4u);
    EXPECT_EQ(etc1->height, 4u);
    EXPECT_EQ(pixel_at(*etc1, 0, 0), (std::array<uint8_t, 4>{255, 138, 70, 255}));
    // ETC pixel ordering maps block index 4 to image position (0, 1).
    EXPECT_EQ(pixel_at(*etc1, 0, 1), (std::array<uint8_t, 4>{253, 134, 66, 255}));
    std::vector<std::array<uint8_t, 4>> colors;
    for (uint32_t i = 0; i < 16; ++i) {
        auto p = pixel_at(*etc1, i % 4, i / 4);
        if (std::find(colors.begin(), colors.end(), p) == colors.end()) colors.push_back(p);
    }
    EXPECT_GE(colors.size(), 4u);

    auto etc2 = texture::TextureDecoder::decode(texture::TextureFormat::ETC2_RGB, 4, 4,
                                                byte_view(block), false);
    ASSERT_TRUE(etc2);
    EXPECT_EQ(etc2->rgba, etc1->rgba);

    // ETC2 RGBA1 differential block (opaque, diff bit set).
    Bytes rgba1{0x80, 0x80, 0x80, 0x02, 0xAA, 0xAA, 0xAA, 0xAA};
    auto d_rgba1 = texture::TextureDecoder::decode(texture::TextureFormat::ETC2_RGBA1, 4, 4,
                                                   byte_view(rgba1), false);
    ASSERT_TRUE(d_rgba1);
    EXPECT_EQ(d_rgba1->width, 4u);
    for (uint32_t i = 0; i < 16; ++i) {
        const auto p = pixel_at(*d_rgba1, i % 4, i / 4);
        EXPECT_EQ(p[3], 255);
        EXPECT_GT(static_cast<int>(p[0]) + p[1] + p[2], 0);
    }

    // ETC2 RGBA8: constant alpha block + an individual colour block.
    Bytes rgba8{0x80, 0x00, 0, 0, 0, 0, 0, 0};
    rgba8.insert(rgba8.end(), block.begin(), block.end());
    auto d_rgba8 = texture::TextureDecoder::decode(texture::TextureFormat::ETC2_RGBA8, 4, 4,
                                                   byte_view(rgba8), false);
    ASSERT_TRUE(d_rgba8);
    for (uint32_t i = 0; i < 16; ++i) {
        const auto p = pixel_at(*d_rgba8, i % 4, i / 4);
        const auto base = pixel_at(*etc1, i % 4, i / 4);
        EXPECT_EQ(p[0], base[0]);
        EXPECT_EQ(p[1], base[1]);
        EXPECT_EQ(p[2], base[2]);
        EXPECT_EQ(p[3], 128);
    }

    Bytes short_data(7, 0);
    auto truncated = texture::TextureDecoder::decode(texture::TextureFormat::ETC1, 4, 4,
                                                     byte_view(short_data), false);
    ASSERT_FALSE(truncated);
    EXPECT_EQ(truncated.error().code, ErrorCode::BoundsError);
}

TEST(TextureDecoderTest, DecodesAstcBlockSizes) {
    struct AstcCase {
        texture::TextureFormat format;
        uint32_t edge;
    };
    const std::array<AstcCase, 12> cases{{
        {texture::TextureFormat::ASTC_RGB_4x4, 4},
        {texture::TextureFormat::ASTC_RGB_5x5, 5},
        {texture::TextureFormat::ASTC_RGB_6x6, 6},
        {texture::TextureFormat::ASTC_RGB_8x8, 8},
        {texture::TextureFormat::ASTC_RGB_10x10, 10},
        {texture::TextureFormat::ASTC_RGB_12x12, 12},
        {texture::TextureFormat::ASTC_RGBA_4x4, 4},
        {texture::TextureFormat::ASTC_RGBA_5x5, 5},
        {texture::TextureFormat::ASTC_RGBA_6x6, 6},
        {texture::TextureFormat::ASTC_RGBA_8x8, 8},
        {texture::TextureFormat::ASTC_RGBA_10x10, 10},
        {texture::TextureFormat::ASTC_RGBA_12x12, 12},
    }};
    const std::array<std::array<uint8_t, 4>, 4> kernels{{
        {200, 100, 50, 255},
        {10, 220, 30, 255},
        {40, 60, 230, 255},
        {250, 240, 10, 128},
    }};
    for (const auto& c : cases) {
        Bytes blocks;
        for (const auto& k : kernels) {
            std::array<uint8_t, 16> block{};
            block[0] = 0xFC;
            block[1] = 0x01; // LDR void extent
            block[9] = k[0];
            block[11] = k[1];
            block[13] = k[2];
            block[15] = k[3];
            blocks.insert(blocks.end(), block.begin(), block.end());
        }
        const uint32_t width = c.edge + 1;
        const uint32_t height = c.edge + 1;
        auto decoded = texture::TextureDecoder::decode(c.format, width, height, byte_view(blocks), false);
        ASSERT_TRUE(decoded) << "edge " << c.edge;
        EXPECT_EQ(decoded->width, width);
        EXPECT_EQ(decoded->height, height);
        EXPECT_EQ(pixel_at(*decoded, 0, 0), kernels[0]);
        EXPECT_EQ(pixel_at(*decoded, c.edge, 0), kernels[1]);
        EXPECT_EQ(pixel_at(*decoded, 0, c.edge), kernels[2]);
        EXPECT_EQ(pixel_at(*decoded, c.edge, c.edge), kernels[3]);
    }
}

TEST(TextureDecoderTest, ValidatesDimensionsAndTruncatedInput) {
    const Bytes pixels(16, 0x55);
    EXPECT_EQ(texture::TextureDecoder::level_size(texture::TextureFormat::RGBA32, 2, 2), 16u);
    EXPECT_EQ(texture::TextureDecoder::level_size(texture::TextureFormat::DXT1, 5, 3), 16u);
    EXPECT_EQ(texture::TextureDecoder::level_size(texture::TextureFormat::ASTC_8x8, 9, 1), 32u);

    auto zero_width = texture::TextureDecoder::level_size(texture::TextureFormat::RGBA32, 0, 4);
    ASSERT_FALSE(zero_width);
    EXPECT_EQ(zero_width.error().code, ErrorCode::LimitExceeded);
    auto unsupported = texture::TextureDecoder::level_size(texture::TextureFormat::Unknown, 2, 2);
    ASSERT_FALSE(unsupported);
    EXPECT_EQ(unsupported.error().code, ErrorCode::NotSupported);

    Bytes truncated(pixels.begin(), pixels.end() - 1);
    auto result = texture::TextureDecoder::decode(texture::TextureFormat::RGBA32, 2, 2,
                                                  byte_view(truncated), false);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::BoundsError);

    // The Texture2D overload decodes inline image data.
    unity::Texture2D t;
    t.width = 2;
    t.height = 2;
    t.format = static_cast<int32_t>(texture::TextureFormat::RGBA32);
    t.mip_count = 1;
    t.image_data = byte_view(pixels);
    unity::AssetDatabase db;
    auto from_texture = texture::TextureDecoder::decode(t, db, 1, false);
    ASSERT_TRUE(from_texture) << from_texture.error().message;
    EXPECT_EQ(from_texture->rgba, pixels);
}

// ===========================================================================
// SimdTextureOps
// ===========================================================================

TEST(SimdTextureOpsTest, SwizzleMatchesScalarAcrossOrdersAndOddWidths) {
    using texture::PixelOrder;
    const std::array<PixelOrder, 3> orders{PixelOrder::RGBA, PixelOrder::BGRA, PixelOrder::ARGB};
    const std::array<std::pair<uint32_t, uint32_t>, 5> sizes{{{1, 1}, {3, 5}, {7, 3}, {17, 9}, {33, 4}}};
    for (auto [w, h] : sizes) {
        Bytes original(static_cast<size_t>(w) * h * 4);
        for (size_t i = 0; i < original.size(); ++i)
            original[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
        for (PixelOrder from : orders) {
            for (PixelOrder to : orders) {
                Bytes expected = original;
                auto scalar = texture::swizzle_scalar(
                    texture::Pixels(expected), from, to);
                ASSERT_TRUE(scalar) << scalar.error().message;
                const std::array<texture::Swizzle*, 3> backends{
                    &texture::swizzle_sse42, &texture::swizzle_avx2, &texture::swizzle};
                for (auto* fn : backends) {
                    Bytes actual = original;
                    auto status = fn(texture::Pixels(actual), from, to);
                    ASSERT_TRUE(status) << status.error().message;
                    EXPECT_EQ(actual, expected)
                        << "size " << w << "x" << h << " orders " << int(from) << "->" << int(to);
                }
            }
        }
    }

    Bytes explicit_check{0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    auto status = texture::swizzle(texture::Pixels(explicit_check), PixelOrder::ARGB, PixelOrder::RGBA);
    ASSERT_TRUE(status);
    EXPECT_EQ(explicit_check, (Bytes{0x20, 0x30, 0x40, 0x10, 0x60, 0x70, 0x80, 0x50}));

    Bytes bad(7, 0);
    auto invalid = texture::swizzle_scalar(texture::Pixels(bad), PixelOrder::RGBA, PixelOrder::BGRA);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, ErrorCode::InvalidArgument);
}

TEST(SimdTextureOpsTest, FlipVerticalMatchesScalarAcrossOddDimensions) {
    const std::array<std::pair<uint32_t, uint32_t>, 6> sizes{
        {{1, 1}, {3, 4}, {5, 3}, {7, 5}, {16, 4}, {33, 2}}};
    for (auto [w, h] : sizes) {
        Bytes original(static_cast<size_t>(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                original[i] = static_cast<uint8_t>(y * 13 + x);
                original[i + 1] = static_cast<uint8_t>(x * 7 + 3);
                original[i + 2] = static_cast<uint8_t>(y * 5 + 9);
                original[i + 3] = 255;
            }
        Bytes expected = original;
        ASSERT_TRUE(texture::flip_vertical_scalar(texture::Pixels(expected), w, h));
        const std::array<texture::Flip*, 3> backends{
            &texture::flip_vertical_sse42, &texture::flip_vertical_avx2, &texture::flip_vertical};
        for (auto* fn : backends) {
            Bytes actual = original;
            auto status = fn(texture::Pixels(actual), w, h);
            ASSERT_TRUE(status) << status.error().message;
            EXPECT_EQ(actual, expected) << "size " << w << "x" << h;
        }
        // Explicitly verify row reversal for odd widths.
        for (uint32_t y = 0; y < h; ++y) {
            const size_t dst = static_cast<size_t>(y) * w * 4;
            const size_t src = static_cast<size_t>(h - 1 - y) * w * 4;
            EXPECT_EQ(Bytes(expected.begin() + static_cast<std::ptrdiff_t>(dst),
                            expected.begin() + static_cast<std::ptrdiff_t>(dst + w * 4)),
                      Bytes(original.begin() + static_cast<std::ptrdiff_t>(src),
                            original.begin() + static_cast<std::ptrdiff_t>(src + w * 4)));
        }
    }

    Bytes bad(12, 0);
    auto invalid = texture::flip_vertical_scalar(texture::Pixels(bad), 4, 1);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code, ErrorCode::BoundsError);
    auto zero = texture::flip_vertical_scalar(texture::Pixels(bad), 0, 3);
    ASSERT_FALSE(zero);
    EXPECT_EQ(zero.error().code, ErrorCode::BoundsError);
}

// ===========================================================================
// SpriteExtractor
// ===========================================================================

namespace {
texture::DecodedImage make_grid_image(uint32_t width, uint32_t height) {
    texture::DecodedImage d{width, height, Bytes(static_cast<size_t>(width) * height * 4)};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            d.rgba[i] = static_cast<uint8_t>(x * 16 + 1);
            d.rgba[i + 1] = static_cast<uint8_t>(y * 16 + 2);
            d.rgba[i + 2] = static_cast<uint8_t>((x + y) * 8 + 3);
            d.rgba[i + 3] = 255;
        }
    return d;
}
} // namespace

TEST(SpriteExtractorTest, CropsFromDecodedTextureWithBottomLeftCoordinates) {
    auto image = make_grid_image(4, 4);
    auto cropped = texture::SpriteExtractor::crop(image, {1.0f, 1.0f, 2.0f, 2.0f});
    ASSERT_TRUE(cropped) << cropped.error().message;
    EXPECT_EQ(cropped->width, 2u);
    EXPECT_EQ(cropped->height, 2u);
    // Unity rect y=1..2 from the bottom maps to top-down rows 1 and 2.
    for (uint32_t y = 0; y < 2; ++y)
        for (uint32_t x = 0; x < 2; ++x)
            EXPECT_EQ(pixel_at(*cropped, x, y), pixel_at(image, x + 1, y + 1));

    // Fractional width/height are rounded; x/y are truncated.
    auto fractional = texture::SpriteExtractor::crop(image, {0.9f, 0.2f, 1.6f, 2.4f});
    ASSERT_TRUE(fractional);
    EXPECT_EQ(fractional->width, 2u);
    EXPECT_EQ(fractional->height, 2u);
    EXPECT_EQ(pixel_at(*fractional, 0, 0), pixel_at(image, 0, 2));
}

TEST(SpriteExtractorTest, RejectsOutOfBoundsAndInvalidRects) {
    auto image = make_grid_image(4, 4);
    auto too_wide = texture::SpriteExtractor::crop(image, {3.0f, 0.0f, 2.0f, 1.0f});
    ASSERT_FALSE(too_wide);
    EXPECT_EQ(too_wide.error().code, ErrorCode::BoundsError);
    auto too_tall = texture::SpriteExtractor::crop(image, {0.0f, 3.0f, 1.0f, 2.0f});
    ASSERT_FALSE(too_tall);
    EXPECT_EQ(too_tall.error().code, ErrorCode::BoundsError);
    auto negative = texture::SpriteExtractor::crop(image, {-1.0f, 0.0f, 1.0f, 1.0f});
    ASSERT_FALSE(negative);
    EXPECT_EQ(negative.error().code, ErrorCode::CorruptData);
    auto empty = texture::SpriteExtractor::crop(image, {0.0f, 0.0f, 0.0f, 1.0f});
    ASSERT_FALSE(empty);
    EXPECT_EQ(empty.error().code, ErrorCode::CorruptData);
    texture::DecodedImage broken{4, 4, Bytes(10, 0)};
    auto bad_image = texture::SpriteExtractor::crop(broken, {0.0f, 0.0f, 1.0f, 1.0f});
    ASSERT_FALSE(bad_image);
    EXPECT_EQ(bad_image.error().code, ErrorCode::CorruptData);
}

TEST(SpriteExtractorTest, ExtractsSpriteThroughResolverAndAtlas) {
    auto image = make_grid_image(4, 4);
    unity::Sprite sprite;
    sprite.name = "icon";
    sprite.rect = {0.0f, 0.0f, 2.0f, 2.0f};
    sprite.texture.path_id = 42;
    int64_t requested = 0;
    auto resolver = [&](int64_t id) -> core::Result<texture::DecodedImage> {
        requested = id;
        if (id == 42 || id == 99) return image;
        return std::unexpected(core::Error{ErrorCode::NotFound, "missing texture"});
    };
    auto extracted = texture::SpriteExtractor::extract(sprite, 7, resolver);
    ASSERT_TRUE(extracted) << extracted.error().message;
    EXPECT_EQ(requested, 42);
    EXPECT_EQ(extracted->width, 2u);
    EXPECT_EQ(pixel_at(*extracted, 0, 0), pixel_at(image, 0, 2));

    texture::SpriteAtlas atlas;
    atlas.emplace(7, texture::AtlasEntry{99, {2.0f, 2.0f, 1.0f, 1.0f}});
    auto from_atlas = texture::SpriteExtractor::extract(sprite, 7, resolver, atlas);
    ASSERT_TRUE(from_atlas);
    EXPECT_EQ(requested, 99);
    EXPECT_EQ(from_atlas->width, 1u);
    EXPECT_EQ(from_atlas->height, 1u);
    EXPECT_EQ(pixel_at(*from_atlas, 0, 0), pixel_at(image, 2, 1));

    auto missing = texture::SpriteExtractor::extract(sprite, 8, [](int64_t) -> core::Result<texture::DecodedImage> {
        return std::unexpected(core::Error{ErrorCode::NotFound, "missing"});
    });
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::NotFound);
}

// ===========================================================================
// ImageEncoder
// ===========================================================================

namespace {
texture::DecodedImage make_pattern_image(uint32_t width, uint32_t height) {
    texture::DecodedImage d{width, height, Bytes(static_cast<size_t>(width) * height * 4)};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            d.rgba[i] = static_cast<uint8_t>((x * 17 + y * 3) & 0xFF);
            d.rgba[i + 1] = static_cast<uint8_t>((x * 5 + y * 29) & 0xFF);
            d.rgba[i + 2] = static_cast<uint8_t>((x ^ (y * 7)) & 0xFF);
            d.rgba[i + 3] = static_cast<uint8_t>(128 + ((x + y) & 127));
        }
    return d;
}

Bytes swizzle_rgba_to_bgra(const texture::DecodedImage& d) {
    Bytes out = d.rgba;
    for (size_t i = 0; i + 3 < out.size(); i += 4) std::swap(out[i], out[i + 2]);
    return out;
}
} // namespace

TEST(ImageEncoderTest, PngPresetsProduceValidChunksAndPixels) {
    const auto image = make_pattern_image(9, 7);
    const std::array<texture::ExportPreset, 3> presets{texture::ExportPreset::Fast,
                                                       texture::ExportPreset::Balanced,
                                                       texture::ExportPreset::Small};
    for (auto preset : presets) {
        auto encoded = texture::ImageEncoder::png(image, preset);
        ASSERT_TRUE(encoded) << encoded.error().message;
        EXPECT_GT(encoded->size(), 57u);
        validate_png(image, preset, *encoded);
    }
}

TEST(ImageEncoderTest, BmpAndTgaHeadersAndPixelData) {
    const auto image = make_pattern_image(5, 3);
    const Bytes bgra = swizzle_rgba_to_bgra(image);

    auto bmp = texture::ImageEncoder::bmp(image);
    ASSERT_TRUE(bmp) << bmp.error().message;
    ASSERT_EQ(bmp->size(), 122u + image.rgba.size());
    const auto* p = bmp->data();
    EXPECT_EQ(p[0], 'B');
    EXPECT_EQ(p[1], 'M');
    EXPECT_EQ(io::read_le<uint32_t>(p + 2), static_cast<uint32_t>(bmp->size()));
    EXPECT_EQ(io::read_le<uint32_t>(p + 10), 122u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 14), 108u);
    EXPECT_EQ(io::read_le<int32_t>(p + 18), 5);
    EXPECT_EQ(io::read_le<int32_t>(p + 22), -3);
    EXPECT_EQ(io::read_le<uint16_t>(p + 26), 1u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 28), 32u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 30), 3u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 34), static_cast<uint32_t>(image.rgba.size()));
    EXPECT_EQ(Bytes(p + 122, p + 122 + bgra.size()), bgra);

    auto tga = texture::ImageEncoder::tga(image);
    ASSERT_TRUE(tga) << tga.error().message;
    ASSERT_EQ(tga->size(), 18u + image.rgba.size());
    const auto* t = tga->data();
    EXPECT_EQ(t[2], 2);
    EXPECT_EQ(io::read_le<uint16_t>(t + 12), 5u);
    EXPECT_EQ(io::read_le<uint16_t>(t + 14), 3u);
    EXPECT_EQ(t[16], 32);
    EXPECT_EQ(t[17], 40);
    EXPECT_EQ(Bytes(t + 18, t + 18 + bgra.size()), bgra);

    texture::DecodedImage broken{2, 2, Bytes(3, 0)};
    EXPECT_FALSE(texture::ImageEncoder::png(broken));
    EXPECT_FALSE(texture::ImageEncoder::bmp(broken));
    EXPECT_FALSE(texture::ImageEncoder::tga(broken));
}

TEST(ImageEncoderTest, DdsHeadersMipChainsAndValidation) {
    auto rgba = texture::ImageEncoder::dds_header(texture::TextureFormat::RGBA32, 4, 4, 1);
    ASSERT_TRUE(rgba) << rgba.error().message;
    ASSERT_EQ(rgba->size(), 128u);
    const auto* p = rgba->data();
    EXPECT_EQ(std::memcmp(p, "DDS ", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(p + 4), 124u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 8), 0x1007u | 8u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 12), 4u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 16), 4u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 20), 16u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 28), 1u);
    EXPECT_EQ(p[76], 32);
    EXPECT_EQ(io::read_le<uint32_t>(p + 80), 65u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 88), 32u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 92), 0x000000FFu);
    EXPECT_EQ(io::read_le<uint32_t>(p + 96), 0x0000FF00u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 100), 0x00FF0000u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 104), 0xFF000000u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 108), 0x1000u);

    auto bgra = texture::ImageEncoder::dds_header(texture::TextureFormat::BGRA32, 8, 2, 1);
    ASSERT_TRUE(bgra);
    EXPECT_EQ(io::read_le<uint32_t>(bgra->data() + 92), 0x00FF0000u);
    EXPECT_EQ(io::read_le<uint32_t>(bgra->data() + 96), 0x0000FF00u);
    EXPECT_EQ(io::read_le<uint32_t>(bgra->data() + 100), 0x000000FFu);
    EXPECT_EQ(io::read_le<uint32_t>(bgra->data() + 104), 0xFF000000u);

    struct FourCCCase {
        texture::TextureFormat format;
        const char* tag;
        size_t header;
        uint32_t linear_size;
    };
    for (const auto& c : std::array<FourCCCase, 4>{{
             {texture::TextureFormat::DXT1, "DXT1", 128, 32},
             {texture::TextureFormat::DXT5, "DXT5", 128, 64},
             {texture::TextureFormat::BC4, "ATI1", 128, 32},
             {texture::TextureFormat::BC5, "ATI2", 128, 64},
         }}) {
        auto header = texture::ImageEncoder::dds_header(c.format, 8, 8, 3);
        ASSERT_TRUE(header);
        EXPECT_EQ(header->size(), c.header);
        EXPECT_EQ(std::memcmp(header->data() + 84, c.tag, 4), 0);
        EXPECT_EQ(io::read_le<uint32_t>(header->data() + 8), 0x1007u | 0x80000u | 0x20000u);
        EXPECT_EQ(io::read_le<uint32_t>(header->data() + 20), c.linear_size);
        EXPECT_EQ(io::read_le<uint32_t>(header->data() + 28), 3u);
        EXPECT_EQ(io::read_le<uint32_t>(header->data() + 108), 0x401008u);
    }

    auto bc7 = texture::ImageEncoder::dds_header(texture::TextureFormat::BC7, 4, 4, 1);
    ASSERT_TRUE(bc7);
    ASSERT_EQ(bc7->size(), 148u);
    EXPECT_EQ(std::memcmp(bc7->data() + 84, "DX10", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(bc7->data() + 128), 98u);
    EXPECT_EQ(io::read_le<uint32_t>(bc7->data() + 132), 3u);
    EXPECT_EQ(io::read_le<uint32_t>(bc7->data() + 140), 1u);

    EXPECT_FALSE(texture::ImageEncoder::dds_header(texture::TextureFormat::RGBA32, 0, 4, 1));
    EXPECT_FALSE(texture::ImageEncoder::dds_header(texture::TextureFormat::RGBA32, 4, 0, 1));
    EXPECT_FALSE(texture::ImageEncoder::dds_header(texture::TextureFormat::RGBA32, 4, 4, 0));
    EXPECT_FALSE(texture::ImageEncoder::dds_header(texture::TextureFormat::RGBA32, 4, 4, 4));
    auto unsupported = texture::ImageEncoder::dds_header(texture::TextureFormat::RGB24, 4, 4, 1);
    ASSERT_FALSE(unsupported);
    EXPECT_EQ(unsupported.error().code, ErrorCode::NotSupported);

    // Two mip levels of RGBA32 4x4: 64 + 16 = 80 bytes.
    Bytes payload(80);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(i);
    auto dds = texture::ImageEncoder::dds(texture::TextureFormat::RGBA32, 4, 4, byte_view(payload), 2);
    ASSERT_TRUE(dds) << dds.error().message;
    ASSERT_EQ(dds->size(), 128u + 80u);
    EXPECT_EQ(Bytes(dds->begin() + 128, dds->end()), payload);
    Bytes short_payload(payload.begin(), payload.end() - 1);
    auto truncated = texture::ImageEncoder::dds(texture::TextureFormat::RGBA32, 4, 4,
                                                byte_view(short_payload), 2);
    ASSERT_FALSE(truncated);
    EXPECT_EQ(truncated.error().code, ErrorCode::BoundsError);
}

// ===========================================================================
// MeshDecoder & MeshExporter
// ===========================================================================

namespace {
constexpr uint32_t kTriangleChannels = 5;

struct MeshFixture {
    Bytes vertex_bytes;
    Bytes index_bytes;
    std::array<mesh::Channel, kTriangleChannels> channels{};
    mesh::VertexData data;
};

MeshFixture make_triangle_mesh() {
    MeshFixture f;
    const std::array<std::array<float, 3>, 3> positions{{{1, 2, 3}, {4, 5, 6}, {7, 8, 9}}};
    const std::array<std::array<float, 3>, 3> normals{{{0.5f, 1, 0}, {1, 0, 0.25f}, {0.25f, 0, 1}}};
    const std::array<std::array<float, 4>, 3> tangents{{{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}}};
    const std::array<std::array<float, 2>, 3> uvs{{{0.25f, 0.75f}, {0.5f, 0.25f}, {0.75f, 0.5f}}};
    for (size_t i = 0; i < 3; ++i) {
        for (float x : positions[i]) put_le<float>(f.vertex_bytes, x);
        for (float x : normals[i]) put_le<float>(f.vertex_bytes, x);
        for (float x : tangents[i]) put_le<float>(f.vertex_bytes, x);
        for (float x : uvs[i]) put_le<float>(f.vertex_bytes, x);
    }
    for (uint16_t idx : {uint16_t{0}, uint16_t{1}, uint16_t{2}}) put_le<uint16_t>(f.index_bytes, idx);
    f.channels = {{
        {0, 0, mesh::VertexFormat::Float32, 3},
        {0, 12, mesh::VertexFormat::Float32, 3},
        {0, 24, mesh::VertexFormat::Float32, 4},
        {0, 0, mesh::VertexFormat::Float32, 0},
        {0, 40, mesh::VertexFormat::Float32, 2},
    }};
    f.data.count = 3;
    f.data.channels = f.channels;
    f.data.bytes = byte_view(f.vertex_bytes);
    f.data.indices = byte_view(f.index_bytes);
    f.data.indices32 = false;
    return f;
}

mesh::DecodedMesh make_export_mesh() {
    auto fixture = make_triangle_mesh();
    auto decoded = mesh::MeshDecoder::decode(fixture.data, true);
    EXPECT_TRUE(decoded);
    mesh::DecodedMesh m = std::move(*decoded);
    m.name = "TestMesh";
    m.primitives[0].material = "Skin";
    m.primitives[0].texture_uri = "skin.png";
    mesh::MorphTarget smile;
    smile.name = "Smile";
    smile.full_weight = 100.0f;
    smile.positions = {{{0, 0, 0.5f}, {0.1f, 0.2f, 0.3f}, {-0.1f, -0.2f, -0.3f}}};
    mesh::MorphTarget blink;
    blink.name = "Blink";
    blink.full_weight = 50.0f;
    blink.positions = {{{0, 1, 0}, {0, 2, 0}, {0, 3, 0}}};
    blink.normals = {{{0, 0, 1}, {0, 1, 0}, {1, 0, 0}}};
    m.morph_targets = {smile, blink};
    return m;
}

std::vector<uint32_t> accessor_u32(const Json& root, size_t accessor, const Bytes& bin) {
    const auto& acc = root.at("accessors").at(accessor);
    const auto& view = root.at("bufferViews").at(acc.at("bufferView").get<size_t>());
    const size_t offset = view.value("byteOffset", size_t{0}) + acc.value("byteOffset", size_t{0});
    const size_t count = acc.at("count").get<size_t>();
    const size_t components = acc.at("type") == "VEC4" ? 4u
                              : acc.at("type") == "VEC3" ? 3u
                              : acc.at("type") == "VEC2" ? 2u
                                                         : 1u;
    std::vector<uint32_t> out;
    out.reserve(count * components);
    const uint32_t component_type = acc.at("componentType").get<uint32_t>();
    for (size_t i = 0; i < count * components; ++i) {
        const size_t at = offset + (component_type == 5123 ? i * 2 : i * 4);
        out.push_back(component_type == 5123 ? io::read_le<uint16_t>(bin.data() + at)
                                             : io::read_le<uint32_t>(bin.data() + at));
    }
    return out;
}

std::vector<float> accessor_f32_raw(const Json& root, size_t accessor, const Bytes& bin,
                                    size_t components) {
    const auto& acc = root.at("accessors").at(accessor);
    const auto& view = root.at("bufferViews").at(acc.at("bufferView").get<size_t>());
    const size_t offset = view.value("byteOffset", size_t{0}) + acc.value("byteOffset", size_t{0});
    const size_t count = acc.at("count").get<size_t>();
    std::vector<float> out;
    out.reserve(count * components);
    for (size_t i = 0; i < count * components; ++i)
        out.push_back(io::read_le<float>(bin.data() + offset + i * 4));
    return out;
}

Bytes encode_base64_decode(std::string_view text) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    Bytes out;
    unsigned accumulator = 0;
    unsigned bits = 0;
    for (char c : text) {
        if (c == '=') break;
        const int v = value(c);
        if (v < 0) continue;
        accumulator = (accumulator << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((accumulator >> bits) & 0xFF));
        }
    }
    return out;
}
} // namespace

TEST(MeshDecoderTest, DecodesSyntheticTriangleWithRightHandedConversion) {
    auto fixture = make_triangle_mesh();
    auto decoded = mesh::MeshDecoder::decode(fixture.data, true);
    ASSERT_TRUE(decoded) << decoded.error().message;
    const mesh::DecodedMesh& m = *decoded;
    ASSERT_EQ(m.positions.size(), 3u);
    EXPECT_EQ(m.positions[0], (mesh::Vec3{-1, 2, 3}));
    EXPECT_EQ(m.positions[1], (mesh::Vec3{-4, 5, 6}));
    EXPECT_EQ(m.positions[2], (mesh::Vec3{-7, 8, 9}));
    ASSERT_EQ(m.normals.size(), 3u);
    EXPECT_EQ(m.normals[1], (mesh::Vec3{-1, 0, 0.25f}));
    ASSERT_EQ(m.tangents.size(), 3u);
    EXPECT_EQ(m.tangents[0], (mesh::Vec4{-1, 0, 0, -1}));
    ASSERT_EQ(m.uv[0].size(), 3u);
    EXPECT_FLOAT_EQ(m.uv[0][0][0], 0.25f);
    EXPECT_FLOAT_EQ(m.uv[0][0][1], 0.25f);
    EXPECT_FLOAT_EQ(m.uv[0][1][1], 0.75f);
    ASSERT_EQ(m.primitives.size(), 1u);
    EXPECT_EQ(m.primitives[0].mode, 4u);
    EXPECT_EQ(m.primitives[0].indices, (std::vector<uint32_t>{0, 2, 1}));

    auto left = mesh::MeshDecoder::decode(fixture.data, false);
    ASSERT_TRUE(left);
    EXPECT_EQ(left->positions[0], (mesh::Vec3{1, 2, 3}));
    EXPECT_EQ(left->normals[1], (mesh::Vec3{1, 0, 0.25f}));
    EXPECT_EQ(left->tangents[0], (mesh::Vec4{1, 0, 0, 1}));
    EXPECT_FLOAT_EQ(left->uv[0][0][1], 0.75f);
    EXPECT_EQ(left->primitives[0].indices, (std::vector<uint32_t>{0, 1, 2}));
}

TEST(MeshDecoderTest, RejectsMalformedVertexAndIndexData) {
    auto fixture = make_triangle_mesh();
    auto bad_index_fixture = make_triangle_mesh();
    bad_index_fixture.index_bytes = Bytes{0xFF, 0xFF, 1, 0, 2, 0};
    bad_index_fixture.data.indices = byte_view(bad_index_fixture.index_bytes);
    auto bad_index = mesh::MeshDecoder::decode(bad_index_fixture.data, true);
    ASSERT_FALSE(bad_index);
    EXPECT_EQ(bad_index.error().code, ErrorCode::CorruptData);

    auto truncated = make_triangle_mesh();
    truncated.vertex_bytes.resize(truncated.vertex_bytes.size() - 1);
    truncated.data.bytes = byte_view(truncated.vertex_bytes);
    auto short_stream = mesh::MeshDecoder::decode(truncated.data, true);
    ASSERT_FALSE(short_stream);
    EXPECT_EQ(short_stream.error().code, ErrorCode::BoundsError);

    mesh::VertexData empty{};
    auto result = mesh::MeshDecoder::decode(empty, true);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, ErrorCode::CorruptData);
}

TEST(MeshExporterTest, ExportsObjText) {
    const auto m = make_export_mesh();
    auto obj = mesh::MeshExporter::obj(m);
    ASSERT_TRUE(obj) << obj.error().message;
    const std::string expected =
        "v -1 2 3\n"
        "v -4 5 6\n"
        "v -7 8 9\n"
        "vt 0.25 0.75\n"
        "vt 0.5 0.25\n"
        "vt 0.75 0.5\n"
        "vn -0.5 1 0\n"
        "vn -1 0 0.25\n"
        "vn -0.25 0 1\n"
        "g submesh_0\n"
        "f 1/1/1 3/3/3 2/2/2\n";
    EXPECT_EQ(*obj, expected);
}

TEST(MeshExporterTest, ExportsGltfJsonWithMorphTargetsAndBase64Buffer) {
    const auto m = make_export_mesh();
    auto text = mesh::MeshExporter::gltf(m);
    ASSERT_TRUE(text) << text.error().message;
    Json root;
    ASSERT_NO_THROW(root = Json::parse(*text));
    EXPECT_EQ(root.at("asset").at("version"), "2.0");
    EXPECT_EQ(root.at("meshes").at(0).at("name"), "TestMesh");
    EXPECT_EQ(root.at("nodes").at(0).at("name"), "TestMesh");
    const auto& prim = root.at("meshes").at(0).at("primitives").at(0);
    EXPECT_EQ(prim.at("mode"), 4);
    EXPECT_TRUE(prim.at("attributes").contains("POSITION"));
    EXPECT_TRUE(prim.at("attributes").contains("NORMAL"));
    EXPECT_TRUE(prim.at("attributes").contains("TANGENT"));
    EXPECT_TRUE(prim.at("attributes").contains("TEXCOORD_0"));
    EXPECT_FALSE(prim.at("attributes").contains("COLOR_0"));
    const size_t pos_accessor = prim.at("attributes").at("POSITION").get<size_t>();
    EXPECT_EQ(root.at("accessors").at(pos_accessor).at("count"), 3);
    EXPECT_EQ(root.at("accessors").at(pos_accessor).at("type"), "VEC3");
    const auto& pos_acc = root.at("accessors").at(pos_accessor);
    EXPECT_FLOAT_EQ(pos_acc.at("min").at(0).get<float>(), -7.0f);
    EXPECT_FLOAT_EQ(pos_acc.at("max").at(0).get<float>(), -1.0f);
    EXPECT_FLOAT_EQ(pos_acc.at("min").at(1).get<float>(), 2.0f);
    EXPECT_FLOAT_EQ(pos_acc.at("max").at(1).get<float>(), 8.0f);
    const size_t idx_accessor = prim.at("indices").get<size_t>();
    EXPECT_EQ(root.at("accessors").at(idx_accessor).at("count"), 3);
    EXPECT_EQ(root.at("accessors").at(idx_accessor).at("type"), "SCALAR");

    const auto& mesh_json = root.at("meshes").at(0);
    ASSERT_EQ(mesh_json.at("extras").at("targetNames").size(), 2u);
    EXPECT_EQ(mesh_json.at("extras").at("targetNames").at(0), "Smile");
    EXPECT_EQ(mesh_json.at("extras").at("targetNames").at(1), "Blink");
    EXPECT_EQ(mesh_json.at("weights").size(), 2u);
    ASSERT_EQ(prim.at("targets").size(), 2u);
    EXPECT_TRUE(prim.at("targets").at(0).contains("POSITION"));
    EXPECT_FALSE(prim.at("targets").at(0).contains("NORMAL"));
    EXPECT_TRUE(prim.at("targets").at(1).contains("NORMAL"));

    ASSERT_EQ(root.at("materials").size(), 1u);
    EXPECT_EQ(root.at("materials").at(0).at("name"), "Skin");
    EXPECT_EQ(root.at("images").at(0).at("uri"), "skin.png");
    EXPECT_EQ(root.at("textures").at(0).at("source"), 0);
    const std::string uri = root.at("buffers").at(0).at("uri").get<std::string>();
    const std::string prefix = "data:application/octet-stream;base64,";
    ASSERT_GE(uri.size(), prefix.size());
    EXPECT_EQ(uri.substr(0, prefix.size()), prefix);
    const Bytes bin = encode_base64_decode(std::string_view(uri).substr(prefix.size()));
    EXPECT_EQ(bin.size(), root.at("buffers").at(0).at("byteLength").get<size_t>());
    const auto indices = accessor_u32(root, idx_accessor, bin);
    EXPECT_EQ(indices, (std::vector<uint32_t>{0, 2, 1}));
    const auto positions = accessor_f32_raw(root, pos_accessor, bin, 3);
    ASSERT_EQ(positions.size(), 9u);
    EXPECT_FLOAT_EQ(positions[0], -1.0f);
    EXPECT_FLOAT_EQ(positions[1], 2.0f);
    EXPECT_FLOAT_EQ(positions[6], -7.0f);
    EXPECT_FLOAT_EQ(positions[7], 8.0f);
    EXPECT_FLOAT_EQ(positions[8], 9.0f);
}

TEST(MeshExporterTest, ExportsGlbWithJsonAndBinChunks) {
    const auto m = make_export_mesh();
    auto glb = mesh::MeshExporter::glb(m);
    ASSERT_TRUE(glb) << glb.error().message;
    ASSERT_GE(glb->size(), 28u);
    const auto* p = glb->data();
    EXPECT_EQ(std::memcmp(p, "glTF", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(p + 4), 2u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 8), static_cast<uint32_t>(glb->size()));
    const uint32_t json_len = io::read_le<uint32_t>(p + 12);
    EXPECT_EQ(json_len % 4, 0u);
    EXPECT_EQ(std::memcmp(p + 16, "JSON", 4), 0);
    const std::string json_text(reinterpret_cast<const char*>(p + 20), json_len);
    Json root;
    ASSERT_NO_THROW(root = Json::parse(json_text));
    const size_t bin_header = 20u + json_len;
    ASSERT_LE(bin_header + 8u, glb->size());
    const uint32_t bin_len = io::read_le<uint32_t>(p + bin_header);
    EXPECT_EQ(bin_len % 4, 0u);
    EXPECT_EQ(std::memcmp(p + bin_header + 4, "BIN\0", 4), 0);
    ASSERT_EQ(static_cast<size_t>(bin_header) + 8u + bin_len, glb->size());
    const Bytes bin(p + bin_header + 8, p + bin_header + 8 + bin_len);
    ASSERT_GE(bin.size(), root.at("buffers").at(0).at("byteLength").get<size_t>());

    const auto& prim = root.at("meshes").at(0).at("primitives").at(0);
    const size_t pos_accessor = prim.at("attributes").at("POSITION").get<size_t>();
    const size_t idx_accessor = prim.at("indices").get<size_t>();
    EXPECT_EQ(accessor_u32(root, idx_accessor, bin), (std::vector<uint32_t>{0, 2, 1}));
    const auto positions = accessor_f32_raw(root, pos_accessor, bin, 3);
    ASSERT_EQ(positions.size(), 9u);
    EXPECT_FLOAT_EQ(positions[0], -1.0f);
    EXPECT_FLOAT_EQ(positions[3], -4.0f);
    EXPECT_FLOAT_EQ(positions[6], -7.0f);
    EXPECT_FLOAT_EQ(positions[8], 9.0f);

    ASSERT_EQ(prim.at("targets").size(), 2u);
    const size_t morph_pos = prim.at("targets").at(0).at("POSITION").get<size_t>();
    EXPECT_EQ(root.at("accessors").at(morph_pos).at("count"), 3);
    const auto morph_data = accessor_f32_raw(root, morph_pos, bin, 3);
    ASSERT_EQ(morph_data.size(), 9u);
    EXPECT_FLOAT_EQ(morph_data[2], 0.5f);
    EXPECT_FLOAT_EQ(morph_data[3], 0.1f);
    EXPECT_FLOAT_EQ(morph_data[8], -0.3f);
    EXPECT_EQ(root.at("meshes").at(0).at("extras").at("targetNames").at(0), "Smile");

    mesh::DecodedMesh invalid;
    auto error = mesh::MeshExporter::obj(invalid);
    ASSERT_FALSE(error);
    EXPECT_EQ(error.error().code, ErrorCode::CorruptData);
}

TEST(FbxExporterTest, QuatToEulerMatchesRotationMatrix) {
    auto mat_from_quat = [](std::array<double, 4> q) {
        double x = q[0], y = q[1], z = q[2], w = q[3];
        double n = std::sqrt(x * x + y * y + z * z + w * w);
        x /= n; y /= n; z /= n; w /= n;
        return std::array<double, 16>{
            1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),     0,
            2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),     0,
            2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y), 0,
            0,                       0,                       0,                       1};
    };
    const std::vector<std::array<double, 4>> quats{
        {0.0, 0.0, 0.0, 1.0},
        {0.3, -0.4, 0.5, 0.7071},
        {0.0, std::sqrt(0.5), 0.0, std::sqrt(0.5)},   // +90 deg Y gimbal lock
        {0.0, -std::sqrt(0.5), 0.0, std::sqrt(0.5)},  // -90 deg Y gimbal lock
        {-0.25, 0.6, -0.1, 0.75},
    };
    for (const auto& q : quats) {
        const auto euler = mesh::FbxExporter::quat_to_euler_xyz_deg(q);
        const auto m_e = mesh::FbxExporter::trs_to_matrix({0, 0, 0}, euler, {1, 1, 1});
        const auto m_q = mat_from_quat(q);
        for (size_t i = 0; i < 16; ++i)
            EXPECT_NEAR(m_e[i], m_q[i], 1e-5) << "index " << i;
    }
}

TEST(FbxExporterTest, ExportsValidBinaryFbxWithSkeletonSkinAndMorphs) {
    mesh::FbxScene scene;
    scene.name = "RiggedTest";

    mesh::FbxNode root;
    root.name = "Root";
    root.parent = -1;
    scene.nodes.push_back(root);

    mesh::FbxNode pelvis;
    pelvis.name = "Bip001 Pelvis";
    pelvis.parent = 0;
    pelvis.is_bone = true;
    pelvis.translation = {0.0, 1.0, 0.0};
    scene.nodes.push_back(pelvis);

    mesh::FbxNode spine;
    spine.name = "Bip001 Spine";
    spine.parent = 1;
    spine.is_bone = true;
    spine.translation = {0.0, 0.5, 0.0};
    scene.nodes.push_back(spine);

    mesh::FbxNode mesh_node;
    mesh_node.name = "BodyMesh";
    mesh_node.parent = 0;
    scene.nodes.push_back(mesh_node);

    mesh::FbxMeshBinding binding;
    binding.node_index = 3;
    binding.bone_nodes = {1, 2};
    binding.materials = {"BodyMat", "TrimMat"};
    binding.mesh = make_export_mesh();
    // Ensure 2 bones match make_export_mesh bind_poses count
    binding.mesh.bind_poses = {
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1.0f, 0, 1},
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1.5f, 0, 1},
    };
    binding.mesh.joints = {{0, 0, 0, 0}, {0, 1, 0, 0}, {1, 0, 0, 0}};
    binding.mesh.weights = {{1, 0, 0, 0}, {0.5f, 0.5f, 0, 0}, {1, 0, 0, 0}};
    binding.mesh.primitives.push_back(mesh::Primitive{{0, 1, 2}, 4, "TrimMat", ""});
    scene.meshes.push_back(std::move(binding));

    auto fbx = mesh::FbxExporter::export_scene(scene);
    ASSERT_TRUE(fbx) << fbx.error().message;
    ASSERT_GT(fbx->size(), 200u);

    constexpr char kMagic[23] = {'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ',
                                 'B', 'i', 'n', 'a', 'r', 'y', ' ', ' ', 0x00, 0x1a, 0x00};
    ASSERT_EQ(std::memcmp(fbx->data(), kMagic, 23), 0);
    ASSERT_EQ(io::read_le<uint32_t>(fbx->data() + 23), 7400u);

    // Parse binary FBX node tree strictly to EOF null record.
    bool saw_global = false, saw_defs = false, saw_objs = false, saw_conns = false;
    int models = 0, limb_attrs = 0, deformers = 0, poses = 0, geoms = 0, mats = 0;
    auto parse_nodes = [&](auto&& self, size_t offset, size_t limit, int depth) -> size_t {
        while (offset + 13 <= limit) {
            const uint32_t end_off = io::read_le<uint32_t>(fbx->data() + offset);
            const uint32_t num_props = io::read_le<uint32_t>(fbx->data() + offset + 4);
            const uint32_t prop_len = io::read_le<uint32_t>(fbx->data() + offset + 8);
            const uint8_t name_len = (*fbx)[offset + 12];
            if (end_off == 0 && num_props == 0 && prop_len == 0 && name_len == 0)
                return offset + 13;
            const size_t header_end = offset + 13 + name_len;
            if (header_end + prop_len > end_off || end_off > limit) {
                ADD_FAILURE() << "Invalid FBX node bounds";
                return limit;
            }
            const std::string name(reinterpret_cast<const char*>(fbx->data() + offset + 13), name_len);
            if (depth == 0) {
                if (name == "GlobalSettings") saw_global = true;
                else if (name == "Definitions") saw_defs = true;
                else if (name == "Objects") saw_objs = true;
                else if (name == "Connections") saw_conns = true;
            } else if (depth == 1) {
                if (name == "Model") ++models;
                else if (name == "NodeAttribute") ++limb_attrs;
                else if (name == "Deformer") ++deformers;
                else if (name == "Pose") ++poses;
                else if (name == "Geometry") ++geoms;
                else if (name == "Material") ++mats;
            }
            if (header_end + prop_len < end_off) {
                const size_t child_end = self(self, header_end + prop_len, end_off, depth + 1);
                EXPECT_EQ(child_end, end_off) << "Node " << name << " child block mismatch";
            }
            offset = end_off;
        }
        ADD_FAILURE() << "Missing null record terminator at depth " << depth;
        return offset;
    };
    const size_t top_end = parse_nodes(parse_nodes, 27, fbx->size(), 0);
    EXPECT_LT(top_end, fbx->size());
    EXPECT_TRUE(saw_global);
    EXPECT_TRUE(saw_defs);
    EXPECT_TRUE(saw_objs);
    EXPECT_TRUE(saw_conns);
    EXPECT_EQ(models, 4);      // Root, Pelvis, Spine, BodyMesh
    EXPECT_EQ(limb_attrs, 2);  // Pelvis, Spine
    EXPECT_EQ(poses, 1);       // BindPose
    EXPECT_EQ(mats, 2);        // BodyMat, TrimMat
    EXPECT_GE(deformers, 4);   // Skin + 2 Clusters + BlendShape + channels
    EXPECT_GE(geoms, 2);       // Mesh + Shape(s)

    // Verify footer magic
    constexpr uint8_t kFooterMagic[16] = {0xf8, 0x5a, 0x8c, 0x6a, 0xde, 0xf5, 0xd9, 0x7e,
                                          0xec, 0xe9, 0x0c, 0xe3, 0x75, 0x8f, 0x29, 0x0b};
    ASSERT_EQ(std::memcmp(fbx->data() + fbx->size() - 16, kFooterMagic, 16), 0);
}

TEST(FbxExporterTest, ExportsBinaryFbxWithAnimationStackAndCurves) {
    mesh::FbxScene scene;
    scene.name = "AnimatedRig";

    mesh::FbxNode root;
    root.name = "Root";
    root.parent = -1;
    scene.nodes.push_back(root);

    mesh::FbxNode pelvis;
    pelvis.name = "Bip001 Pelvis";
    pelvis.parent = 0;
    pelvis.is_bone = true;
    pelvis.translation = {0.0, 1.0, 0.0};
    scene.nodes.push_back(pelvis);

    mesh::FbxMeshBinding binding;
    binding.node_index = 0;
    binding.bone_nodes = {1};
    binding.mesh = make_export_mesh();
    binding.mesh.bind_poses = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1.0f, 0, 1}};
    binding.mesh.joints = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    binding.mesh.weights = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
    scene.meshes.push_back(std::move(binding));

    mesh::FbxAnimationClip clip;
    clip.name = "Idle_Test";
    clip.sample_rate = 30.0;
    clip.duration = 1.0;
    mesh::FbxBoneTrack tr;
    tr.node_index = 1;
    tr.translations = {{0.0, {0.0, 1.0, 0.0}}, {0.5, {0.0, 1.25, 0.0}}, {1.0, {0.0, 1.0, 0.0}}};
    tr.rotations_deg = {{0.0, {0.0, 0.0, 0.0}}, {0.5, {0.0, 45.0, 0.0}}, {1.0, {0.0, 0.0, 0.0}}};
    tr.scales = {{0.0, {1.0, 1.0, 1.0}}, {1.0, {1.0, 1.0, 1.0}}};
    clip.tracks.push_back(std::move(tr));
    mesh::FbxBlendShapeTrack bstr;
    bstr.mesh_index = 0;
    bstr.channel_name = "Smile";
    bstr.weights = {{0.0, 0.0}, {0.5, 100.0}, {1.0, 0.0}};
    clip.blend_shapes.push_back(std::move(bstr));
    scene.animations.push_back(std::move(clip));

    auto fbx = mesh::FbxExporter::export_scene(scene);
    ASSERT_TRUE(fbx) << fbx.error().message;
    ASSERT_GT(fbx->size(), 400u);

    int anim_stacks = 0, anim_layers = 0, curve_nodes = 0, anim_curves = 0, op_conns = 0;
    auto parse_nodes = [&](auto&& self, size_t offset, size_t limit, int depth) -> size_t {
        while (offset + 13 <= limit) {
            const uint32_t end_off = io::read_le<uint32_t>(fbx->data() + offset);
            const uint32_t num_props = io::read_le<uint32_t>(fbx->data() + offset + 4);
            const uint32_t prop_len = io::read_le<uint32_t>(fbx->data() + offset + 8);
            const uint8_t name_len = (*fbx)[offset + 12];
            if (end_off == 0 && num_props == 0 && prop_len == 0 && name_len == 0)
                return offset + 13;
            const size_t header_end = offset + 13 + name_len;
            if (header_end + prop_len > end_off || end_off > limit) {
                ADD_FAILURE() << "Invalid FBX node bounds";
                return limit;
            }
            const std::string name(reinterpret_cast<const char*>(fbx->data() + offset + 13), name_len);
            if (depth == 1) {
                if (name == "AnimationStack") ++anim_stacks;
                else if (name == "AnimationLayer") ++anim_layers;
                else if (name == "AnimationCurveNode") ++curve_nodes;
                else if (name == "AnimationCurve") ++anim_curves;
                else if (name == "C" && num_props == 4) ++op_conns;
            }
            if (header_end + prop_len < end_off) {
                const size_t child_end = self(self, header_end + prop_len, end_off, depth + 1);
                EXPECT_EQ(child_end, end_off) << "Node " << name << " child block mismatch";
            }
            offset = end_off;
        }
        ADD_FAILURE() << "Missing null record terminator at depth " << depth;
        return offset;
    };
    const size_t top_end = parse_nodes(parse_nodes, 27, fbx->size(), 0);
    EXPECT_LT(top_end, fbx->size());
    EXPECT_EQ(anim_stacks, 1);
    EXPECT_EQ(anim_layers, 1);
    EXPECT_EQ(curve_nodes, 4);   // T, R, S, DeformPercent
    EXPECT_EQ(anim_curves, 10);  // 3 + 3 + 3 + 1
    EXPECT_EQ(op_conns, 14);     // 4 target OP + 10 curve OP
}

TEST(FbxExporterTest, PromotesBoneParentToLimbNodeAndIncludesAllNodesInBindPose) {
    mesh::FbxScene scene;
    scene.name = "AruHierarchy";

    mesh::FbxNode root;
    root.name = "Root";
    root.parent = -1;
    scene.nodes.push_back(root);

    mesh::FbxNode bone_root;
    bone_root.name = "bone_root";
    bone_root.parent = 0;
    bone_root.rotation_deg = {-90.0, 0.0, 0.0};
    scene.nodes.push_back(bone_root);

    mesh::FbxNode bip;
    bip.name = "Bip001";
    bip.parent = 1;
    bip.translation = {0.0, -0.038, 0.36};
    scene.nodes.push_back(bip);

    mesh::FbxNode pelvis;
    pelvis.name = "Bip001_Pelvis";
    pelvis.parent = 2;
    pelvis.is_bone = true;
    scene.nodes.push_back(pelvis);

    mesh::FbxNode body_mesh;
    body_mesh.name = "BodyMesh";
    body_mesh.parent = 0;
    body_mesh.translation = {0.5, 0.25, 0.0};
    scene.nodes.push_back(body_mesh);

    mesh::FbxMeshBinding binding;
    binding.node_index = 4;
    binding.bone_nodes = {3};
    binding.mesh = make_export_mesh();
    binding.mesh.bind_poses = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -0.5f, -0.25f, 0, 1}};
    binding.mesh.joints = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    binding.mesh.weights = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
    scene.meshes.push_back(std::move(binding));

    auto fbx = mesh::FbxExporter::export_scene(scene);
    ASSERT_TRUE(fbx) << fbx.error().message;
    EXPECT_EQ(fbx->capacity(), fbx->size());

    std::unordered_map<std::string, std::string> model_subtypes;
    int32_t nb_pose_nodes = -1;
    std::array<double, 16> cluster_transform{};
    std::array<double, 16> cluster_transform_link{};
    bool saw_cluster_transform = false;
    bool saw_cluster_transform_link = false;
    auto read_double_array_prop = [&](size_t p, size_t prop_end, std::array<double, 16>& out) -> bool {
        if (p + 13 > prop_end || static_cast<char>((*fbx)[p]) != 'd')
            return false;
        const uint32_t arr_len = io::read_le<uint32_t>(fbx->data() + p + 1);
        const uint32_t enc = io::read_le<uint32_t>(fbx->data() + p + 5);
        const uint32_t byte_len = io::read_le<uint32_t>(fbx->data() + p + 9);
        if (arr_len != 16 || enc != 0 || byte_len != 128 || p + 13 + byte_len > prop_end)
            return false;
        for (size_t i = 0; i < 16; ++i)
            std::memcpy(&out[i], fbx->data() + p + 13 + i * 8, 8);
        return true;
    };
    auto read_str_prop = [&](size_t& p, size_t prop_end) -> std::string {
        if (p + 5 > prop_end || static_cast<char>((*fbx)[p]) != 'S')
            return {};
        ++p;
        const uint32_t len = io::read_le<uint32_t>(fbx->data() + p);
        p += 4;
        if (p + len > prop_end)
            return {};
        std::string out(reinterpret_cast<const char*>(fbx->data() + p), len);
        p += len;
        return out;
    };
    auto parse_nodes = [&](auto&& self, size_t offset, size_t limit, int depth) -> size_t {
        while (offset + 13 <= limit) {
            const uint32_t end_off = io::read_le<uint32_t>(fbx->data() + offset);
            const uint32_t num_props = io::read_le<uint32_t>(fbx->data() + offset + 4);
            const uint32_t prop_len = io::read_le<uint32_t>(fbx->data() + offset + 8);
            const uint8_t name_len = (*fbx)[offset + 12];
            if (end_off == 0 && num_props == 0 && prop_len == 0 && name_len == 0)
                return offset + 13;
            const size_t header_end = offset + 13 + name_len;
            const size_t prop_end = header_end + prop_len;
            if (prop_end > end_off || end_off > limit) {
                ADD_FAILURE() << "Invalid FBX node bounds";
                return limit;
            }
            const std::string name(reinterpret_cast<const char*>(fbx->data() + offset + 13), name_len);
            if (depth == 1 && name == "Model" && num_props == 3) {
                size_t p = header_end;
                if (p + 9 <= prop_end && static_cast<char>((*fbx)[p]) == 'L') {
                    p += 9;
                    std::string obj_name = read_str_prop(p, prop_end);
                    const auto nul = obj_name.find('\0');
                    if (nul != std::string::npos)
                        obj_name.resize(nul);
                    model_subtypes[obj_name] = read_str_prop(p, prop_end);
                }
            } else if (depth == 2 && name == "NbPoseNodes" && num_props == 1) {
                if (header_end + 5 <= prop_end && static_cast<char>((*fbx)[header_end]) == 'I')
                    nb_pose_nodes = static_cast<int32_t>(io::read_le<uint32_t>(fbx->data() + header_end + 1));
            } else if (depth == 2 && name == "Transform" && num_props == 1) {
                saw_cluster_transform = read_double_array_prop(header_end, prop_end, cluster_transform);
            } else if (depth == 2 && name == "TransformLink" && num_props == 1) {
                saw_cluster_transform_link = read_double_array_prop(header_end, prop_end, cluster_transform_link);
            }
            if (prop_end < end_off) {
                const size_t child_end = self(self, prop_end, end_off, depth + 1);
                EXPECT_EQ(child_end, end_off);
            }
            offset = end_off;
        }
        return offset;
    };
    parse_nodes(parse_nodes, 27, fbx->size(), 0);
    EXPECT_EQ(model_subtypes["Root"], "Null");
    EXPECT_EQ(model_subtypes["bone_root"], "Null");
    EXPECT_EQ(model_subtypes["Bip001"], "LimbNode");
    EXPECT_EQ(model_subtypes["Bip001_Pelvis"], "LimbNode");
    EXPECT_EQ(model_subtypes["BodyMesh"], "Mesh");
    EXPECT_EQ(nb_pose_nodes, 5);
    ASSERT_TRUE(saw_cluster_transform);
    ASSERT_TRUE(saw_cluster_transform_link);
    EXPECT_NEAR(cluster_transform[12], -0.5, 1e-6);
    EXPECT_NEAR(cluster_transform[13], -0.25, 1e-6);
    const auto mesh_world = mesh::FbxExporter::multiply_matrix(cluster_transform_link, cluster_transform);
    EXPECT_NEAR(mesh_world[12], 0.5, 1e-6);
    EXPECT_NEAR(mesh_world[13], 0.25, 1e-6);
}

TEST(FbxExporterTest, PromotesIntermediateNodeBetweenBonesToLimbNode) {
    mesh::FbxScene scene;
    scene.name = "GapHierarchy";

    mesh::FbxNode root;
    root.name = "Root";
    root.parent = -1;
    scene.nodes.push_back(root);

    mesh::FbxNode bone_root;
    bone_root.name = "bone_root";
    bone_root.parent = 0;
    scene.nodes.push_back(bone_root);

    mesh::FbxNode arm_root;
    arm_root.name = "ArmRoot";
    arm_root.parent = 1;
    scene.nodes.push_back(arm_root);

    mesh::FbxNode bone_a;
    bone_a.name = "BoneA";
    bone_a.parent = 2;
    bone_a.is_bone = true;
    scene.nodes.push_back(bone_a);

    mesh::FbxNode helper;
    helper.name = "Helper";
    helper.parent = 3;
    scene.nodes.push_back(helper);

    mesh::FbxNode bone_b;
    bone_b.name = "BoneB";
    bone_b.parent = 4;
    bone_b.is_bone = true;
    scene.nodes.push_back(bone_b);

    mesh::FbxNode body_mesh;
    body_mesh.name = "BodyMesh";
    body_mesh.parent = 0;
    scene.nodes.push_back(body_mesh);

    mesh::FbxMeshBinding binding;
    binding.node_index = 6;
    binding.bone_nodes = {3, 5};
    binding.mesh = make_export_mesh();
    binding.mesh.bind_poses = {
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
    };
    binding.mesh.joints = {{0, 0, 0, 0}, {0, 1, 0, 0}, {1, 0, 0, 0}};
    binding.mesh.weights = {{1, 0, 0, 0}, {0.5f, 0.5f, 0, 0}, {1, 0, 0, 0}};
    scene.meshes.push_back(std::move(binding));

    auto fbx = mesh::FbxExporter::export_scene(scene);
    ASSERT_TRUE(fbx) << fbx.error().message;

    std::unordered_map<std::string, std::string> model_subtypes;
    auto read_str_prop = [&](size_t& p, size_t prop_end) -> std::string {
        if (p + 5 > prop_end || static_cast<char>((*fbx)[p]) != 'S')
            return {};
        ++p;
        const uint32_t len = io::read_le<uint32_t>(fbx->data() + p);
        p += 4;
        if (p + len > prop_end)
            return {};
        std::string out(reinterpret_cast<const char*>(fbx->data() + p), len);
        p += len;
        return out;
    };
    auto parse_nodes = [&](auto&& self, size_t offset, size_t limit, int depth) -> size_t {
        while (offset + 13 <= limit) {
            const uint32_t end_off = io::read_le<uint32_t>(fbx->data() + offset);
            const uint32_t num_props = io::read_le<uint32_t>(fbx->data() + offset + 4);
            const uint32_t prop_len = io::read_le<uint32_t>(fbx->data() + offset + 8);
            const uint8_t name_len = (*fbx)[offset + 12];
            if (end_off == 0 && num_props == 0 && prop_len == 0 && name_len == 0)
                return offset + 13;
            const size_t header_end = offset + 13 + name_len;
            const size_t prop_end = header_end + prop_len;
            if (prop_end > end_off || end_off > limit) {
                ADD_FAILURE() << "Invalid FBX node bounds";
                return limit;
            }
            const std::string name(reinterpret_cast<const char*>(fbx->data() + offset + 13), name_len);
            if (depth == 1 && name == "Model" && num_props == 3) {
                size_t p = header_end;
                if (p + 9 <= prop_end && static_cast<char>((*fbx)[p]) == 'L') {
                    p += 9;
                    std::string obj_name = read_str_prop(p, prop_end);
                    const auto nul = obj_name.find('\0');
                    if (nul != std::string::npos)
                        obj_name.resize(nul);
                    model_subtypes[obj_name] = read_str_prop(p, prop_end);
                }
            }
            if (prop_end < end_off) {
                const size_t child_end = self(self, prop_end, end_off, depth + 1);
                EXPECT_EQ(child_end, end_off);
            }
            offset = end_off;
        }
        return offset;
    };
    parse_nodes(parse_nodes, 27, fbx->size(), 0);
    EXPECT_EQ(model_subtypes["Root"], "Null");
    EXPECT_EQ(model_subtypes["bone_root"], "Null");
    EXPECT_EQ(model_subtypes["ArmRoot"], "LimbNode");
    EXPECT_EQ(model_subtypes["BoneA"], "LimbNode");
    EXPECT_EQ(model_subtypes["Helper"], "LimbNode");
    EXPECT_EQ(model_subtypes["BoneB"], "LimbNode");
}

// ===========================================================================
// AudioDecoder
// ===========================================================================

TEST(AudioDecoderTest, WritesPcmAndFloatWavHeadersAndPayloads) {
    Bytes pcm;
    const std::array<int16_t, 4> samples{-1000, 0, 1234, -32768};
    for (int16_t s : samples) put_le<int16_t>(pcm, s);
    auto wav = audio::AudioDecoder::wav(byte_view(pcm), 2, 48000, 16);
    ASSERT_TRUE(wav) << wav.error().message;
    ASSERT_EQ(wav->size(), 44u + pcm.size());
    const auto* p = wav->data();
    EXPECT_EQ(std::memcmp(p, "RIFF", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(p + 4), static_cast<uint32_t>(wav->size() - 8));
    EXPECT_EQ(std::memcmp(p + 8, "WAVEfmt ", 8), 0);
    EXPECT_EQ(io::read_le<uint32_t>(p + 16), 16u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 20), 1u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 22), 2u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 24), 48000u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 28), 192000u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 32), 4u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 34), 16u);
    EXPECT_EQ(std::memcmp(p + 36, "data", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(p + 40), static_cast<uint32_t>(pcm.size()));
    EXPECT_EQ(Bytes(p + 44, p + 44 + pcm.size()), pcm);

    // Odd PCM8 payload is padded to an even byte count.
    Bytes mono8{1, 2, 3};
    auto wav8 = audio::AudioDecoder::wav(byte_view(mono8), 1, 8000, 8);
    ASSERT_TRUE(wav8);
    ASSERT_EQ(wav8->size(), 48u);
    EXPECT_EQ(io::read_le<uint32_t>(wav8->data() + 4), 40u);
    EXPECT_EQ(io::read_le<uint32_t>(wav8->data() + 40), 3u);
    EXPECT_EQ((*wav8)[47], 0);

    Bytes floats;
    put_le<float>(floats, 0.5f);
    put_le<float>(floats, -0.25f);
    auto wavf = audio::AudioDecoder::wav(byte_view(floats), 1, 44100, 32, true);
    ASSERT_TRUE(wavf);
    ASSERT_EQ(wavf->size(), 56u + floats.size());
    const auto* q = wavf->data();
    EXPECT_EQ(io::read_le<uint16_t>(q + 20), 3u);
    EXPECT_EQ(std::memcmp(q + 36, "fact", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(q + 40), 4u);
    EXPECT_EQ(io::read_le<uint32_t>(q + 44), 2u);
    EXPECT_EQ(std::memcmp(q + 48, "data", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(q + 52), static_cast<uint32_t>(floats.size()));
    EXPECT_EQ(Bytes(q + 56, q + 56 + floats.size()), floats);

    EXPECT_FALSE(audio::AudioDecoder::wav(byte_view(pcm), 0, 48000, 16));
    EXPECT_FALSE(audio::AudioDecoder::wav(byte_view(pcm), 2, 0, 16));
    EXPECT_FALSE(audio::AudioDecoder::wav(byte_view(pcm), 2, 48000, 12));
    EXPECT_FALSE(audio::AudioDecoder::wav(byte_view(pcm), 2, 48000, 16, true));
    Bytes odd(3, 0);
    EXPECT_FALSE(audio::AudioDecoder::wav(byte_view(odd), 2, 48000, 16));
}

namespace {
Bytes build_fsb5_pcm() {
    Bytes out;
    out.insert(out.end(), {'F', 'S', 'B', '5'});
    put_le<uint32_t>(out, 1);      // version
    put_le<uint32_t>(out, 2);      // sample count
    put_le<uint32_t>(out, 24);     // header table size
    put_le<uint32_t>(out, 18);     // name table size
    put_le<uint32_t>(out, 64);     // data size
    put_le<uint32_t>(out, 2);      // codec PCM16
    append_zeros(out, 32);         // version 1 padding

    const uint64_t word0 =
        (uint64_t{4} << 34) | (uint64_t{0} << 7) | (uint64_t{0} << 5) | (uint64_t{8} << 1) | 1u;
    put_le<uint64_t>(out, word0);
    put_le<uint32_t>(out, (2u << 25) | (4u << 1)); // frequency metadata chunk
    put_le<uint32_t>(out, 48000);
    const uint64_t word1 =
        (uint64_t{8} << 34) | (uint64_t{1} << 7) | (uint64_t{0} << 5) | (uint64_t{8} << 1);
    put_le<uint64_t>(out, word1);

    put_le<uint32_t>(out, 8);
    put_le<uint32_t>(out, 13);
    out.insert(out.end(), {'b', 'o', 'o', 'm', 0, 'w', 'i', 'n', 'd', 0});
    for (size_t i = 0; i < 64; ++i) out.push_back(static_cast<uint8_t>((i * 7 + 3) & 0xFF));
    return out;
}
} // namespace

TEST(AudioDecoderTest, ParsesFsb5HeaderMetadataNamesAndSamples) {
    const Bytes fsb = build_fsb5_pcm();
    auto parsed = audio::AudioDecoder::parse_fsb5(byte_view(fsb));
    ASSERT_TRUE(parsed) << parsed.error().message;
    ASSERT_EQ(parsed->size(), 2u);
    const auto& first = (*parsed)[0];
    EXPECT_EQ(first.codec, audio::Codec::PCM16);
    EXPECT_EQ(first.name, "boom");
    EXPECT_EQ(first.channels, 1u);
    EXPECT_EQ(first.frequency, 48000u); // overridden by metadata
    EXPECT_EQ(first.frames, 4u);
    ASSERT_EQ(first.metadata.size(), 1u);
    EXPECT_EQ(first.metadata[0].type, 2);
    ASSERT_EQ(first.metadata[0].data.size(), 4u);
    EXPECT_EQ(io::read_le<uint32_t>(first.metadata[0].data.data()), 48000u);
    EXPECT_EQ(first.data.size(), 32u);
    const auto& second = (*parsed)[1];
    EXPECT_EQ(second.name, "wind");
    EXPECT_EQ(second.channels, 1u);
    EXPECT_EQ(second.frequency, 44100u);
    EXPECT_EQ(second.frames, 8u);
    EXPECT_TRUE(second.metadata.empty());
    EXPECT_EQ(second.data.size(), 32u);
    EXPECT_EQ(std::memcmp(second.data.data(), fsb.data() + 60 + 24 + 18 + 32, 32), 0);

    auto wav = audio::AudioDecoder::extract(first);
    ASSERT_TRUE(wav) << wav.error().message;
    EXPECT_EQ(std::memcmp(wav->data(), "RIFF", 4), 0);
    EXPECT_EQ(io::read_le<uint32_t>(wav->data() + 24), 48000u);
    EXPECT_EQ(io::read_le<uint32_t>(wav->data() + 40), 8u); // 4 frames * 1 channel * 2 bytes
    EXPECT_EQ(std::memcmp(wav->data() + 44, first.data.data(), 8), 0);

    auto second_wav = audio::AudioDecoder::extract(second);
    ASSERT_TRUE(second_wav);
    EXPECT_EQ(io::read_le<uint32_t>(second_wav->data() + 40), 16u);
    EXPECT_EQ(std::memcmp(second_wav->data() + 44, second.data.data(), 16), 0);
}

TEST(AudioDecoderTest, RejectsMalformedFsb5AndPassesThroughPayloads) {
    const Bytes fsb = build_fsb5_pcm();
    Bytes truncated(fsb.begin(), fsb.end() - 1);
    auto short_result = audio::AudioDecoder::parse_fsb5(byte_view(truncated));
    ASSERT_FALSE(short_result);
    EXPECT_EQ(short_result.error().code, ErrorCode::EndOfFile);

    Bytes tiny(32, 0);
    auto tiny_result = audio::AudioDecoder::parse_fsb5(byte_view(tiny));
    ASSERT_FALSE(tiny_result);
    EXPECT_EQ(tiny_result.error().code, ErrorCode::CorruptData);

    Bytes wrong_magic = fsb;
    wrong_magic[0] = 'X';
    auto magic_result = audio::AudioDecoder::parse_fsb5(byte_view(wrong_magic));
    ASSERT_FALSE(magic_result);
    EXPECT_EQ(magic_result.error().code, ErrorCode::CorruptData);

    // Out-of-order sample offsets are rejected.
    Bytes bad_offset = fsb;
    const uint64_t descending0 =
        (uint64_t{4} << 34) | (uint64_t{2} << 7) | (uint64_t{0} << 5) | (uint64_t{8} << 1) | 1u;
    const uint64_t descending1 =
        (uint64_t{8} << 34) | (uint64_t{1} << 7) | (uint64_t{0} << 5) | (uint64_t{8} << 1);
    io::write_le(bad_offset.data() + 60, descending0);
    io::write_le(bad_offset.data() + 60 + 16, descending1);
    auto offset_result = audio::AudioDecoder::parse_fsb5(byte_view(bad_offset));
    ASSERT_FALSE(offset_result);
    EXPECT_EQ(offset_result.error().code, ErrorCode::CorruptData);

    Bytes passthrough{9, 8, 7, 6, 5};
    auto copied = audio::AudioDecoder::pass_through(byte_view(passthrough));
    ASSERT_TRUE(copied);
    EXPECT_EQ(*copied, passthrough);

    audio::Sample vorbis;
    vorbis.codec = audio::Codec::Vorbis;
    vorbis.data = byte_view(passthrough);
    auto extracted = audio::AudioDecoder::extract(vorbis);
    ASSERT_TRUE(extracted);
    EXPECT_EQ(*extracted, passthrough);

    audio::Sample unsupported;
    unsupported.codec = static_cast<audio::Codec>(99);
    auto error = audio::AudioDecoder::extract(unsupported);
    ASSERT_FALSE(error);
    EXPECT_EQ(error.error().code, ErrorCode::NotSupported);
}

// ===========================================================================
// ShaderInspector
// ===========================================================================

TEST(ShaderInspectorTest, InspectsShaderMetadataPropertiesAndBlobKinds) {
    const std::string glsl = "#version 330\nvoid main(){ gl_Position = vec4(0); }\n";
    Bytes script(glsl.begin(), glsl.end());
    Bytes dxbc{'D', 'X', 'B', 'C', 0, 1, 2, 3};
    unity::Shader s;
    s.name = "TestShader";
    s.properties = {"_Color", "_MainTex"};
    s.sub_shader_count = 3;
    s.script = byte_view(script);
    s.compressed_blob = byte_view(dxbc);
    auto info = shader::ShaderInspector::inspect(s);
    ASSERT_TRUE(info) << info.error().message;
    EXPECT_EQ(info->at("name"), "TestShader");
    ASSERT_EQ(info->at("properties").size(), 2u);
    EXPECT_EQ(info->at("properties").at(0), "_Color");
    EXPECT_EQ(info->at("properties").at(1), "_MainTex");
    EXPECT_EQ(info->at("sub_shader_count"), 3);
    EXPECT_TRUE(info->at("passes").is_array());
    EXPECT_TRUE(info->at("passes").empty());
    ASSERT_EQ(info->at("subprograms").size(), 1u);
    const auto& blob = info->at("subprograms").at(0);
    EXPECT_EQ(blob.at("format"), "DXBC");
    EXPECT_EQ(blob.at("size"), dxbc.size());
    EXPECT_TRUE(blob.contains("hex"));
    EXPECT_FALSE(blob.contains("text"));
    ASSERT_TRUE(info->contains("script"));
    EXPECT_EQ(info->at("script").at("format"), "GLSL");
    EXPECT_EQ(info->at("script").at("text"), glsl);

    struct KindCase {
        std::string bytes;
        const char* format;
        bool text;
    };
    const std::array<KindCase, 5> kinds{{
        {std::string("\x03\x02\x23\x07\x00", 5), "SPIR-V", false},
        {"@vertex fn vs() -> @builtin(position) vec4f { return vec4f(); }", "WGSL", true},
        {"plain text shader body", "text", true},
        {std::string("abc\0def", 7), "binary", false},
        {glsl, "GLSL", true},
    }};
    for (const auto& c : kinds) {
        Bytes data(c.bytes.begin(), c.bytes.end());
        unity::Shader shader;
        shader.name = "Kind";
        shader.script = byte_view(data);
        auto j = shader::ShaderInspector::inspect(shader);
        ASSERT_TRUE(j) << j.error().message;
        EXPECT_EQ(j->at("script").at("format"), c.format);
        EXPECT_EQ(j->at("script").at("size"), data.size());
        EXPECT_EQ(j->at("script").contains("text"), c.text);
        EXPECT_EQ(j->at("script").contains("hex"), !c.text);
    }

    unity::Shader empty;
    empty.name = "Empty";
    auto no_script = shader::ShaderInspector::inspect(empty);
    ASSERT_TRUE(no_script);
    EXPECT_FALSE(no_script->contains("script"));
    EXPECT_TRUE(no_script->at("subprograms").empty());
}

namespace {
Bytes shader_modern_object(const std::string& name, const std::vector<std::string>& properties,
                           uint32_t sub_shaders) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, static_cast<uint32_t>(properties.size()));
    for (const auto& property : properties) {
        append_aligned_string(out, property);
        append_aligned_string(out, "description");
        put_le<uint32_t>(out, 0); // attributes/strings
        append_zeros(out, 24);
        append_aligned_string(out, "");
        put_le<uint32_t>(out, 0);
    }
    put_le<uint32_t>(out, sub_shaders);
    append_zeros(out, static_cast<size_t>(sub_shaders) * 4);
    return out;
}

Bytes shader_legacy_object(const std::string& name, const std::string& script) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, static_cast<uint32_t>(script.size()));
    out.insert(out.end(), script.begin(), script.end());
    return out;
}
} // namespace

TEST(ShaderInspectorTest, DumpsShaderCoreObjectsAsTextAndJson) {
    auto modern_object = make_core_object("2019.4.0f1", 48,
                                          shader_modern_object("ModernShader", {"_Color", "_Gloss"}, 2));
    ASSERT_TRUE(modern_object.has_value());
    ASSERT_TRUE(std::holds_alternative<unity::Shader>(modern_object->value));
    const auto& modern_shader = std::get<unity::Shader>(modern_object->value);
    EXPECT_EQ(modern_shader.name, "ModernShader");
    EXPECT_EQ(modern_shader.properties, (std::vector<std::string>{"_Color", "_Gloss"}));
    EXPECT_EQ(shader::ShaderInspector::decoded_size(*modern_object), 0u);

    auto json_text = shader::ShaderInspector::dump(*modern_object, true);
    ASSERT_TRUE(json_text) << json_text.error().message;
    Json parsed;
    ASSERT_NO_THROW(parsed = Json::parse(*json_text));
    EXPECT_EQ(parsed.at("name"), "ModernShader");
    EXPECT_EQ(parsed.at("properties").size(), 2u);
    EXPECT_EQ(parsed.at("properties").at(0), "_Color");
    EXPECT_EQ(parsed.at("sub_shader_count"), 2);
    EXPECT_TRUE(parsed.contains("serialized_blob"));
    EXPECT_GE(parsed.at("serialized_blob").at("size").get<size_t>(), 1u);

    auto text = shader::ShaderInspector::dump(*modern_object, false);
    ASSERT_TRUE(text) << text.error().message;
    EXPECT_NE(text->find("Shader \"ModernShader\""), std::string::npos);
    EXPECT_NE(text->find("Properties"), std::string::npos);
    EXPECT_NE(text->find("_Color"), std::string::npos);
    EXPECT_NE(text->find("Passes"), std::string::npos);
    EXPECT_NE(text->find("\n// "), std::string::npos);

    const std::string glsl = "#version 330\nvoid main(){ gl_Position = vec4(0); }\n";
    auto legacy_object = make_core_object("5.4.0f1", 48, shader_legacy_object("LegacyShader", glsl));
    ASSERT_TRUE(legacy_object.has_value());
    auto legacy_json = shader::ShaderInspector::dump(*legacy_object, true);
    ASSERT_TRUE(legacy_json) << legacy_json.error().message;
    Json legacy_parsed;
    ASSERT_NO_THROW(legacy_parsed = Json::parse(*legacy_json));
    EXPECT_EQ(legacy_parsed.at("name"), "LegacyShader");
    ASSERT_TRUE(legacy_parsed.contains("script"));
    EXPECT_EQ(legacy_parsed.at("script").at("format"), "GLSL");
    EXPECT_EQ(legacy_parsed.at("script").at("text"), glsl);
    EXPECT_FALSE(legacy_parsed.contains("serialized_blob"));
    auto legacy_text = shader::ShaderInspector::dump(*legacy_object, false);
    ASSERT_TRUE(legacy_text);
    EXPECT_NE(legacy_text->find("// GLSL"), std::string::npos);
    EXPECT_NE(legacy_text->find("gl_Position"), std::string::npos);
}

// ===========================================================================
// ShaderDecompiler
// ===========================================================================

// Minimal valid SPIR-V vertex shader:
//   #version 450
//   void main() { gl_Position = vec4(0.0); }
constexpr std::array<uint32_t, 70> kValidSpirvVertex = {
    0x07230203, 0x00010000, 0x00070000, 0x0000000b, 0x00000000, 0x00020011, 0x00000001, 0x0003000e,
    0x00000000, 0x00000001, 0x0006000f, 0x00000000, 0x00000001, 0x6e69616d, 0x00000000, 0x00000002,
    0x00040005, 0x00000001, 0x6e69616d, 0x00000000, 0x00030005, 0x00000002, 0x00736f70, 0x00040047,
    0x00000002, 0x0000000b, 0x00000000, 0x00020013, 0x00000003, 0x00030021, 0x00000004, 0x00000003,
    0x00030016, 0x00000005, 0x00000020, 0x00040017, 0x00000006, 0x00000005, 0x00000004, 0x0004002b,
    0x00000005, 0x00000007, 0x00000000, 0x0007002c, 0x00000006, 0x00000008, 0x00000007, 0x00000007,
    0x00000007, 0x00000007, 0x00040020, 0x00000009, 0x00000003, 0x00000006, 0x0004003b, 0x00000009,
    0x00000002, 0x00000003, 0x00050036, 0x00000003, 0x00000001, 0x00000000, 0x00000004, 0x000200f8,
    0x0000000a, 0x0003003e, 0x00000002, 0x00000008, 0x000100fd, 0x00010038,
};

// Minimal valid SM4 DXBC container with a ps_4_0 RET instruction and a valid
// DXBC checksum. The contained SPIR-V is a valid (empty) fragment shader.
constexpr std::array<uint8_t, 56> kValidDxbcPs40 = {
    0x44, 0x58, 0x42, 0x43, 0xb1, 0x0e, 0x26, 0x4e, 0xce, 0xa3, 0x9f, 0x22, 0xb3, 0xd6, 0x64, 0x2c,
    0xea, 0x1a, 0xc7, 0xe8, 0x01, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x24, 0x00, 0x00, 0x00, 0x53, 0x48, 0x44, 0x52, 0x0c, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x3e, 0x00, 0x00, 0x01,
};

Bytes spirv_words_to_bytes(std::span<const uint32_t> words) {
    Bytes out;
    out.reserve(words.size() * sizeof(uint32_t));
    for (uint32_t word : words) put_le<uint32_t>(out, word);
    return out;
}

TEST(ShaderDecompilerTest, DecompilesValidSpirvAndByteViewWithUnalignedPrefix) {
    const std::span<const uint32_t> words(kValidSpirvVertex);
    if (!shader::has_spirv_to_glsl()) {
        auto unsupported = shader::spirv_to_glsl(words);
        ASSERT_FALSE(unsupported);
        EXPECT_EQ(unsupported.error().code, ErrorCode::NotSupported);
        const Bytes bytes = spirv_words_to_bytes(words);
        auto byte_unsupported = shader::spirv_to_glsl(byte_view(bytes));
        ASSERT_FALSE(byte_unsupported);
        EXPECT_EQ(byte_unsupported.error().code, ErrorCode::NotSupported);
        return;
    }

    auto glsl = shader::spirv_to_glsl(words);
    ASSERT_TRUE(glsl) << glsl.error().message;
    EXPECT_FALSE(glsl->empty());
    EXPECT_NE(glsl->find("#version"), std::string::npos);
    EXPECT_NE(glsl->find("main("), std::string::npos);
    EXPECT_NE(glsl->find("gl_Position"), std::string::npos);

    const Bytes spirv = spirv_words_to_bytes(words);
    auto from_bytes = shader::spirv_to_glsl(byte_view(spirv));
    ASSERT_TRUE(from_bytes) << from_bytes.error().message;
    EXPECT_EQ(*from_bytes, *glsl);

    // Unity may prepend metadata, leaving the SPIR-V magic unaligned.
    Bytes prefixed{0xAA, 0xBB, 0xCC};
    prefixed.insert(prefixed.end(), spirv.begin(), spirv.end());
    auto prefixed_glsl = shader::spirv_to_glsl(byte_view(prefixed));
    ASSERT_TRUE(prefixed_glsl) << prefixed_glsl.error().message;
    EXPECT_EQ(*prefixed_glsl, *glsl);
}

TEST(ShaderDecompilerTest, DecompilesMinimalSm4DxbcContainer) {
    const Bytes dxbc(kValidDxbcPs40.begin(), kValidDxbcPs40.end());
    if (!shader::has_dxbc_to_spirv()) {
        auto unsupported = shader::dxbc_to_spirv(byte_view(dxbc));
        ASSERT_FALSE(unsupported);
        EXPECT_EQ(unsupported.error().code, ErrorCode::NotSupported);
        auto glsl = shader::decompile_dxbc_to_glsl(byte_view(dxbc));
        ASSERT_FALSE(glsl);
        EXPECT_EQ(glsl.error().code, ErrorCode::NotSupported);
        return;
    }

    auto spirv = shader::dxbc_to_spirv(byte_view(dxbc));
    ASSERT_TRUE(spirv) << spirv.error().message;
    ASSERT_FALSE(spirv->empty());
    EXPECT_EQ(spirv->front(), 0x07230203u);

    Bytes prefixed{'M', 'E', 'T', 'A', 0};
    prefixed.insert(prefixed.end(), dxbc.begin(), dxbc.end());
    auto prefixed_spirv = shader::dxbc_to_spirv(byte_view(prefixed));
    ASSERT_TRUE(prefixed_spirv) << prefixed_spirv.error().message;
    EXPECT_EQ(*prefixed_spirv, *spirv);

    auto glsl = shader::decompile_dxbc_to_glsl(byte_view(dxbc));
    if (!shader::has_spirv_to_glsl()) {
        ASSERT_FALSE(glsl);
        EXPECT_EQ(glsl.error().code, ErrorCode::NotSupported);
        return;
    }
    ASSERT_TRUE(glsl) << glsl.error().message;
    EXPECT_FALSE(glsl->empty());
    EXPECT_NE(glsl->find("#version"), std::string::npos);
    EXPECT_NE(glsl->find("main("), std::string::npos);
}

TEST(ShaderDecompilerTest, RejectsMalformedDxbcAndSpirvInputs) {
    const Bytes valid_dxbc(kValidDxbcPs40.begin(), kValidDxbcPs40.end());
    const auto expect_dxbc_error = [&](const Bytes& bytes, ErrorCode when_supported) {
        auto result = shader::dxbc_to_spirv(byte_view(bytes));
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code,
                  shader::has_dxbc_to_spirv() ? when_supported : ErrorCode::NotSupported);
    };
    const ErrorCode dxbc_corrupt =
        shader::has_dxbc_to_spirv() ? ErrorCode::CorruptData : ErrorCode::NotSupported;
    for (size_t length = 0; length < valid_dxbc.size(); ++length) {
        Bytes truncated(valid_dxbc.begin(),
                        valid_dxbc.begin() + static_cast<std::ptrdiff_t>(length));
        expect_dxbc_error(truncated, dxbc_corrupt);
    }
    expect_dxbc_error(Bytes{}, dxbc_corrupt);
    expect_dxbc_error(Bytes{'D', 'X', 'B', 'C'}, dxbc_corrupt);
    expect_dxbc_error(Bytes(32, 0), dxbc_corrupt);

    Bytes bad_size = valid_dxbc;
    bad_size[24] = 0xff;
    expect_dxbc_error(bad_size, dxbc_corrupt);
    Bytes bad_chunk_count = valid_dxbc;
    bad_chunk_count[28] = 0xff;
    expect_dxbc_error(bad_chunk_count, dxbc_corrupt);
    Bytes bad_chunk_offset = valid_dxbc;
    bad_chunk_offset[32] = 0xff;
    expect_dxbc_error(bad_chunk_offset, dxbc_corrupt);

    if (shader::has_dxbc_to_spirv()) {
        Bytes bad_checksum = valid_dxbc;
        bad_checksum[4] ^= 0xff;
        auto result = shader::dxbc_to_spirv(byte_view(bad_checksum));
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, ErrorCode::ParseError);
        EXPECT_FALSE(result.error().message.empty());
    }

    const Bytes malformed_dxbc{'D', 'X', 'B', 'C', 0, 1, 2, 3};
    auto malformed_glsl = shader::decompile_dxbc_to_glsl(byte_view(malformed_dxbc));
    ASSERT_FALSE(malformed_glsl);
    const ErrorCode decompile_malformed = (!shader::has_spirv_to_glsl() || !shader::has_dxbc_to_spirv())
                                              ? ErrorCode::NotSupported
                                              : ErrorCode::CorruptData;
    EXPECT_EQ(malformed_glsl.error().code, decompile_malformed);

    const auto expect_spirv_error = [&](auto&& result, ErrorCode when_supported) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code,
                  shader::has_spirv_to_glsl() ? when_supported : ErrorCode::NotSupported);
    };

    const std::span<const uint32_t> words(kValidSpirvVertex);
    expect_spirv_error(shader::spirv_to_glsl(std::span<const uint32_t>()), ErrorCode::CorruptData);
    const std::array<uint32_t, 4> short_words{0x07230203, 0x00010000, 0x00070000, 0x0000000b};
    expect_spirv_error(shader::spirv_to_glsl(std::span<const uint32_t>(short_words)),
                       ErrorCode::CorruptData);
    auto bad_magic = kValidSpirvVertex;
    bad_magic[0] = 0xDEADBEEFu;
    expect_spirv_error(shader::spirv_to_glsl(std::span<const uint32_t>(bad_magic)),
                       ErrorCode::CorruptData);
    auto zero_bound = kValidSpirvVertex;
    zero_bound[3] = 0;
    expect_spirv_error(shader::spirv_to_glsl(std::span<const uint32_t>(zero_bound)),
                       ErrorCode::CorruptData);
    auto huge_bound = kValidSpirvVertex;
    huge_bound[3] = 0x400000u;
    expect_spirv_error(shader::spirv_to_glsl(std::span<const uint32_t>(huge_bound)),
                       ErrorCode::CorruptData);
    expect_spirv_error(shader::spirv_to_glsl(words.first(8)), ErrorCode::ParseError);

    const Bytes valid_spirv = spirv_words_to_bytes(words);
    const Bytes empty_bytes;
    expect_spirv_error(shader::spirv_to_glsl(byte_view(empty_bytes)), ErrorCode::CorruptData);
    const Bytes bad_magic_bytes{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    expect_spirv_error(shader::spirv_to_glsl(byte_view(bad_magic_bytes)), ErrorCode::CorruptData);
    const Bytes misaligned_bytes{0x03, 0x02, 0x23, 0x07, 0x00};
    expect_spirv_error(shader::spirv_to_glsl(byte_view(misaligned_bytes)), ErrorCode::CorruptData);
    const Bytes only_magic{0x03, 0x02, 0x23, 0x07};
    expect_spirv_error(shader::spirv_to_glsl(byte_view(only_magic)), ErrorCode::CorruptData);
    const Bytes truncated_spirv(valid_spirv.begin(),
                                valid_spirv.begin() + static_cast<std::ptrdiff_t>(32));
    expect_spirv_error(shader::spirv_to_glsl(byte_view(truncated_spirv)), ErrorCode::ParseError);
}

TEST(ShaderInspectorTest, DecompilesSpirvScriptAndCompressedBlob) {
    const Bytes spirv = spirv_words_to_bytes(kValidSpirvVertex);
    unity::Shader shader;
    shader.name = "SpirvShader";
    shader.script = byte_view(spirv);
    auto info = shader::ShaderInspector::inspect(shader);
    ASSERT_TRUE(info) << info.error().message;
    ASSERT_TRUE(info->contains("script"));
    const auto& script = info->at("script");
    EXPECT_EQ(script.at("format"), "SPIR-V");
    EXPECT_EQ(script.at("size"), spirv.size());
    EXPECT_TRUE(script.contains("hex"));
    if (shader::has_spirv_to_glsl()) {
        ASSERT_TRUE(script.contains("glsl"));
        EXPECT_EQ(script.at("decompiled"), true);
        const std::string glsl = script.at("glsl").get<std::string>();
        EXPECT_NE(glsl.find("#version"), std::string::npos);
        EXPECT_NE(glsl.find("main("), std::string::npos);
    } else {
        EXPECT_FALSE(script.contains("glsl"));
        EXPECT_FALSE(script.contains("decompiled"));
        EXPECT_TRUE(script.contains("decompile_error"));
    }

    unity::Shader blob_shader;
    blob_shader.name = "SpirvBlob";
    blob_shader.compressed_blob = byte_view(spirv);
    auto blob_info = shader::ShaderInspector::inspect(blob_shader);
    ASSERT_TRUE(blob_info) << blob_info.error().message;
    ASSERT_EQ(blob_info->at("subprograms").size(), 1u);
    const auto& sub = blob_info->at("subprograms").at(0);
    EXPECT_EQ(sub.at("format"), "SPIR-V");
    EXPECT_EQ(sub.at("size"), spirv.size());
    if (shader::has_spirv_to_glsl()) {
        ASSERT_TRUE(sub.contains("glsl"));
        EXPECT_EQ(sub.at("decompiled"), true);
        const std::string glsl = sub.at("glsl").get<std::string>();
        EXPECT_NE(glsl.find("#version"), std::string::npos);
        EXPECT_NE(glsl.find("main("), std::string::npos);
    } else {
        EXPECT_FALSE(sub.contains("glsl"));
        EXPECT_FALSE(sub.contains("decompiled"));
        EXPECT_TRUE(sub.contains("decompile_error"));
    }
}

TEST(ShaderInspectorTest, DumpsDecompiledSpirvGlslInsteadOfRawHex) {
    const Bytes spirv = spirv_words_to_bytes(kValidSpirvVertex);
    std::string binary;
    binary.reserve(spirv.size());
    for (uint8_t byte : spirv) binary.push_back(static_cast<char>(byte));
    auto object = make_core_object("5.4.0f1", 48, shader_legacy_object("SpirvShader", binary));
    ASSERT_TRUE(object.has_value());

    auto text = shader::ShaderInspector::dump(*object, false);
    ASSERT_TRUE(text) << text.error().message;
    EXPECT_NE(text->find("Shader \"SpirvShader\""), std::string::npos);
    if (shader::has_spirv_to_glsl()) {
        EXPECT_NE(text->find("// SPIR-V"), std::string::npos);
        EXPECT_NE(text->find("#version"), std::string::npos);
        EXPECT_NE(text->find("void main()"), std::string::npos);
        EXPECT_NE(text->find("gl_Position"), std::string::npos);
        std::string hex;
        hex.reserve(spirv.size() * 2);
        constexpr char digits[] = "0123456789abcdef";
        for (uint8_t byte : spirv) {
            const size_t value = byte;
            hex.push_back(digits[value >> 4]);
            hex.push_back(digits[value & 15]);
        }
        EXPECT_EQ(text->find(hex), std::string::npos);
    }
}

TEST(ShaderInspectorTest, SurfacesNonfatalDecompileErrorForCorruptDxbcBlob) {
    const Bytes dxbc{'D', 'X', 'B', 'C', 0, 1, 2, 3};
    unity::Shader shader;
    shader.name = "CorruptDxbc";
    shader.compressed_blob = byte_view(dxbc);
    auto info = shader::ShaderInspector::inspect(shader);
    ASSERT_TRUE(info) << info.error().message;
    ASSERT_EQ(info->at("subprograms").size(), 1u);
    const auto& blob = info->at("subprograms").at(0);
    EXPECT_EQ(blob.at("format"), "DXBC");
    EXPECT_EQ(blob.at("size"), dxbc.size());
    EXPECT_TRUE(blob.contains("hex"));
    EXPECT_TRUE(blob.contains("decompile_error"));
    EXPECT_FALSE(blob.at("decompile_error").get<std::string>().empty());
    EXPECT_FALSE(blob.contains("glsl"));
    EXPECT_FALSE(blob.contains("decompiled"));
}

TEST(TextureDecoderTest, SignedTextureFormatNumberingAndDecoding) {
    static_assert(static_cast<int32_t>(texture::TextureFormat::ASTC_HDR_4x4) == 66);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RGBA64) == 74);
    static_assert(static_cast<int32_t>(texture::TextureFormat::R8_SIGNED) == 75);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RG16_SIGNED) == 76);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RGB24_SIGNED) == 77);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RGBA32_SIGNED) == 78);
    static_assert(static_cast<int32_t>(texture::TextureFormat::R16_SIGNED) == 79);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RG32_SIGNED) == 80);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RGB48_SIGNED) == 81);
    static_assert(static_cast<int32_t>(texture::TextureFormat::RGBA64_SIGNED) == 82);
    EXPECT_EQ(static_cast<int32_t>(texture::TextureFormat::ASTC_HDR_4x4), 66);
    EXPECT_EQ(static_cast<int32_t>(texture::TextureFormat::RGBA64), 74);
    for (int i = 0; i < 8; ++i)
        EXPECT_EQ(static_cast<int32_t>(texture::TextureFormat::R8_SIGNED) + i, 75 + i);

    const Bytes r8{0x00, 0x7F, 0x80, 0xFF};
    auto decoded_r8 =
        texture::TextureDecoder::decode(texture::TextureFormat::R8_SIGNED, 4, 1, byte_view(r8), false);
    ASSERT_TRUE(decoded_r8) << decoded_r8.error().message;
    EXPECT_EQ(pixel_at(*decoded_r8, 0, 0), (std::array<uint8_t, 4>{128, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*decoded_r8, 1, 0), (std::array<uint8_t, 4>{255, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*decoded_r8, 2, 0), (std::array<uint8_t, 4>{0, 0, 0, 255}));
    EXPECT_EQ(pixel_at(*decoded_r8, 3, 0), (std::array<uint8_t, 4>{127, 0, 0, 255}));

    const Bytes rgba32{0x00, 0x7F, 0x80, 0xFF, 0x7F, 0x80, 0x00, 0x7F,
                       0x80, 0x00, 0x7F, 0x80};
    auto decoded_rgba32 = texture::TextureDecoder::decode(
        texture::TextureFormat::RGBA32_SIGNED, 3, 1, byte_view(rgba32), false);
    ASSERT_TRUE(decoded_rgba32) << decoded_rgba32.error().message;
    EXPECT_EQ(pixel_at(*decoded_rgba32, 0, 0), (std::array<uint8_t, 4>{128, 255, 0, 127}));
    EXPECT_EQ(pixel_at(*decoded_rgba32, 1, 0), (std::array<uint8_t, 4>{255, 0, 128, 255}));
    EXPECT_EQ(pixel_at(*decoded_rgba32, 2, 0), (std::array<uint8_t, 4>{0, 128, 255, 0}));

    Bytes r16;
    for (const uint16_t sample : {uint16_t{0x0000}, uint16_t{0x7FFF}, uint16_t{0x8000},
                                  uint16_t{0xFFFF}})
        put_le<uint16_t>(r16, sample);
    auto decoded_r16 = texture::TextureDecoder::decode(
        texture::TextureFormat::R16_SIGNED, 4, 1, byte_view(r16), false);
    ASSERT_TRUE(decoded_r16) << decoded_r16.error().message;
    const std::array<std::array<uint8_t, 4>, 4> r16_expected{{
        {128, 0, 0, 255},
        {255, 0, 0, 255},
        {0, 0, 0, 255},
        {127, 0, 0, 255},
    }};
    for (uint32_t x = 0; x < 4; ++x) EXPECT_EQ(pixel_at(*decoded_r16, x, 0), r16_expected[x]);

    Bytes rgba64;
    for (const uint16_t sample : {uint16_t{0x0000}, uint16_t{0x7FFF}, uint16_t{0x8000},
                                  uint16_t{0xFFFF}, uint16_t{0xFFFF}, uint16_t{0x8000},
                                  uint16_t{0x7FFF}, uint16_t{0x0000}})
        put_le<uint16_t>(rgba64, sample);
    auto decoded_rgba64 = texture::TextureDecoder::decode(
        texture::TextureFormat::RGBA64_SIGNED, 2, 1, byte_view(rgba64), false);
    ASSERT_TRUE(decoded_rgba64) << decoded_rgba64.error().message;
    EXPECT_EQ(pixel_at(*decoded_rgba64, 0, 0), (std::array<uint8_t, 4>{128, 255, 0, 127}));
    EXPECT_EQ(pixel_at(*decoded_rgba64, 1, 0), (std::array<uint8_t, 4>{127, 0, 255, 128}));
}

namespace {

Bytes switch_swizzle_rgba32(const Bytes& linear, uint32_t width, uint32_t height,
                            uint32_t exponent) {
    const size_t row = static_cast<size_t>(width) * 4;
    const size_t rows = height;
    const size_t block_height = size_t{1} << exponent;
    const size_t columns = (row + 63) / 64;
    const size_t blocks = (rows + 8 * block_height - 1) / (8 * block_height);
    Bytes out(columns * blocks * block_height * 512, 0);
    for (size_t y = 0; y < rows; ++y) {
        const size_t block = y / (8 * block_height);
        const size_t gob = (y / 8) % block_height;
        for (size_t x = 0; x < row; x += 16) {
            const size_t base = ((block * columns + x / 64) * block_height + gob) * 512;
            const size_t offset = (x & 32) * 8 + (y & 6) * 32 + (x & 16) * 2 + (y & 1) * 16;
            const size_t count = std::min<size_t>(16, row - x);
            std::copy_n(linear.begin() + static_cast<std::ptrdiff_t>(y * row + x), count,
                        out.begin() + static_cast<std::ptrdiff_t>(base + offset));
        }
    }
    return out;
}

Bytes make_texture2d_object_2020(const std::string& name, uint32_t width, uint32_t height,
                                 const Bytes& platform_blob, const Bytes& pixels) {
    Bytes out;
    append_aligned_string(out, name);
    append_zeros(out, 6); // v2017.3 skip5 + v2020.2 skip1
    pad_to(out, 4);
    put_le<int32_t>(out, static_cast<int32_t>(width));
    put_le<int32_t>(out, static_cast<int32_t>(height));
    put_le<uint32_t>(out, 0); // m_CompleteImageSize
    put_le<uint32_t>(out, 0); // v2020 skip
    put_le<int32_t>(out, 4);  // TextureFormat::RGBA32
    put_le<int32_t>(out, 1);  // mip count
    append_zeros(out, 4);     // v2.6, v2020, v2019.3 and v2018.2 flags
    put_le<uint32_t>(out, 0); // v2018.2 skip
    append_zeros(out, 8);
    append_zeros(out, 24);
    put_le<uint32_t>(out, 0); // v>=3 skip
    put_le<uint32_t>(out, 0); // v>=3.5 skip
    put_le<uint32_t>(out, static_cast<uint32_t>(platform_blob.size()));
    out.insert(out.end(), platform_blob.begin(), platform_blob.end());
    pad_to(out, 4);
    put_le<uint32_t>(out, static_cast<uint32_t>(pixels.size()));
    out.insert(out.end(), pixels.begin(), pixels.end());
    pad_to(out, 4);
    return out;
}

void append_packed_int(Bytes& out, uint32_t count, const Bytes& data, uint8_t bits) {
    put_le<uint32_t>(out, count);
    put_le<uint32_t>(out, static_cast<uint32_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    pad_to(out, 4);
    out.push_back(bits);
    pad_to(out, 4);
}

void append_packed_float(Bytes& out, uint32_t count, float range, float start, const Bytes& data,
                         uint8_t bits) {
    put_le<uint32_t>(out, count);
    put_le<float>(out, range);
    put_le<float>(out, start);
    put_le<uint32_t>(out, static_cast<uint32_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    pad_to(out, 4);
    out.push_back(bits);
    pad_to(out, 4);
}

Bytes make_compressed_mesh_object(const std::string& name) {
    Bytes out;
    append_aligned_string(out, name);
    put_le<uint32_t>(out, 0); // m_SubMeshes
    for (int i = 0; i < 4; ++i) put_le<uint32_t>(out, 0); // m_Shapes counts
    put_le<uint32_t>(out, 0); // m_BindPose
    put_le<uint32_t>(out, 0); // array(4)
    put_le<uint32_t>(out, 0); // skip(4)
    put_le<uint32_t>(out, 0); // v>=2019 array(24)
    put_le<uint32_t>(out, 0); // v>=2019 array(4)
    out.push_back(1);         // m_MeshCompression != 0
    append_zeros(out, 3);
    pad_to(out, 4);
    put_le<uint32_t>(out, 0); // m_IndexFormat (16-bit)
    put_le<uint32_t>(out, 0); // m_IndexBuffer
    pad_to(out, 4);
    put_le<uint32_t>(out, 3); // m_VertexCount
    put_le<uint32_t>(out, 0); // m_Channels
    put_le<uint32_t>(out, 0); // m_VertexBuffer
    pad_to(out, 4);
    // m_CompressedMesh for Unity 2020.3: vertices, uv, normals, tangents,
    // weights, normal/tangent signs, float colors, bone indices and triangles.
    const Bytes vertex_samples{1, 2, 3, 4, 5, 6, 7, 8, 9};
    append_packed_float(out, 9, 255.0f, 0.0f, vertex_samples, 8);
    append_packed_float(out, 0, 0.0f, 0.0f, {}, 0); // uv
    append_packed_float(out, 0, 0.0f, 0.0f, {}, 0); // normals
    append_packed_float(out, 0, 0.0f, 0.0f, {}, 0); // tangents
    append_packed_int(out, 0, {}, 0);               // weights
    append_packed_int(out, 0, {}, 0);               // normal signs
    append_packed_int(out, 0, {}, 0);               // tangent signs
    append_packed_float(out, 0, 0.0f, 0.0f, {}, 0); // float colors
    append_packed_int(out, 0, {}, 0);               // bone indices
    const Bytes triangle_samples{0, 1, 2};
    append_packed_int(out, 3, triangle_samples, 8);
    put_le<uint32_t>(out, 0); // uv_info
    return out;
}

} // namespace

TEST(TextureDecoderTest, SwitchPlatformBlobUnswizzlesRgba32Pixels) {
    constexpr uint32_t width = 16, height = 16;
    Bytes linear(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            linear[i] = static_cast<uint8_t>(x * 13 + y * 7 + 1);
            linear[i + 1] = static_cast<uint8_t>(x + y * 16);
            linear[i + 2] = static_cast<uint8_t>((x * 17 + y * 3) & 0xFF);
            linear[i + 3] = 255;
        }
    }
    const Bytes platform_blob{1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0};
    const Bytes swizzled = switch_swizzle_rgba32(linear, width, height, 0);
    const Bytes texture_object =
        make_texture2d_object_2020("SwitchTexture", width, height, platform_blob, swizzled);
    const Bytes file_bytes = build_serialized("2020.3.0f1", 38, {28, texture_object});
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(byte_vec(file_bytes)));
    ASSERT_TRUE(parsed) << parsed.error().message;
    auto file = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
    core::BufferPool pool(core::MemoryBudget(16u << 20));
    auto reader = unity::ObjectReader::open(file, 0, pool);
    ASSERT_TRUE(reader) << reader.error().message;
    auto object = unity::parse_object(std::move(*reader));
    ASSERT_TRUE(object) << object.error().message;
    ASSERT_TRUE(std::holds_alternative<unity::Texture2D>(object->value));
    const auto& texture_value = std::get<unity::Texture2D>(object->value);
    EXPECT_EQ(texture_value.target_platform, 38);
    EXPECT_EQ(texture_value.platform_blob, platform_blob);
    EXPECT_EQ(texture_value.format, 4);
    auto storage = texture::TextureDecoder::storage_size(texture_value);
    ASSERT_TRUE(storage) << storage.error().message;
    EXPECT_EQ(*storage, swizzled.size());

    unity::AssetDatabase db(core::MemoryBudget(16u << 20));
    auto decoded = texture::TextureDecoder::decode(texture_value, db, 1, false);
    ASSERT_TRUE(decoded) << decoded.error().message;
    EXPECT_EQ(decoded->width, width);
    EXPECT_EQ(decoded->height, height);
    EXPECT_EQ(decoded->rgba, linear);
    const Bytes linear_pixel(linear.begin() + 16, linear.begin() + 20);
    const Bytes swizzled_pixel(swizzled.begin() + 16, swizzled.begin() + 20);
    EXPECT_NE(swizzled_pixel, linear_pixel);
    EXPECT_EQ(Bytes(decoded->rgba.begin() + 16, decoded->rgba.begin() + 20), linear_pixel);
}

TEST(MeshDecoderTest, DecodesCompressedMeshVerticesAndTriangles) {
    const Bytes mesh_object = make_compressed_mesh_object("CompressedMesh");
    auto object = make_core_object("2020.3.0f1", 43, mesh_object);
    ASSERT_TRUE(object.has_value());
    ASSERT_TRUE(std::holds_alternative<unity::Mesh>(object->value));
    const auto& mesh_value = std::get<unity::Mesh>(object->value);
    EXPECT_EQ(mesh_value.compressed_mesh.vertices.num_items, 9u);
    EXPECT_EQ(mesh_value.compressed_mesh.triangles.num_items, 3u);
    auto decoded = mesh::MeshDecoder::decode(*object);
    ASSERT_TRUE(decoded) << decoded.error().message;
    ASSERT_EQ(decoded->positions.size(), 3u);
    EXPECT_EQ(decoded->positions[0], (mesh::Vec3{-1, 2, 3}));
    EXPECT_EQ(decoded->positions[1], (mesh::Vec3{-4, 5, 6}));
    EXPECT_EQ(decoded->positions[2], (mesh::Vec3{-7, 8, 9}));
    ASSERT_EQ(decoded->primitives.size(), 1u);
    EXPECT_EQ(decoded->primitives[0].indices, (std::vector<uint32_t>{0, 2, 1}));
    EXPECT_EQ(decoded->name, "CompressedMesh");
}

TEST(ShaderInspectorTest, InspectsPlayerSubprogramsAndSkipsParameterBlobs) {
    Bytes program_bytes;
    put_le<uint32_t>(program_bytes, 202101010u);
    put_le<uint32_t>(program_bytes, 0u);
    append_zeros(program_bytes, 16);
    put_le<uint32_t>(program_bytes, 0u); // keyword count
    const std::string body = "compiled player vertex shader";
    put_le<uint32_t>(program_bytes, static_cast<uint32_t>(body.size()));
    program_bytes.insert(program_bytes.end(), body.begin(), body.end());

    Bytes segment0;
    put_le<uint32_t>(segment0, 2u);
    put_le<uint32_t>(segment0, 0u); // parameter blob entry (skipped)
    put_le<uint32_t>(segment0, 0u);
    put_le<uint32_t>(segment0, 0u);
    put_le<uint32_t>(segment0, 0u); // player program entry in segment 1
    put_le<uint32_t>(segment0, static_cast<uint32_t>(program_bytes.size()));
    put_le<uint32_t>(segment0, 1u);

    auto compress_lz4 = [](const Bytes& input) {
        auto encoded =
            compression::compress(compression::CompressionType::LZ4, byte_view(input));
        if (!encoded) {
            ADD_FAILURE() << encoded.error().message;
            return Bytes{};
        }
        Bytes out(encoded->size());
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = std::to_integer<uint8_t>((*encoded)[i]);
        return out;
    };
    const Bytes compressed0 = compress_lz4(segment0);
    const Bytes compressed1 = compress_lz4(program_bytes);
    ASSERT_FALSE(compressed0.empty());
    ASSERT_FALSE(compressed1.empty());
    Bytes blob = compressed0;
    blob.insert(blob.end(), compressed1.begin(), compressed1.end());

    unity::Shader shader;
    shader.name = "PlayerShader";
    shader.segmented = true;
    shader.platforms = {1};
    shader.offsets = {{0u, static_cast<uint32_t>(compressed0.size())}};
    shader.compressed_lengths = {
        {static_cast<uint32_t>(compressed0.size()), static_cast<uint32_t>(compressed1.size())}};
    shader.decompressed_lengths = {
        {static_cast<uint32_t>(segment0.size()), static_cast<uint32_t>(program_bytes.size())}};
    shader.compressed_blob = byte_view(blob);
    unity::ShaderPass pass;
    pass.name = "Pass0";
    unity::SerializedProgram program;
    program.stage = "progVertex";
    program.player_sub_programs = {{{1u, 9, 0}}};
    program.parameter_blob_indices = {{0u}};
    pass.programs.push_back(std::move(program));
    shader.passes.push_back(std::move(pass));

    auto info = shader::ShaderInspector::inspect(shader);
    ASSERT_TRUE(info) << info.error().message;
    ASSERT_EQ(info->at("passes").size(), 1u);
    const auto& pass_json = info->at("passes").at(0);
    ASSERT_EQ(pass_json.at("programs").size(), 1u);
    const auto& player = pass_json.at("programs").at(0);
    EXPECT_EQ(player.at("stage"), "progVertex");
    EXPECT_EQ(player.at("player"), true);
    EXPECT_EQ(player.at("blob_index"), 1);
    EXPECT_EQ(player.at("gpu_type"), 9);
    EXPECT_EQ(player.at("hardware_tier"), 0);
    ASSERT_EQ(info->at("subprograms").size(), 1u);
    const auto& subprogram = info->at("subprograms").at(0);
    EXPECT_EQ(subprogram.at("index"), 1);
    EXPECT_EQ(subprogram.at("platform_index"), 0);
    EXPECT_EQ(subprogram.at("platform"), 1);
    EXPECT_EQ(subprogram.at("segment"), 1);
    EXPECT_EQ(subprogram.at("format"), "text");
    EXPECT_EQ(subprogram.at("text"), body);
}

TEST(AudioDecoderTest, ExtractsPcm8Fsb5SampleAsUnsignedWav) {
    Bytes fsb;
    fsb.insert(fsb.end(), {'F', 'S', 'B', '5'});
    put_le<uint32_t>(fsb, 1); // version
    put_le<uint32_t>(fsb, 1); // sample count
    put_le<uint32_t>(fsb, 8); // header table size
    put_le<uint32_t>(fsb, 0); // name table size
    put_le<uint32_t>(fsb, 4); // data size
    put_le<uint32_t>(fsb, 1); // codec PCM8
    append_zeros(fsb, 32);    // version 1 padding
    const uint64_t word =
        (uint64_t{4} << 34) | (uint64_t{8} << 1); // 4 frames, 44100 Hz, mono
    put_le<uint64_t>(fsb, word);
    const std::array<uint8_t, 4> signed_samples{0x00, 0x7F, 0x80, 0xFF};
    fsb.insert(fsb.end(), signed_samples.begin(), signed_samples.end());

    auto parsed = audio::AudioDecoder::parse_fsb5(byte_view(fsb));
    ASSERT_TRUE(parsed) << parsed.error().message;
    ASSERT_EQ(parsed->size(), 1u);
    const auto& sample = (*parsed)[0];
    EXPECT_EQ(sample.codec, audio::Codec::PCM8);
    EXPECT_EQ(sample.channels, 1u);
    EXPECT_EQ(sample.frequency, 44100u);
    EXPECT_EQ(sample.frames, 4u);
    ASSERT_EQ(sample.data.size(), 4u);
    EXPECT_EQ(std::memcmp(sample.data.data(), signed_samples.data(), 4), 0);

    auto wav = audio::AudioDecoder::extract(sample);
    ASSERT_TRUE(wav) << wav.error().message;
    ASSERT_EQ(wav->size(), 48u);
    const auto* p = wav->data();
    EXPECT_EQ(std::memcmp(p, "RIFF", 4), 0);
    EXPECT_EQ(io::read_le<uint16_t>(p + 20), 1u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 22), 1u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 24), 44100u);
    EXPECT_EQ(io::read_le<uint16_t>(p + 34), 8u);
    EXPECT_EQ(io::read_le<uint32_t>(p + 40), 4u);
    const Bytes expected{0x80, 0xFF, 0x00, 0x7F};
    EXPECT_EQ(Bytes(p + 44, p + 48), expected);
}

TEST(MeshDecoderTest, TreeMeshIgnoresNestedMeshLodInfoSubMeshes) {
    // Build a minimal Unity 6000.3.27f2 Mesh raw object whose TypeTree includes
    // a trailing m_MeshLodInfo (level 1) with a nested m_SubMeshes (level 2).
    Bytes obj;
    append_aligned_string(obj, "LodMesh6000");
    // m_SubMeshes: 1 SubMesh (48 bytes in 2017.3+)
    put_le<uint32_t>(obj, 1u);
    put_le<uint32_t>(obj, 0u);  // firstByte
    put_le<uint32_t>(obj, 3u);  // indexCount
    put_le<uint32_t>(obj, 0u);  // topology (Triangles)
    put_le<uint32_t>(obj, 0u);  // baseVertex
    put_le<uint32_t>(obj, 0u);  // firstVertex
    put_le<uint32_t>(obj, 3u);  // vertexCount
    append_zeros(obj, 24);      // localAABB
    // m_IndexFormat = 0 (16-bit)
    put_le<uint32_t>(obj, 0u);
    // m_IndexBuffer: 3 uint16 indices (0, 1, 2) + 2 bytes align
    put_le<uint32_t>(obj, 6u);
    put_le<uint16_t>(obj, 0u);
    put_le<uint16_t>(obj, 1u);
    put_le<uint16_t>(obj, 2u);
    append_zeros(obj, 2);
    // m_VertexData: m_VertexCount = 3, 1 channel (Position, stream 0, off 0, fmt Float32, dim 3)
    put_le<uint32_t>(obj, 3u);
    put_le<uint32_t>(obj, 1u);
    obj.push_back(0u);
    obj.push_back(0u);
    obj.push_back(0u);
    obj.push_back(3u);
    // m_DataSize: 3 * 12 = 36 bytes of positions
    put_le<uint32_t>(obj, 36u);
    for (float f : {0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f}) {
        put_le<float>(obj, f);
    }
    // m_MeshLodInfo (level 1) -> nested m_SubMeshes (level 2): 1 entry with 1 dummy uint32 (8 bytes total)
    put_le<uint32_t>(obj, 1u);
    put_le<uint32_t>(obj, 0u);

    auto file_bytes = build_serialized("6000.3.27f2", 5, {43, obj});
    auto parsed = unity::SerializedFile::parse(unity::ResourceFile::memory(byte_vec(file_bytes)));
    ASSERT_TRUE(parsed) << parsed.error().message;
    // Attach a TypeTree matching Unity 6000.2+ layout (m_SubMeshes at level 1 and nested at level 2).
    auto node = [](const char* type, const char* name, int32_t size, uint32_t level, uint32_t meta = 0) {
        unity::TypeTreeNode n;
        n.type = type;
        n.name = name;
        n.byte_size = size;
        n.level = level;
        n.meta_flag = meta;
        return n;
    };
    unity::TypeTree tree;
    tree.nodes = {
        node("Mesh", "Base", -1, 0),
        node("string", "m_Name", -1, 1),
        node("Array", "Array", -1, 2, 0x4000),
        node("int", "size", 4, 3),
        node("char", "data", 1, 3),
        node("vector", "m_SubMeshes", -1, 1),
        node("Array", "Array", -1, 2),
        node("int", "size", 4, 3),
        node("SubMesh", "data", 48, 3),
        node("unsigned int", "firstByte", 4, 4),
        node("unsigned int", "indexCount", 4, 4),
        node("int", "topology", 4, 4),
        node("unsigned int", "baseVertex", 4, 4),
        node("unsigned int", "firstVertex", 4, 4),
        node("unsigned int", "vertexCount", 4, 4),
        node("AABB", "localAABB", 24, 4),
        node("Vector3f", "m_Center", 12, 5),
        node("float", "x", 4, 6), node("float", "y", 4, 6), node("float", "z", 4, 6),
        node("Vector3f", "m_Extent", 12, 5),
        node("float", "x", 4, 6), node("float", "y", 4, 6), node("float", "z", 4, 6),
        node("int", "m_IndexFormat", 4, 1),
        node("vector", "m_IndexBuffer", -1, 1, 0x4000),
        node("Array", "Array", -1, 2, 0x4000),
        node("int", "size", 4, 3),
        node("UInt8", "data", 1, 3),
        node("VertexData", "m_VertexData", -1, 1),
        node("unsigned int", "m_VertexCount", 4, 2),
        node("vector", "m_Channels", -1, 2),
        node("Array", "Array", -1, 3),
        node("int", "size", 4, 4),
        node("ChannelInfo", "data", 4, 4),
        node("UInt8", "stream", 1, 5), node("UInt8", "offset", 1, 5),
        node("UInt8", "format", 1, 5), node("UInt8", "dimension", 1, 5),
        node("TypelessData", "m_DataSize", -1, 2, 0x4000),
        node("int", "size", 4, 3),
        node("UInt8", "data", 1, 3),
        node("MeshLodInfo", "m_MeshLodInfo", -1, 1),
        node("vector", "m_SubMeshes", -1, 2),
        node("Array", "Array", -1, 3),
        node("int", "size", 4, 4),
        node("unsigned int", "data", 4, 4),
    };
    parsed->types[0].tree = std::move(tree);
    parsed->enable_type_tree = true;

    auto file = std::make_shared<const unity::SerializedFile>(std::move(*parsed));
    core::BufferPool pool(core::MemoryBudget(16u << 20));
    auto reader = unity::ObjectReader::open(file, 0, pool);
    ASSERT_TRUE(reader) << reader.error().message;
    auto object = unity::parse_object(std::move(*reader));
    ASSERT_TRUE(object) << object.error().message;
    const auto& m = std::get<unity::Mesh>(object->value);
    EXPECT_EQ(m.name, "LodMesh6000");
    EXPECT_EQ(m.sub_mesh_count, 1u);
    EXPECT_EQ(m.sub_meshes.size(), 52u); // 4-byte count + 48-byte SubMesh (NOT 8-byte LOD entry)

    auto decoded = mesh::MeshDecoder::decode(*object);
    ASSERT_TRUE(decoded) << decoded.error().message;
    EXPECT_EQ(decoded->positions.size(), 3u);
    ASSERT_EQ(decoded->primitives.size(), 1u);
    EXPECT_EQ(decoded->primitives[0].indices.size(), 3u);

    auto obj_out = mesh::MeshExporter::obj(*decoded);
    ASSERT_TRUE(obj_out) << obj_out.error().message;
    EXPECT_NE(obj_out->find("f "), std::string::npos);

    auto glb_out = mesh::MeshExporter::glb(*decoded);
    ASSERT_TRUE(glb_out) << glb_out.error().message;
    ASSERT_GE(glb_out->size(), 12u);
    EXPECT_EQ(std::memcmp(glb_out->data(), "glTF", 4), 0);
}

} // namespace
