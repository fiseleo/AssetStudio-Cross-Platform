#pragma once
#include "io/BoundedFdCache.hpp"
#include <vector>

namespace assetstudio::io {
// Handles and buffers are borrowed through batch completion. Requests are independent,
// with one result per input in input order. Writes target existing writable handles.
struct ReadRequest {
    NativeHandle handle;
    std::uint64_t offset;
    std::span<std::byte> buffer;
};
struct WriteRequest {
    NativeHandle handle;
    std::uint64_t offset;
    std::span<const std::byte> buffer;
};
using BatchResults = std::vector<core::Result<std::size_t>>;
class IIoBackend {
public:
    virtual ~IIoBackend() = default;
    virtual BatchResults read_batch(std::span<const ReadRequest>) = 0;
    virtual BatchResults write_batch(std::span<const WriteRequest>) = 0;
};
class PosixPreadBackend final : public IIoBackend {
public:
    BatchResults read_batch(std::span<const ReadRequest>) override;
    BatchResults write_batch(std::span<const WriteRequest>) override;
};
#ifdef ASSETSTUDIO_HAS_IO_URING
class IoUringBackend final : public IIoBackend {
public:
    BatchResults read_batch(std::span<const ReadRequest>) override;
    BatchResults write_batch(std::span<const WriteRequest>) override;
};
#endif
} // namespace assetstudio::io
