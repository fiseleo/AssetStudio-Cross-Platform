#include "TextureDecoder.hpp"
#include "SimdTextureOps.hpp"
#include "core/Half.hpp"
#include "unity/Parse.hpp"
#include "blocks/astc.h"
#include "blocks/bcn.h"
#include "blocks/etc.h"
namespace assetstudio::texture {
using namespace unity::detail;
using enum TextureFormat;
namespace {
struct Layout {
    unsigned edge = 1, bytes = 0;
};
Layout layout(TextureFormat f) {
    switch (f) {
    case Alpha8:
    case R8_SIGNED:
    case R8:
        return {1, 1};
    case RHalf:
    case R16_SIGNED:
    case R16:
    case RG16_SIGNED:
    case RG16:
    case RGB565:
    case RGBA4444:
    case ARGB4444:
        return {1, 2};
    case RGB24_SIGNED:
    case RGB24:
    case BGR24:
        return {1, 3};
    case RGBA32_SIGNED:
    case RGBA32:
    case BGRA32:
    case ARGB32:
    case RFloat:
    case RGB9e5Float:
    case RGHalf:
    case RG32_SIGNED:
    case RG32:
        return {1, 4};
    case RGB48_SIGNED:
    case RGB48:
        return {1, 6};
    case RGFloat:
    case RGBAHalf:
    case RGBA64_SIGNED:
    case RGBA64:
        return {1, 8};
    case RGBFloat:
        return {1, 12};
    case ARGBFloat:
    case RGBAFloat:
        return {1, 16};
    case DXT1:
    case BC4:
    case ETC_RGB4:
    case ETC2_RGB:
    case ETC2_RGBA1:
        return {4, 8};
    case DXT5:
    case BC5:
    case BC6H:
    case BC6H_SF16:
    case BC7:
    case ETC2_RGBA8:
        return {4, 16};
    default:
        constexpr unsigned edges[]{4, 5, 6, 8, 10, 12};
        int id = int(f);
        if (id >= 48 && id <= 59)
            return {edges[(id - 48) % 6], 16};
        if (id >= 66 && id <= 71)
            return {edges[id - 66], 16};
        throw Error{ErrorCode::NotSupported, "Unsupported texture format " + std::to_string(id)};
    }
}
using Color = std::array<uint8_t, 4>;
Color rgb565(uint16_t v) {
    unsigned r = v >> 11, g = (v >> 5) & 63, b = v & 31;
    return {uint8_t(r << 3 | r >> 2), uint8_t(g << 2 | g >> 4), uint8_t(b << 3 | b >> 2), 255};
}
void bc_channel(const uint8_t *p, Color *out, unsigned channel) {
    unsigned a = p[0], b = p[1], n = a > b ? 7 : 5;
    unsigned t[8]{a, b, 0, 0, 0, 0, 0, 255};
    for (unsigned i = 1; i < n; i++)
        t[i + 1] = ((n - i) * a + i * b) / n;
    auto bits = io::read_le<uint64_t>(p) >> 16;
    for (unsigned i = 0; i < 16; i++, bits >>= 3)
        out[i][channel] = uint8_t(t[bits & 7]);
}
void bc(TextureFormat f, const uint8_t *p, Color *out) {
    if (f == BC4 || f == BC5) {
        std::fill_n(out, 16, Color{0, 0, 0, 255});
        bc_channel(p, out, 0);
        if (f == BC5)
            bc_channel(p + 8, out, 1);
        return;
    }
    auto c = p + (f == DXT5 ? 8 : 0);
    auto a = io::read_le<uint16_t>(c), b = io::read_le<uint16_t>(c + 2);
    Color t[]{rgb565(a), rgb565(b), {}, {}};
    for (unsigned j = 0; j < 4; j++) {
        unsigned x = t[0][j], y = t[1][j];
        if (a > b || f == DXT5) {
            t[2][j] = uint8_t((2 * x + y) / 3);
            t[3][j] = uint8_t((x + 2 * y) / 3);
        } else
            t[2][j] = uint8_t((x + y) / 2);
    }
    auto bits = io::read_le<uint32_t>(c + 4);
    for (unsigned i = 0; i < 16; i++, bits >>= 2)
        out[i] = t[bits & 3];
    if (f == DXT5)
        bc_channel(p, out, 3);
}
void blocks(TextureFormat f, const uint8_t *p, DecodedImage &d, Layout l) {
    Color rgba[144];
    uint32_t buf[144];
    auto n = l.edge;
    for (unsigned y = 0; y < d.height; y += n)
        for (unsigned x = 0; x < d.width; x += n, p += l.bytes) {
            bool bgra = true;
            switch (f) {
            case DXT1:
            case DXT5:
            case BC4:
            case BC5:
                bc(f, p, rgba);
                bgra = false;
                break;
            case BC6H:
            case BC6H_SF16:
                decode_bc6h(p, 4, 4, f == BC6H_SF16, buf);
                std::memcpy(rgba, buf, 64);
                bgra = false;
                break;
            case BC7:
                decode_bc7(p, 4, 4, buf);
                break;
            case ETC_RGB4:
                decode_etc1(p, 4, 4, buf);
                break;
            case ETC2_RGB:
                decode_etc2(p, 4, 4, buf);
                break;
            case ETC2_RGBA1:
                decode_etc2a1(p, 4, 4, buf);
                break;
            case ETC2_RGBA8:
                decode_etc2a8(p, 4, 4, buf);
                break;
            default:
                require(decode_astc(p, n, n, int(n), int(n), buf) != 0, "Invalid ASTC block");
            }
            if (bgra) {
                std::memcpy(rgba, buf, n * n * 4);
                for (unsigned i = 0; i < n * n; i++)
                    std::swap(rgba[i][0], rgba[i][2]);
            }
            for (unsigned row = 0; row < std::min(n, d.height - y); row++)
                std::memcpy(d.rgba.data() + ((y + row) * d.width + x) * 4, rgba + row * n,
                            4 * std::min(n, d.width - x));
        }
}
uint8_t normalized(float f) {
    return !(f > 0) ? 0 : f >= 1 ? 255 : uint8_t(f * 255 + 0.5f);
}
using FloatColor = std::array<float, 4>;
FloatColor float_pixel(TextureFormat f, const uint8_t *p, unsigned bytes) {
    FloatColor c{0, 0, 0, 1};
    if (f == RGB9e5Float) {
        auto v = io::read_le<uint32_t>(p);
        float scale = std::ldexp(1.0f, int(v >> 27) - 24);
        for (unsigned i = 0; i < 3; ++i)
            c[i] = float((v >> (9 * i)) & 511) * scale;
    } else if (f == RHalf || f == RGHalf || f == RGBAHalf) {
        for (unsigned i = 0; i < bytes / 2; ++i)
            c[i] = half_to_float(io::read_le<uint16_t>(p + i * 2));
    } else {
        for (unsigned i = 0; i < bytes / 4; ++i)
            c[f == ARGBFloat ? (i + 3) % 4 : i] = io::read_le<float>(p + i * 4);
    }
    return c;
}
Color pixel(TextureFormat f, const uint8_t *p, unsigned bytes) {
    Color c{0, 0, 0, 255};
    if (f >= R8_SIGNED && f <= RGBA64_SIGNED) {
        // Bias the sign bit of the most significant byte (little-endian samples).
        unsigned stride = f >= R16_SIGNED ? 2 : 1;
        for (unsigned i = 0; i < bytes / stride; ++i)
            c[i] = p[(i + 1) * stride - 1] ^ 0x80;
        return c;
    }
    switch (f) {
    case Alpha8:
        return {255, 255, 255, *p};
    case RGB24:
        return {p[0], p[1], p[2], 255};
    case BGR24:
        return {p[2], p[1], p[0], 255};
    case R8:
        return {*p, 0, 0, 255};
    case RG16:
        return {*p, p[1], 0, 255};
    case RGB565:
        return rgb565(io::read_le<uint16_t>(p));
    case ARGB4444:
    case RGBA4444: {
        unsigned v = io::read_le<uint16_t>(p);
        for (unsigned i = 0; i < 4; i++)
            c[(i + (f == ARGB4444 ? 3 : 0)) % 4] = uint8_t(((v >> (12 - 4 * i)) & 15) * 17);
        break;
    }
    case RFloat:
    case RGFloat:
    case RGBFloat:
    case ARGBFloat:
    case RGBAFloat:
    case RGB9e5Float:
    case RHalf:
    case RGHalf:
    case RGBAHalf: {
        auto values = float_pixel(f, p, bytes);
        std::transform(values.begin(), values.end(), c.begin(), normalized);
        break;
    }
    default:
        for (unsigned i = 0; i < bytes / 2; i++)
            c[i] = uint8_t((io::read_le<uint16_t>(p + i * 2) + 128) / 257);
    }
    return c;
}
// Tegra block-linear layout. Each GOB contains eight 64-byte rows.
struct SwitchLayout {
    size_t row, rows, columns, height, padded;

