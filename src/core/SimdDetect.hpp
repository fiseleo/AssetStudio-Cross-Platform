#pragma once
#include <string_view>
namespace assetstudio::core {
bool has_sse42() noexcept;
bool has_avx2() noexcept;
bool has_neon() noexcept;
std::string_view active_simd_name() noexcept;
}
