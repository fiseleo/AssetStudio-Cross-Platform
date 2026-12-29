#pragma once
#include "io/BinaryReader.hpp"
#include <array>
#include <algorithm>
#include <functional>

namespace assetstudio::unity::detail {
using namespace core;
using Bytes = io::BinaryReader::Bytes;
using Hash = std::array<std::byte, 16>;

// Unwind nested readers immediately on failure. Public entry points return Result.
template <class F> auto checked(F &&fn) -> Result<std::invoke_result_t<F>> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
            fn();
            return {};
        } else
            return fn();
    } catch (Error &e) {
        return std::unexpected(std::move(e));
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error{ErrorCode::LimitExceeded, "Allocation failed"});
    } catch (const std::exception &e) {
        return std::unexpected(Error{ErrorCode::ParseError, e.what()});
    }
}
template <class T> T take(Result<T> r) {
    if (!r)
        throw std::move(r.error());
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}
inline void require(bool ok, const char *msg, ErrorCode code = ErrorCode::CorruptData) {
    if (!ok)
        throw Error{code, msg};
}
inline void range(uint64_t offset, uint64_t length, uint64_t total) {
    require(offset <= total && length <= total - offset, "Range outside input", ErrorCode::BoundsError);
}
struct Cursor {
    io::BinaryReader r;
    explicit Cursor(Bytes b, std::endian e = std::endian::little) : r(b, e) {}
    template <class T> T get() { return take(r.read<T>()); }
    uint32_t u32() { return get<uint32_t>(); }
    int32_t i32() { return get<int32_t>(); }
    uint8_t byte() { return get<uint8_t>(); }
    bool boolean() {
        auto v = byte();
        require(v <= 1, "Invalid boolean");
        return v != 0;
    }
    void skip(size_t n) { take(r.skip(n)); }
    void align(size_t n = 4) { take(r.align(n)); }
    Bytes bytes(size_t n) { return take(r.read_bytes(n)); }
    Hash hash() {
        Hash h;
        std::ranges::copy(bytes(16), h.begin());
        return h;
    }
    std::string str(size_t max = 4096) { return std::string(take(r.read_cstring(max))); }
    std::string aligned(size_t max = 65536) {
        auto s = take(r.read_string(u32(), max));
        align();
        return std::string(s);
    }
    uint32_t count(size_t stride = 1, size_t max = 1 << 20) {
        auto n = u32();
        require(n <= max, "Count limit exceeded", ErrorCode::LimitExceeded);
        require(n <= r.remaining() / stride, "Truncated table");
        return n;
    }
};
} // namespace assetstudio::unity::detail
