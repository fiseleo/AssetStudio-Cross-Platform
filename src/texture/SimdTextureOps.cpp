#include "SimdTextureOps.hpp"
#include "core/SimdDetect.hpp"
#include <array>
#include <algorithm>
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AS_X86_SIMD 1
#endif
namespace assetstudio::texture {
namespace {
using Mask = std::array<uint8_t, 32>;
using Work = void (*)(uint8_t *, uint8_t *, size_t, const Mask &);
void scalar(uint8_t *a, uint8_t *b, size_t n, const Mask &m) {
    if (b) {
        std::swap_ranges(a, a + n, b);
        return;
    }
    for (size_t i = 0; i < n; i += 4) {
        auto p = a + i;
        uint8_t tmp[]{p[0], p[1], p[2], p[3]};
        for (unsigned j = 0; j < 4; j++)
            p[j] = tmp[m[j]];
    }
}
#ifdef AS_X86_SIMD
__attribute__((target("sse4.2"))) void sse(uint8_t *a, uint8_t *b, size_t n, const Mask &m) {
    size_t i = 0;
    auto mask = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m.data()));
    for (; n - i >= 16; i += 16) {
        auto p = reinterpret_cast<__m128i *>(a + i);
        auto x = _mm_loadu_si128(p);
        if (b) {
            auto q = reinterpret_cast<__m128i *>(b + i);
            _mm_storeu_si128(p, _mm_loadu_si128(q));
            _mm_storeu_si128(q, x);
        } else
            _mm_storeu_si128(p, _mm_shuffle_epi8(x, mask));
    }
    scalar(a + i, b ? b + i : nullptr, n - i, m);
}
__attribute__((target("avx2"))) void avx(uint8_t *a, uint8_t *b, size_t n, const Mask &m) {
    size_t i = 0;
    auto mask = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(m.data()));
    for (; n - i >= 32; i += 32) {
        auto p = reinterpret_cast<__m256i *>(a + i);
        auto x = _mm256_loadu_si256(p);
        if (b) {
            auto q = reinterpret_cast<__m256i *>(b + i);
            _mm256_storeu_si256(p, _mm256_loadu_si256(q));
            _mm256_storeu_si256(q, x);
        } else
            _mm256_storeu_si256(p, _mm256_shuffle_epi8(x, mask));
    }
    scalar(a + i, b ? b + i : nullptr, n - i, m);
}
#endif
Work backend(int level) {
#ifdef AS_X86_SIMD
    if (level >= 2 && core::has_avx2())
        return avx;
    if (level >= 1 && core::has_sse42())
        return sse;
#else
    (void)level;
#endif
    return scalar;
}
core::VoidResult convert(Pixels p, PixelOrder from, PixelOrder to, Work work) {
    constexpr uint8_t order[][4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {3, 0, 1, 2}};
    if (unsigned(from) > 2 || unsigned(to) > 2 || p.size() % 4)
        return std::unexpected(core::Error{core::ErrorCode::InvalidArgument, "Invalid pixel layout"});
    if (p.empty() || from == to)
        return {};
    Mask m{};
    for (unsigned i = 0; i < 32; i++)
        for (unsigned j = 0; j < 4; j++)
            if (order[unsigned(from)][j] == order[unsigned(to)][i % 4])
                m[i] = uint8_t((i & 12) + j);
    work(p.data(), nullptr, p.size(), m);
    return {};
}
core::VoidResult flip(Pixels p, uint32_t w, uint32_t h, Work work) {
    if (!w || !h || p.size() % 4 || uint64_t(w) * h != p.size() / 4)
        return std::unexpected(core::Error{core::ErrorCode::BoundsError, "Invalid image size"});
    size_t stride = size_t(w) * 4;
    for (unsigned i = 0; i < h / 2; i++)
        work(p.data() + stride * i, p.data() + stride * (h - 1 - i), stride, {});
    return {};
}
} // namespace
core::VoidResult swizzle_scalar(Pixels p, PixelOrder a, PixelOrder b) {
    return convert(p, a, b, backend(0));
}
core::VoidResult flip_vertical_scalar(Pixels p, uint32_t w, uint32_t h) {
    return flip(p, w, h, backend(0));
}
core::VoidResult swizzle_sse42(Pixels p, PixelOrder a, PixelOrder b) {
    return convert(p, a, b, backend(1));
}
core::VoidResult flip_vertical_sse42(Pixels p, uint32_t w, uint32_t h) {
    return flip(p, w, h, backend(1));
}
core::VoidResult swizzle_avx2(Pixels p, PixelOrder a, PixelOrder b) {
    return convert(p, a, b, backend(2));
}
core::VoidResult flip_vertical_avx2(Pixels p, uint32_t w, uint32_t h) {
    return flip(p, w, h, backend(2));
}
core::VoidResult swizzle(Pixels p, PixelOrder a, PixelOrder b) {
    return convert(p, a, b, backend(2));
}
core::VoidResult flip_vertical(Pixels p, uint32_t w, uint32_t h) {
    return flip(p, w, h, backend(2));
}
} // namespace assetstudio::texture
