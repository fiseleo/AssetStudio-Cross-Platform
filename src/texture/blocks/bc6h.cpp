#include "bcn.h"
#include "core/Half.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
// D3D11 BC6H modes, two-subset descriptors 00, 01, 00010, ... 11110 first.
// W, X, Y, Z denote endpoints 0..3. The irregular fields below give absolute
// source bit positions, least significant first. GY, BY and GZ start at bit 4.
struct Mode {
    unsigned precision, delta[3];
    unsigned gy[2]{}, by[2]{}, gz[2]{}, bz[6]{};
};
constexpr Mode modes[]{
    {10, {5, 5, 5}, {2}, {3}, {40}, {50, 60, 70, 76, 4}},
    {7, {6, 6, 6}, {24, 2}, {14, 22}, {3, 4}, {12, 13, 23, 32, 34, 33}},
    {11, {5, 4, 4}, {}, {}, {}, {50, 60, 70, 76}},
    {11, {4, 5, 4}, {75}, {}, {40}, {69, 60, 70, 76}},
    {11, {4, 4, 5}, {}, {40}, {}, {50, 69, 70, 76, 75}},
    {9, {5, 5, 5}, {24}, {14}, {40}, {50, 60, 70, 76, 34}},
    {8, {6, 5, 5}, {24}, {14}, {13}, {50, 60, 23, 33, 34}},
    {8, {5, 6, 5}, {24, 23}, {14}, {40, 33}, {13, 60, 70, 76, 34}},
    {8, {5, 5, 6}, {24}, {14, 23}, {40}, {50, 13, 70, 76, 34, 33}},
    {6, {6, 6, 6}, {24, 21}, {14, 22}, {11, 31}, {12, 13, 23, 32, 34, 33}},
    // One-subset descriptors 00011, 00111, 01011, 01111.
    {10, {10, 10, 10}},
    {11, {9, 9, 9}},
    {12, {8, 8, 8}},
    {16, {4, 4, 4}},
};

