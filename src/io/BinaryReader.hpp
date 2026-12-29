#pragma once
#include "core/Error.hpp"
#include "io/Endian.hpp"
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace assetstudio::io {
// Input and returned views borrow the caller's storage. Failures leave pos() unchanged.
class BinaryReader {
public:
    using Bytes = std::span<const std::byte>;
    explicit BinaryReader(Bytes bytes, std::endian order = std::endian::little)
        : bytes_(bytes), order_(order) {}
    std::size_t pos() const noexcept { return pos_; }
    std::size_t size() const noexcept { return bytes_.size(); }
    std::size_t remaining() const noexcept { return size() - pos_; }
    core::VoidResult seek(std::size_t offset);
    core::VoidResult skip(std::size_t count);
    core::VoidResult align(std::size_t alignment);
    core::Result<Bytes> view(std::size_t offset, std::size_t count) const;
    core::Result<BinaryReader> sub_reader(std::size_t offset, std::size_t count) const;
    core::Result<Bytes> read_bytes(std::size_t count);
    core::Result<std::string_view> read_cstring(std::size_t max_len = 1 << 20);
    core::Result<std::string_view> read_string(std::size_t len, std::size_t max_len = 1 << 20);

    template<BinaryScalar T> core::Result<T> read() { return scalar<T>(order_); }
    template<BinaryScalar T> core::Result<T> read_le() { return scalar<T>(std::endian::little); }
    template<BinaryScalar T> core::Result<T> read_be() { return scalar<T>(std::endian::big); }

    template<BinaryScalar T>
    core::Result<std::vector<T>> read_array(std::size_t count, std::size_t max_count = 1 << 20) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            return fail(core::ErrorCode::Overflow, "Array size overflow");
        std::vector<T> out;
        if (count > max_count || count > out.max_size())
            return fail(core::ErrorCode::LimitExceeded, "Array limit exceeded");
        if (count * sizeof(T) > remaining())
            return fail(core::ErrorCode::EndOfFile, "Truncated array");
        try {
            out.reserve(count);
        } catch (const std::bad_alloc&) {
            return fail(core::ErrorCode::LimitExceeded, "Array allocation failed");
        }
        for (std::size_t i = 0; i < count; ++i) {
            out.push_back(read_endian<T>(bytes_.data() + pos_, order_));
            pos_ += sizeof(T);
        }
        return out;
    }
private:
    std::unexpected<core::Error> fail(core::ErrorCode code, const char* message) const;
    template<BinaryScalar T> core::Result<T> scalar(std::endian order) {
        auto bytes = read_bytes(sizeof(T));
        if (!bytes) return std::unexpected(bytes.error());
        return read_endian<T>(bytes->data(), order);
    }
    Bytes bytes_;
    std::endian order_;
    std::size_t pos_ = 0;
};
} // namespace assetstudio::io
