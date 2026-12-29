#include "io/BinaryReader.hpp"
#include <algorithm>

namespace assetstudio::io {
using namespace core;

std::unexpected<Error> BinaryReader::fail(ErrorCode code, const char* message) const {
    return std::unexpected(Error{code, message, "offset " + std::to_string(pos_)});
}
VoidResult BinaryReader::seek(std::size_t offset) {
    if (offset > size()) return fail(ErrorCode::BoundsError, "Seek outside buffer");
    pos_ = offset;
    return {};
}
VoidResult BinaryReader::skip(std::size_t count) {
    if (count > remaining()) return fail(ErrorCode::BoundsError, "Skip outside buffer");
    pos_ += count;
    return {};
}
VoidResult BinaryReader::align(std::size_t n) {
    if (!n) return fail(ErrorCode::InvalidArgument, "Zero alignment");
    auto remainder = pos_ % n;
    return skip(remainder ? n - remainder : 0);
}
Result<BinaryReader::Bytes> BinaryReader::view(std::size_t offset, std::size_t count) const {
    if (offset > size() || count > size() - offset)
        return fail(ErrorCode::BoundsError, "View outside buffer");
    return bytes_.subspan(offset, count);
}
Result<BinaryReader> BinaryReader::sub_reader(std::size_t offset, std::size_t count) const {
    auto slice = view(offset, count);
    if (!slice) return std::unexpected(slice.error());
    return BinaryReader(*slice, order_);
}
Result<BinaryReader::Bytes> BinaryReader::read_bytes(std::size_t count) {
    if (count > remaining()) return fail(ErrorCode::EndOfFile, "Truncated input");
    auto result = bytes_.subspan(pos_, count);
    pos_ += count;
    return result;
}
Result<std::string_view> BinaryReader::read_string(std::size_t len, std::size_t max_len) {
    if (len > max_len) return fail(ErrorCode::LimitExceeded, "String limit exceeded");
    if (!len) return std::string_view{};
    auto result = read_bytes(len);
    if (!result) return std::unexpected(result.error());
    return std::string_view(reinterpret_cast<const char*>(result->data()), len);
}
Result<std::string_view> BinaryReader::read_cstring(std::size_t max_len) {
    const auto search = remaining() > max_len ? max_len + 1 : remaining();
    const auto* start = reinterpret_cast<const char*>(bytes_.data());
    const auto* end = search ? static_cast<const char*>(std::memchr(start + pos_, 0, search)) : nullptr;
    if (!end) return fail(remaining() > max_len ? ErrorCode::LimitExceeded : ErrorCode::EndOfFile,
                          "Missing string terminator");
    std::string_view result(start + pos_, static_cast<std::size_t>(end - (start + pos_)));
    pos_ += result.size() + 1;
    return result;
}
} // namespace assetstudio::io
