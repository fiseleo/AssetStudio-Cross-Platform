#pragma once
#include "core/Error.hpp"
#include "exporter/ExportOptions.hpp"

namespace assetstudio::gui {
enum class Theme { Light, Dark, System };
struct AppSettings {
    Theme theme = Theme::System;
    std::string language = "en_US";
    exporter::ExportPreset preset = exporter::ExportPreset::Balanced;
    size_t threads = 0, io_threads = 2, memory_limit_bytes = 512u << 20;
    bool low_priority = false, skip_existing = false;

    static core::Result<AppSettings> load(const std::filesystem::path &);
    core::VoidResult save(const std::filesystem::path &) const;
    exporter::ExportOptions options(const std::filesystem::path &directory) const;
    bool operator==(const AppSettings &) const = default;
};
}
