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
    case R8:
        return {1, 1};
    case RHalf:
    case R16:
    case R16_Alt:
    case RG16:
    case RGB565:
    case RGBA4444:
    case ARGB4444:
        return {1, 2};
    case RGB24:
    case BGR24:
        return {1, 3};
    case RGBA32:
    case BGRA32:
    case ARGB32:
    case RFloat:
    case RGHalf:
    case RG32:
        return {1, 4};
    case RGB48:
        return {1, 6};
    case RGFloat:
    case RGBAHalf:
    case RGBA64:
        return {1, 8};
    case RGBFloat:
        return {1, 12};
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
Color pixel(TextureFormat f, const uint8_t *p, unsigned bytes) {
    Color c{0, 0, 0, 255};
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
    case RGBAFloat:
        for (unsigned i = 0; i < bytes / 4; i++)
            c[i] = normalized(io::read_le<float>(p + i * 4));
        break;
    case RHalf:
    case RGHalf:
    case RGBAHalf:
        for (unsigned i = 0; i < bytes / 2; i++)
            c[i] = normalized(half_to_float(io::read_le<uint16_t>(p + i * 2)));
        break;
    default:
        for (unsigned i = 0; i < bytes / 2; i++)
            c[i] = uint8_t((io::read_le<uint16_t>(p + i * 2) + 128) / 257);
    }
    return c;
}
} // namespace
Result<size_t> TextureDecoder::level_size(TextureFormat f, uint32_t w, uint32_t h) {
    return checked([&] {
        require(w && h && uint64_t(w) * h <= 1u << 26, "Invalid texture dimensions",
                ErrorCode::LimitExceeded);
        auto [n, b] = layout(f);
        return size_t((w + n - 1) / n) * ((h + n - 1) / n) * b;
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
        auto f = TextureFormat(t.format);
        auto n = take(level_size(f, w, h));
        io::ByteBuffer bytes;
        auto data = t.image_data;
        if (data.empty()) {
            bytes = take(take(db.stream(id, t.stream)).read_range(0, n));
            data = bytes;
        }
        return take(decode(f, w, h, data, flip));
    });
}
} // namespace assetstudio::texture
