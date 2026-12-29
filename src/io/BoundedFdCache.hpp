#pragma once
#include "core/Error.hpp"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace assetstudio::io {
#ifdef _WIN32
using NativeHandle = void*;
#else
using NativeHandle = int;
#endif

class HandleLease {
public:
    NativeHandle native_handle() const noexcept;
    core::Result<std::uint64_t> size() const;
    // Short reads are successful at EOF.
    core::Result<std::size_t> pread(std::uint64_t offset, std::span<std::byte> output) const;
    void drop_pages(std::uint64_t offset, std::size_t length) const noexcept;
private:
    friend class BoundedFdCache;
    struct File;
    explicit HandleLease(std::shared_ptr<File> file) : file_(std::move(file)) {}
    std::shared_ptr<File> file_;
};

// Capacity limits retained entries. Outstanding leases independently pin open files.
class BoundedFdCache {
public:
    explicit BoundedFdCache(std::size_t max_entries = 128);
    ~BoundedFdCache();
    core::Result<HandleLease> acquire(const std::filesystem::path& path);
    void clear();
    std::size_t size() const;
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace assetstudio::io