constexpr uint16_t partitions[]{
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80,
    0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce,
    0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
};
constexpr unsigned anchors[]{15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                             15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2};
constexpr int weights3[]{0, 9, 18, 27, 37, 46, 55, 64};
constexpr int weights4[]{0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct Block {
    const uint8_t *data;

    int bits(unsigned pos, unsigned count) const {
        int value = data[pos / 8];
        unsigned shift = pos % 8;
        if (shift + count > 8)
            value |= data[pos / 8 + 1] << 8;
        if (shift + count > 16)
            value |= data[pos / 8 + 2] << 16;
        return (value >> shift) & ((1 << count) - 1);
    }

    int gather(const unsigned *positions, unsigned count) const {
        int value = 0;
        for (unsigned i = 0; i < count; ++i)
            value |= bits(positions[i], 1) << i;
        return value;
    }
};

int sign_extend(int value, unsigned width) {
    int sign = 1 << (width - 1);
    return (value ^ sign) - sign;
}

int unquantize(int value, unsigned width, bool is_signed) {
    if (width == 16 || value == 0)
        return value;
    if (!is_signed)
        return value == (1 << width) - 1 ? 65535 : ((value << 16) + 32768) >> width;
    int magnitude = std::abs(value);
    int result = magnitude >= (1 << (width - 1)) - 1
                     ? 32767
                     : ((magnitude << 15) + 16384) >> (width - 1);
    return value < 0 ? -result : result;
}

float finish_unquantize(int value, bool is_signed) {
    int scaled = value * 31 / (is_signed ? 32 : 64);
    return assetstudio::core::half_to_float(uint16_t(scaled < 0 ? 0x8000 | -scaled : scaled));
}

void decode_block(Block block, bool is_signed, float *out) {
    unsigned prefix = block.data[0] & 3u;
    unsigned suffix = (block.data[0] >> 2) & 7u;
    bool single = prefix == 3;
    if (single && suffix >= 4) {
        for (unsigned i = 0; i < 64; ++i)
            out[i] = i % 4 == 3 ? 1.0f : 0.0f;
        return;
    }

    unsigned mode = prefix < 2 ? prefix : (single ? 10 : 2) + suffix;
    const Mode &m = modes[mode];
    unsigned width = m.precision;
    bool transformed = mode != 9 && mode != 10;
    unsigned count = single ? 2 : 4;
    int endpoint[4][3]{};
    if (!single) {
        endpoint[2][0] = block.bits(65, m.delta[0]);
        endpoint[3][0] = block.bits(71, m.delta[0]);
        endpoint[2][1] = block.bits(41, 4) | (block.gather(m.gy, m.delta[1] - 4) << 4);
        endpoint[3][1] = block.bits(51, 4) | (block.gather(m.gz, m.delta[1] - 4) << 4);
        endpoint[2][2] = block.bits(61, 4) | (block.gather(m.by, m.delta[2] - 4) << 4);
        endpoint[3][2] = block.gather(m.bz, m.delta[2]);
    }
    for (unsigned c = 0; c < 3; ++c) {
        unsigned delta = m.delta[c];
        unsigned x = 35 + c * 10;
        int base = block.bits(5 + c * 10, std::min(width, 10u));
        // Extra W bits follow X, in descending significance.
        for (unsigned i = 10; i < width; ++i)
            base |= block.bits(x + delta + width - 1 - i, 1) << i;
        endpoint[0][c] = base;
        endpoint[1][c] = block.bits(x, delta);
        for (unsigned e = 0; e < count; ++e) {
            int v = endpoint[e][c];
            if (e && transformed)
                v = (base + sign_extend(v, delta)) & ((1 << width) - 1);
            if (is_signed)
                v = sign_extend(v, width);
            endpoint[e][c] = unquantize(v, width, is_signed);
        }
    }

    int partition = single ? 0 : block.bits(77, 5);
    unsigned mask = single ? 0u : partitions[partition];
    unsigned pos = single ? 65 : 82;
    for (unsigned i = 0; i < 16; ++i) {
        bool anchor = i == 0 || (!single && i == anchors[partition]);
        unsigned n = (single ? 4u : 3u) - unsigned(anchor);
        int index = block.bits(pos, n);
        pos += n;
        int weight = single ? weights4[index] : weights3[index];
        unsigned e = ((mask >> i) & 1u) * 2;
        for (unsigned c = 0; c < 3; ++c) {
            int v = endpoint[e][c] * (64 - weight) + endpoint[e + 1][c] * weight;
            *out++ = finish_unquantize((v + 32) >> 6, is_signed);
        }
        *out++ = 1.0f;
    }
}

uint8_t display(float value) {
    if (!std::isfinite(value) || value <= 0)
        return 0;
    float c = value / (1.0f + value); // Reinhard
    float srgb = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return uint8_t(srgb * 255.0f + 0.5f);
}
} // namespace

int decode_bc6h_float(const uint8_t *data, uint32_t width, uint32_t height, bool is_signed,
                      float *rgba_out) {
    if (!data || !rgba_out || !width || !height || uint64_t(width) * height > SIZE_MAX / 16)
        return 0;
    if (width == 4 && height == 4) {
        decode_block({data}, is_signed, rgba_out);
        return 1;
    }
    float tile[64];
    for (size_t y = 0; y < height; y += 4)
        for (size_t x = 0; x < width; x += 4, data += 16) {
            decode_block({data}, is_signed, tile);
            for (size_t row = 0; row < 4 && y + row < height; ++row)
                std::copy_n(tile + row * 16, std::min<size_t>(4, width - x) * 4,
                            rgba_out + ((y + row) * width + x) * 4);
        }
    return 1;
}

int decode_bc6h(const uint8_t *data, uint32_t width, uint32_t height, bool is_signed,
                uint32_t *rgba_out) {
    if (!data || !rgba_out || !width || !height || uint64_t(width) * height > SIZE_MAX / 16)
        return 0;
    float tile[64];
    for (size_t y = 0; y < height; y += 4)
        for (size_t x = 0; x < width; x += 4, data += 16) {
            decode_bc6h_float(data, 4, 4, is_signed, tile);
            for (size_t j = 0; j < 4 && y + j < height; ++j)
                for (size_t i = 0; i < 4 && x + i < width; ++i) {
                    auto p = tile + 4 * (4 * j + i);
                    uint8_t rgba[]{display(p[0]), display(p[1]), display(p[2]), 255};
                    std::memcpy(rgba_out + (y + j) * width + x + i, rgba, 4);
                }
        }
    return 1;
}
