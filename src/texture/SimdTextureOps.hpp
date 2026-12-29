#pragma once
#include "core/Error.hpp"
#include <span>
#include <cstdint>
namespace assetstudio::texture {
enum class PixelOrder { RGBA, BGRA, ARGB };
using Pixels = std::span<uint8_t>;
// In-place. Explicit backends fall back safely on unsupported CPUs.
using Swizzle = core::VoidResult(Pixels, PixelOrder, PixelOrder);
using Flip = core::VoidResult(Pixels, uint32_t, uint32_t);
Swizzle swizzle_scalar, swizzle_sse42, swizzle_avx2, swizzle;
Flip flip_vertical_scalar, flip_vertical_sse42, flip_vertical_avx2, flip_vertical;
} // namespace assetstudio::texture
