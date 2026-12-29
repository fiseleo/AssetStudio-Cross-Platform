#include "io/MemoryMappedFile.hpp"
#include "io/FileOps.hpp"
#include <utility>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace assetstudio::io {
using namespace core;

MemoryMappedFile::MemoryMappedFile(MemoryMappedFile&& other) noexcept
    : bytes_(std::exchange(other.bytes_, {})) {}
MemoryMappedFile& MemoryMappedFile::operator=(MemoryMappedFile&& other) noexcept {
    if (this == &other) return *this;
    MemoryMappedFile old(std::move(*this));
    bytes_ = std::exchange(other.bytes_, {});
    return *this;
}
MemoryMappedFile::~MemoryMappedFile() {
    if (bytes_.empty()) return;
#ifdef _WIN32
    UnmapViewOfFile(bytes_.data());
#else
    munmap(const_cast<std::byte*>(bytes_.data()), size());
#endif
}
Result<MemoryMappedFile> MemoryMappedFile::open(const std::filesystem::path& path) {
    auto lease = BoundedFdCache(0).acquire(path);
    if (!lease) return std::unexpected(lease.error());
    return map(*lease);
}
Result<MemoryMappedFile> MemoryMappedFile::map(const HandleLease& lease) {
    auto length = lease.size();
    if (!length) return std::unexpected(length.error());
    if (*length > SIZE_MAX) return std::unexpected(Error{ErrorCode::Overflow, "Mapping too large"});
    MemoryMappedFile result;
    auto size = static_cast<std::size_t>(*length);
    if (!size) return result;
#ifdef _WIN32
    auto mapping = CreateFileMappingW(lease.native_handle(), nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return detail::io_error(static_cast<int>(GetLastError()), "CreateFileMappingW");
    auto ptr = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
    auto code = GetLastError();
    CloseHandle(mapping);
    if (!ptr) return detail::io_error(static_cast<int>(code), "MapViewOfFile");
#else
    auto ptr = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, lease.native_handle(), 0);
    if (ptr == MAP_FAILED) return detail::io_error(errno, "mmap");
    madvise(ptr, size, MADV_SEQUENTIAL);
#endif
    result.bytes_ = {static_cast<const std::byte*>(ptr), size};
    return result;
}
void MemoryMappedFile::drop_pages() const noexcept {
#ifndef _WIN32
    if (size()) madvise(const_cast<std::byte*>(bytes_.data()), size(), MADV_DONTNEED);
#else
    if (size()) VirtualUnlock(const_cast<std::byte*>(bytes_.data()), size());
#endif
}
} // namespace assetstudio::io
