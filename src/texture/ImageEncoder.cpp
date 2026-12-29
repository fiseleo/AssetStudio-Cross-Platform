#include "ImageEncoder.hpp"
#include "TextureDecoder.hpp"
#include "unity/Parse.hpp"
#include "SimdTextureOps.hpp"
#include <libdeflate.h>
namespace assetstudio::texture {
using namespace unity::detail;
namespace {
void validate(const DecodedImage &d) {
    require(take(TextureDecoder::level_size(TextureFormat::RGBA32, d.width, d.height)) == d.rgba.size(),
            "Invalid RGBA buffer");
}
void chunk(EncodedImage &out, const char *tag, std::span<const uint8_t> data) {
    auto n = out.size();
    out.resize(n + data.size() + 12);
    auto p = out.data() + n;
    io::write_be(p, uint32_t(data.size()));
    std::memcpy(p + 4, tag, 4);
    if (!data.empty())
        std::memcpy(p + 8, data.data(), data.size());
    io::write_be(p + 8 + data.size(), libdeflate_crc32(0, p + 4, data.size() + 4));
}
int paeth(int a, int b, int c) {
    int x = std::abs(b - c), y = std::abs(a - c), z = std::abs(a + b - 2 * c);
    return x <= y && x <= z ? a : y <= z ? b : c;
}
EncodedImage raster(const DecodedImage &d, bool bmp) {
    validate(d);
    size_t header = bmp ? 122 : 18;
    EncodedImage out(header + d.rgba.size());
    auto p = out.data();
    if (bmp) {
        require(d.width <= INT32_MAX && d.height <= INT32_MAX, "BMP dimensions");
        p[0] = 'B';
        p[1] = 'M';
        io::write_le(p + 2, uint32_t(out.size()));
        p[10] = 122;
        p[14] = 108;
        io::write_le(p + 18, d.width);
        io::write_le(p + 22, -int32_t(d.height));
        p[26] = 1;
        p[28] = 32;
        p[30] = 3;
        io::write_le(p + 34, uint32_t(d.rgba.size()));
        p[56] = p[59] = p[62] = p[69] = 255;
        io::write_le(p + 70, 0x73524742u);
    } else {
        require(d.width <= 65535 && d.height <= 65535, "TGA dimensions");
        p[2] = 2;
        io::write_le(p + 12, uint16_t(d.width));
        io::write_le(p + 14, uint16_t(d.height));
        p[16] = 32;
        p[17] = 40;
    }
    std::memcpy(p + header, d.rgba.data(), d.rgba.size());
    take(swizzle(Pixels(out).subspan(header), PixelOrder::RGBA, PixelOrder::BGRA));
    return out;
}
} // namespace
Result<EncodedImage> ImageEncoder::png(const DecodedImage &d, ExportPreset preset) {
    return checked([&] {
        validate(d);
        size_t row = d.width * 4;
        EncodedImage scan(d.rgba.size() + d.height);
        for (size_t y = 0; y < d.height; y++) {
            auto dst = scan.data() + y * (row + 1);
            auto src = d.rgba.data() + y * row;
            if (preset == ExportPreset::Fast) {
                *dst = 0;
                std::memcpy(dst + 1, src, row);
                continue;
            }
            *dst = preset == ExportPreset::Small ? 4 : y ? 2 : 1;
            for (size_t i = 0; i < row; i++) {
                int a = i >= 4 ? src[i - 4] : 0, b = y ? (src - row)[i] : 0,
                    c = y && i >= 4 ? (src - row)[i - 4] : 0;
                dst[i + 1] = uint8_t(src[i] - (*dst == 4 ? paeth(a, b, c) : y ? b : a));
            }
        }
        auto free = &libdeflate_free_compressor;
        std::unique_ptr<libdeflate_compressor, decltype(free)> z(
            libdeflate_alloc_compressor(preset == ExportPreset::Fast    ? 1
                                        : preset == ExportPreset::Small ? 12
                                                                        : 6),
            free);
        require(bool(z), "Cannot allocate PNG compressor", ErrorCode::LimitExceeded);
        EncodedImage data(libdeflate_zlib_compress_bound(z.get(), scan.size()));
        auto n = libdeflate_zlib_compress(z.get(), scan.data(), scan.size(), data.data(), data.size());
        require(n > 0, "PNG compression failed", ErrorCode::CompressionError);
        z.reset();
        EncodedImage{}.swap(scan);
        EncodedImage out{137, 80, 78, 71, 13, 10, 26, 10};
        out.reserve(n + 57);
        uint8_t header[13]{};
        io::write_be(header, d.width);
        io::write_be(header + 4, d.height);
        header[8] = 8;
        header[9] = 6;
        chunk(out, "IHDR", header);
        chunk(out, "IDAT", {data.data(), n});
        chunk(out, "IEND", {});
        return out;
    });
}
Result<EncodedImage> ImageEncoder::bmp(const DecodedImage &d) {
    return checked([&] { return raster(d, true); });
}
Result<EncodedImage> ImageEncoder::tga(const DecodedImage &d) {
    return checked([&] { return raster(d, false); });
}
Result<EncodedImage> ImageEncoder::dds_header(TextureFormat f, uint32_t w, uint32_t h, uint32_t m) {
    return checked([&] {
        using enum TextureFormat;
        auto n = take(TextureDecoder::level_size(f, w, h));
        require(m && m <= unsigned(std::bit_width(std::max(w, h))), "Invalid DDS mip count");
        EncodedImage out(f == BC7 ? 148 : 128);
        auto p = out.data();
        std::memcpy(p, "DDS ", 4);
        p[4] = 124;
        bool rgb = f == RGBA32 || f == BGRA32;
        io::write_le(p + 8, 0x1007u | (rgb ? 8u : 0x80000u) | (m > 1 ? 0x20000u : 0u));
        io::write_le(p + 12, h);
        io::write_le(p + 16, w);
        io::write_le(p + 20, rgb ? w * 4 : uint32_t(n));
        io::write_le(p + 28, m);
        p[76] = 32;
        p[80] = rgb ? 65 : 4;
        if (rgb) {
            p[88] = 32;
            p[f == RGBA32 ? 92 : 94] = p[97] = p[f == RGBA32 ? 102 : 100] = p[107] = 255;
        } else {
            auto tag = f == DXT1   ? "DXT1"
                       : f == DXT5 ? "DXT5"
                       : f == BC4  ? "ATI1"
                       : f == BC5  ? "ATI2"
                       : f == BC7  ? "DX10"
                                   : nullptr;
            require(tag, "Unsupported DDS layout", ErrorCode::NotSupported);
            std::memcpy(p + 84, tag, 4);
            if (f == BC7) {
                p[128] = 98;
                p[132] = 3;
                p[140] = 1;
            }
        }
        io::write_le(p + 108, m > 1 ? 0x401008u : 0x1000u);
        return out;
    });
}
Result<EncodedImage> ImageEncoder::dds(TextureFormat f, uint32_t w, uint32_t h, Bytes b, uint32_t m) {
    return checked([&] {
        auto out = take(dds_header(f, w, h, m));
        size_t n = 0;
        for (unsigned i = 0; i < m; i++)
            n += take(TextureDecoder::level_size(f, std::max(1u, w >> i), std::max(1u, h >> i)));
        range(0, n, b.size());
        auto p = reinterpret_cast<const uint8_t *>(b.data());
        out.insert(out.end(), p, p + n);
        return out;
    });
}
} // namespace assetstudio::texture
