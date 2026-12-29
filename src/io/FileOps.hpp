#pragma once
#include "io/IoBackend.hpp"
#include <system_error>

namespace assetstudio::io::detail {
inline std::unexpected<core::Error> io_error(int code, std::string context) {
    std::error_code ec(code, std::system_category());
    auto kind = ec == std::errc::no_such_file_or_directory ? core::ErrorCode::NotFound
                                                          : core::ErrorCode::IoError;
    return std::unexpected(core::Error{kind, ec.message(), std::move(context)});
}
core::Result<std::size_t> read_at(ReadRequest request);
}
