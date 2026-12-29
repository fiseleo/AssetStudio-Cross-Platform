#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace assetstudio::io {
template<class T>
concept BinaryScalar = (std::is_integral_v<T> || std::is_floating_point_v<T> || std::is_enum_v<T>)
    && !std::is_same_v<T, bool> && std::is_same_v<T, std::remove_cv_t<T>>
    && (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);

template<BinaryScalar T>
constexpr T swap_bytes(T value) noexcept {
    using Bits = std::conditional_t<sizeof(T) == 8, std::uint64_t,
                 std::conditional_t<sizeof(T) == 4, std::uint32_t,
                 std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint8_t>>>;
    return std::bit_cast<T>(std::byteswap(std::bit_cast<Bits>(value)));
}

// The caller supplies at least sizeof(T) accessible bytes. No alignment required.
template<BinaryScalar T>
T read_endian(const void* src, std::endian order) noexcept {
    T value;
    std::memcpy(&value, src, sizeof(T));
    return order == std::endian::native ? value : swap_bytes(value);
}
template<BinaryScalar T>
void write_endian(void* dst, T value, std::endian order) noexcept {
    if (order != std::endian::native) value = swap_bytes(value);
    std::memcpy(dst, &value, sizeof(T));
}
template<BinaryScalar T> T read_le(const void* p) noexcept { return read_endian<T>(p, std::endian::little); }
template<BinaryScalar T> T read_be(const void* p) noexcept { return read_endian<T>(p, std::endian::big); }
template<BinaryScalar T> void write_le(void* p, T v) noexcept { write_endian(p, v, std::endian::little); }
template<BinaryScalar T> void write_be(void* p, T v) noexcept { write_endian(p, v, std::endian::big); }
} // namespace assetstudio::io
