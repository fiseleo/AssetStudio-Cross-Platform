#include "core/Logging.hpp"
#include <spdlog/sinks/stdout_color_sinks.h>

namespace assetstudio::core::logging {
spdlog::logger& logger() {
    // Own the sink locally so initialization never competes with the host registry.
    static spdlog::logger instance("assetstudio", std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
    return instance;
}
void init(Level level) { logging::set_level(level); }
void set_level(Level level) { logger().set_level(level); }
} // namespace assetstudio::core::logging