    io::ByteBuffer linearize(Bytes data) const {
        require(data.size() >= padded, "Truncated Switch mip");
        io::ByteBuffer out(row * rows);
        // Visit only the 16-byte sectors that survive cropping.
        for (size_t y = 0; y < rows; ++y) {
            auto block = y / (8 * height);
            auto gob = (y / 8) % height;
            for (size_t x = 0; x < row; x += 16) {
                auto base = ((block * columns + x / 64) * height + gob) * 512;
                auto offset = (x & 32) * 8 + (y & 6) * 32 + (x & 16) * 2 + (y & 1) * 16;
                std::memcpy(out.data() + y * row + x, data.data() + base + offset,
                            std::min<size_t>(16, row - x));
            }
        }
        return out;
    }
};
SwitchLayout switch_layout(const unity::Texture2D &t, TextureFormat &f) {
    require(t.platform_blob.size() >= 12, "Truncated Switch platform blob");
    auto exponent = io::read_le<uint32_t>(t.platform_blob.data() + 8);
    require(exponent <= 8, "Invalid Switch block height");
    if (f == RGB24)
        f = RGBA32;
    else if (f == BGR24)
        f = BGRA32;
    auto w = uint32_t(t.width), h = uint32_t(t.height);
    auto size = take(TextureDecoder::level_size(f, w, h));
    auto edge = layout(f).edge;
    size_t rows = (h + edge - 1) / edge, row = size / rows;
    size_t height = 1u << exponent, columns = (row + 63) / 64;
    auto blocks = (rows + 8 * height - 1) / (8 * height);
    uint64_t padded = uint64_t(columns) * blocks * height * 512;
    require(padded <= 1u << 30, "Switch mip too large", ErrorCode::LimitExceeded);
    return {row, rows, columns, height, size_t(padded)};
}
} // namespace
Result<size_t> TextureDecoder::storage_size(const unity::Texture2D &t) {
    return checked([&] {
        auto f = t.graphics_format ? graphics_format_to_texture_format(t.format) : TextureFormat(t.format);
        if (t.target_platform == 38 && !t.platform_blob.empty())
            return switch_layout(t, f).padded;
        return take(level_size(f, uint32_t(t.width), uint32_t(t.height)));
    });
}
Result<size_t> TextureDecoder::level_size(TextureFormat f, uint32_t w, uint32_t h) {
    return checked([&] {
        require(w && h && uint64_t(w) * h <= 1u << 26, "Invalid texture dimensions",
                ErrorCode::LimitExceeded);
        auto [n, b] = layout(f);
        return size_t((w + n - 1) / n) * ((h + n - 1) / n) * b;
    });
}
Result<DecodedFloatImage> TextureDecoder::decode_hdr(TextureFormat f, uint32_t w, uint32_t h,
                                                     Bytes data, bool flip) {
    return checked([&] {
        bool compressed = f == BC6H || f == BC6H_SF16;
        require(compressed || f == RHalf || f == RGHalf || f == RGBAHalf || f == RFloat ||
                    f == RGFloat || f == RGBFloat || f == RGBAFloat || f == ARGBFloat || f == RGB9e5Float,
                "Unsupported HDR texture format", ErrorCode::NotSupported);
        range(0, take(level_size(f, w, h)), data.size());
        size_t row = size_t(w) * 4;
        DecodedFloatImage d{w, h, std::vector<float>(row * h)};
        auto p = reinterpret_cast<const uint8_t *>(data.data());
        if (compressed) {
            require(decode_bc6h_float(p, w, h, f == BC6H_SF16, d.rgba.data()) != 0,
                    "Invalid BC6H texture");
        } else {
            auto bytes = layout(f).bytes;
            for (size_t i = 0; i < d.rgba.size(); i += 4, p += bytes)
                std::copy_n(float_pixel(f, p, bytes).data(), 4, d.rgba.data() + i);
        }
        if (flip)
            for (size_t y = 0; y < h / 2; ++y) {
                auto top = d.rgba.data() + y * row;
                std::swap_ranges(top, top + row, d.rgba.data() + (h - 1 - y) * row);
            }
        return d;
    });
}
Result<DecodedImage> TextureDecoder::decode(TextureFormat f, uint32_t w, uint32_t h, Bytes data,
                                            bool flip) {
    return checked([&] {
        range(0, take(level_size(f, w, h)), data.size());
        DecodedImage d{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
        auto p = reinterpret_cast<const uint8_t *>(data.data());
        auto l = layout(f);
        if (l.edge > 1)
            blocks(f, p, d, l);
        else if (f == RGBA32 || f == ARGB32 || f == BGRA32) {
            std::memcpy(d.rgba.data(), p, d.rgba.size());
            take(swizzle(d.rgba,
                         f == ARGB32   ? PixelOrder::ARGB
                         : f == BGRA32 ? PixelOrder::BGRA
                                       : PixelOrder::RGBA,
                         PixelOrder::RGBA));
        } else
            for (size_t i = 0; i < d.rgba.size(); i += 4, p += l.bytes)
                std::memcpy(d.rgba.data() + i, pixel(f, p, l.bytes).data(), 4);
        if (flip)
            take(flip_vertical(d.rgba, w, h));
        return d;
    });
}
Result<DecodedImage> TextureDecoder::decode(const unity::Texture2D &t, const unity::AssetDatabase &db,
                                            uint64_t id, bool flip) {
    return checked([&] {
        require(t.width > 0 && t.height > 0, "Invalid texture dimensions");
        auto w = uint32_t(t.width), h = uint32_t(t.height);
        auto f = t.graphics_format ? graphics_format_to_texture_format(t.format) : TextureFormat(t.format);
        SwitchLayout sw{};
        if (t.target_platform == 38 && !t.platform_blob.empty())
            sw = switch_layout(t, f);
        auto n = sw.padded ? sw.padded : take(level_size(f, w, h));
        io::ByteBuffer bytes;
        auto data = t.image_data;
        if (data.empty()) {
            require(!sw.padded || t.stream.size >= n, "Truncated Switch texture stream");
            bytes = take(take(db.stream(id, t.stream)).read_range(0, n));
            data = bytes;
        }
        if (sw.padded) {
            bytes = sw.linearize(data);
            data = bytes;
        }
        return take(decode(f, w, h, data, flip));
    });
}
} // namespace assetstudio::texture
