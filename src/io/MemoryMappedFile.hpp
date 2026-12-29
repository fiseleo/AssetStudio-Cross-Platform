#pragma once
#include "io/BoundedFdCache.hpp"

namespace assetstudio::io {
class MemoryMappedFile {
public:
    MemoryMappedFile() = default;
    ~MemoryMappedFile();
    MemoryMappedFile(MemoryMappedFile&&) noexcept;
    MemoryMappedFile& operator=(MemoryMappedFile&&) noexcept;
    static core::Result<MemoryMappedFile> open(const std::filesystem::path&);
    static core::Result<MemoryMappedFile> map(const HandleLease&);
    std::span<const std::byte> data() const noexcept { return bytes_; }
    std::size_t size() const noexcept { return bytes_.size(); }
    void drop_pages() const noexcept;
private:
    std::span<const std::byte> bytes_;
};
} // namespace assetstudio::io
