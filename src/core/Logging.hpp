#pragma once
#include <spdlog/logger.h>
#include <utility>

namespace assetstudio::core::logging {
using Level = spdlog::level::level_enum;
void init(Level level = spdlog::level::info);
void set_level(Level level);
spdlog::logger& logger();

template<class... Args>
void trace(spdlog::format_string_t<Args...> fmt, Args&&... args) {
    logger().trace(fmt, std::forward<Args>(args)...);
}
template<class... Args>
void debug(spdlog::format_string_t<Args...> fmt, Args&&... args) {
    logger().debug(fmt, std::forward<Args>(args)...);
}
template<class... Args>
void info(spdlog::format_string_t<Args...> fmt, Args&&... args) {
    logger().info(fmt, std::forward<Args>(args)...);
}
template<class... Args>
void warn(spdlog::format_string_t<Args...> fmt, Args&&... args) {
    logger().warn(fmt, std::forward<Args>(args)...);
}
template<class... Args>
void error(spdlog::format_string_t<Args...> fmt, Args&&... args) {
    logger().error(fmt, std::forward<Args>(args)...);
}
} // namespace assetstudio::core::logging
