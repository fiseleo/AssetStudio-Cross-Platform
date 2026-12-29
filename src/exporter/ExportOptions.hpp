#pragma once
#include <filesystem>
#include <optional>
#include <cstdint>
namespace assetstudio::exporter {
enum class ExportPreset { Fast, Balanced, Small };
struct ExportOptions {
    ExportPreset preset = ExportPreset::Balanced;
    bool skip_existing = false;
    size_t threads = 0, io_threads = 2, memory_limit_bytes = 512u << 20;
    bool low_priority = false, safe_sync = false;
    std::filesystem::path output_dir;
    std::string type_filter, format, container_filter, name_filter;
    std::optional<int64_t> path_id_filter;
};
} // namespace assetstudio::exporter
