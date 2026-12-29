#pragma once
#include <expected>
#include <string>

namespace assetstudio::core {
enum class ErrorCode {
    Ok, InvalidArgument, IoError, EndOfFile, Overflow, BoundsError, CorruptData,
    CompressionError, DecompressionError, LimitExceeded, NotSupported, NotFound,
    Cancelled, ParseError, ExportError, InternalError
};

struct Error {
    ErrorCode code = ErrorCode::Ok;
    std::string message;
    std::string context{};
};

template<class T>
using Result = std::expected<T, Error>;
using VoidResult = Result<void>;
} // namespace assetstudio::core
