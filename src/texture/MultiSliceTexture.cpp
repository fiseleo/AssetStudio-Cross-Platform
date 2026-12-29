#include "MultiSliceTexture.hpp"
#include "unity/Parse.hpp"
#include <bit>

namespace assetstudio::texture {
using namespace unity::detail;
Result<DecodedImage> compose_cubemap_cross(std::span<const DecodedImage> faces) {
    return checked([&] {
        require(faces.size() == 6, "Expected six cubemap faces");
        const auto w = faces.front().width;
        require(w && uint64_t(w) * w <= (1u << 26) / 12, "Invalid cubemap size");
        const size_t row = size_t(w) * 4;
        for (auto &face : faces)
            require(face.width == w && face.height == w && face.rgba.size() == row * w,
                    "Inconsistent cubemap faces");
        DecodedImage out{4 * w, 3 * w, std::vector<uint8_t>(12 * row * w)};
        constexpr unsigned x[]{2, 0, 1, 1, 1, 3}, y[]{1, 1, 0, 2, 1, 1};
        for (size_t i = 0; i < faces.size(); ++i)
            for (size_t line = 0; line < w; ++line)
                std::copy_n(faces[i].rgba.data() + line * row, row,
                            out.rgba.data() + ((y[i] * w + line) * 4 + x[i]) * row);
        return out;
    });
}
Result<SlicePitch> slice_pitch(TextureFormat fmt, uint32_t w, uint32_t h, uint32_t depth,
                               uint32_t mips, SliceLayout layout) {
    return checked([&] {
        const bool volume = layout == SliceLayout::Volume;
        require(depth && depth <= 65536 && mips &&
                    mips <= unsigned(std::bit_width(std::max({w, h, volume ? depth : 1u}))),
                "Invalid texture depth or mip count");
        size_t base = take(TextureDecoder::level_size(fmt, w, h));
        size_t total = 0;
        for (uint32_t i = 0; i < mips; ++i) {
            auto level = take(TextureDecoder::level_size(fmt, std::max(1u, w >> i),
                                                          std::max(1u, h >> i)));
            auto slices = volume ? std::max(1u, depth >> i) : depth;
            require(level <= (SIZE_MAX - total) / slices, "Texture size overflow", ErrorCode::Overflow);
            total += level * slices;
        }
        return SlicePitch{base, volume ? base : total / depth, total};
    });
}
Result<std::vector<DecodedImage>> decode_texture_array_slices(
    unity::ByteView raw, TextureFormat fmt, uint32_t w, uint32_t h, uint32_t depth,
    uint32_t mips, bool flip, SliceLayout layout) {
    return checked([&] {
        auto pitch = take(slice_pitch(fmt, w, h, depth, mips, layout));
        range(0, pitch.total_bytes, raw.size());
        require(uint64_t(w) * h * depth <= 1u << 26, "Decoded slices too large", ErrorCode::LimitExceeded);
        std::vector<DecodedImage> result;
        result.reserve(depth);
        for (size_t i = 0; i < depth; ++i)
            result.push_back(take(TextureDecoder::decode(
                fmt, w, h, raw.subspan(i * pitch.stride, pitch.base_bytes), flip)));
        return result;
    });
}
} // namespace assetstudio::texture
