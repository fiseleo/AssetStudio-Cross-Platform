#include "AppSettings.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <random>
#include <nlohmann/json.hpp>

namespace assetstudio::gui {
namespace {
using Json = nlohmann::json;
constexpr std::array themes{"Light", "Dark", "System"};
constexpr std::array presets{"fast", "balanced", "small"};

template<class T> T decode(const Json &j, const char *key, T fallback, const auto &names) {
    if (!j.contains(key))
        return fallback;
    auto pos = std::ranges::find(names, j.at(key).get<std::string>());
    if (pos == names.end())
        throw std::invalid_argument(key);
    return static_cast<T>(pos - names.begin());
}
bool valid(const AppSettings &s) {
    return s.threads <= 256 && s.io_threads && s.io_threads <= 256 && s.memory_limit_bytes &&
           !s.language.empty() && s.language.size() <= 32;
}
}
core::Result<AppSettings> AppSettings::load(const std::filesystem::path &path) {
    std::ifstream input(path);
    if (!input)
        return std::unexpected(core::Error{core::ErrorCode::IoError, "Cannot read settings", path.string()});
    try {
        auto j = Json::parse(input);
        AppSettings s;
        s.theme = decode(j, "theme", s.theme, themes);
        s.language = j.value("language", s.language);
        s.preset = decode(j, "preset", s.preset, presets);
        auto number = [&](const char *key, size_t fallback) {
            if (!j.contains(key))
                return fallback;
            if (!j.at(key).is_number_unsigned() || j.at(key).get<uint64_t>() > SIZE_MAX)
                throw std::invalid_argument(key);
            return j.at(key).get<size_t>();
        };
        s.threads = number("threads", s.threads);
        s.io_threads = number("io_threads", s.io_threads);
        s.memory_limit_bytes = number("memory_limit_bytes", s.memory_limit_bytes);
        s.low_priority = j.value("low_priority", false);
        s.skip_existing = j.value("skip_existing", false);
        if (!valid(s))
            throw std::invalid_argument("Invalid settings range");
        return s;
    } catch (const std::exception &e) {
        return std::unexpected(core::Error{core::ErrorCode::ParseError, e.what(), path.string()});
    }
}

core::VoidResult AppSettings::save(const std::filesystem::path &path) const {
    if (!valid(*this))
        return std::unexpected(core::Error{core::ErrorCode::InvalidArgument, "Invalid settings range"});
    auto temp = path;
    bool created = false;
    try {
        Json j{{"theme", themes.at(size_t(theme))}, {"language", language},
               {"preset", presets.at(size_t(preset))}, {"threads", threads}, {"io_threads", io_threads},
               {"memory_limit_bytes", memory_limit_bytes}, {"low_priority", low_priority},
               {"skip_existing", skip_existing}};
        if (path.has_parent_path())
            std::filesystem::create_directories(path.parent_path());
        temp += ".tmp." + std::to_string(std::random_device{}());
        std::ofstream out(temp, std::ios::noreplace);
        created = out.is_open();
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << j.dump(2) << '\n';
        out.close();
        std::filesystem::rename(temp, path);
        return {};
    } catch (const std::exception &e) {
        std::error_code ignored;
        if (created)
            std::filesystem::remove(temp, ignored);
        return std::unexpected(core::Error{core::ErrorCode::IoError, e.what(), path.string()});
    }
}

exporter::ExportOptions AppSettings::options(const std::filesystem::path &directory) const {
    exporter::ExportOptions o;
    o.output_dir = directory;
    o.preset = preset;
    o.threads = threads;
    o.io_threads = io_threads;
    o.memory_limit_bytes = memory_limit_bytes;
    o.low_priority = low_priority;
    o.skip_existing = skip_existing;
    return o;
}
}
