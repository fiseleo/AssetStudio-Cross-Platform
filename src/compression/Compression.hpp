#pragma once
#include "core/Error.hpp"
#include <cstdint>
#include <span>
#include <vector>
#include <string_view>

namespace assetstudio::compression {
enum class CompressionType : uint8_t {
    None = 0,
    LZMA = 1,
    LZ4 = 2,
    LZ4HC = 3,
    LZHAM = 4,
    Zstd = 5,
    Zlib = 64,
    Deflate,
    GZip
};
using Bytes = std::span<const std::byte>;
using Buffer = std::vector<std::byte>;
inline constexpr size_t default_limit = 256u << 20;
std::string_view name(CompressionType) noexcept;
core::Result<CompressionType> unity_codec(uint32_t flags);
// Block decoders require the exact uncompressed length.
core::Result<Buffer> decompress(CompressionType, Bytes, size_t expected_size,
                                size_t max_output_size = default_limit);
core::Result<Buffer> compress(CompressionType, Bytes, int level = -1);
} // namespace assetstudio::compression
