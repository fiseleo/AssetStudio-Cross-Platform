#pragma once
#include "io/MemoryMappedFile.hpp"
#include <variant>
#include <vector>

namespace assetstudio::io {
using ByteBuffer = std::vector<std::byte>;

// Owns either an independent small-file snapshot or a read-only file mapping.
class FileView {
public:
    explicit FileView(ByteBuffer bytes) : storage_(std::move(bytes)) {}
    explicit FileView(MemoryMappedFile map) : storage_(std::move(map)) {}
    std::span<const std::byte> data() const noexcept;
    std::size_t size() const noexcept { return data().size(); }
    void drop_pages() const noexcept;
private:
    std::variant<ByteBuffer, MemoryMappedFile> storage_;
};

class TieredFileReader {
public:
    explicit TieredFileReader(std::size_t small_threshold = 64 * 1024, std::size_t max_entries = 128)
        : threshold_(small_threshold), cache_(max_entries) {}
    core::Result<ByteBuffer> read_all(const std::filesystem::path&, std::uint64_t max_bytes = SIZE_MAX);
    core::Result<ByteBuffer> read_range(const std::filesystem::path&, std::uint64_t offset, std::size_t length);
    core::Result<FileView> open_view(const std::filesystem::path&);
    void clear_cache() { cache_.clear(); }
private:
    core::Result<ByteBuffer> copy(const HandleLease&, std::uint64_t offset, std::size_t length) const;
    std::size_t threshold_;
    BoundedFdCache cache_;
};
} // namespace assetstudio::io
