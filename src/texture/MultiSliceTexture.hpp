#pragma once
#include "TextureDecoder.hpp"

namespace assetstudio::texture {
// Faces in Unity order (+X, -X, +Y, -Y, +Z, -Z), already oriented for display.
core::Result<DecodedImage> compose_cubemap_cross(std::span<const DecodedImage> faces);

enum class SliceLayout { Array, Volume };
struct SlicePitch {
    size_t base_bytes, stride, total_bytes;
};
core::Result<SlicePitch> slice_pitch(TextureFormat, uint32_t width, uint32_t height,
                                     uint32_t depth, uint32_t mip_count,
                                     SliceLayout = SliceLayout::Array);
core::Result<std::vector<DecodedImage>>
decode_texture_array_slices(unity::ByteView raw, TextureFormat, uint32_t width, uint32_t height,
                            uint32_t depth, uint32_t mip_count, bool flip = true,
                            SliceLayout = SliceLayout::Array);
} // namespace assetstudio::texture
