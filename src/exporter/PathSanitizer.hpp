#pragma once
#include "core/Error.hpp"
#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <unordered_map>
namespace assetstudio::exporter {
class PathSanitizer {
  public:
    static std::string component(std::string_view);
    static std::filesystem::path utf8_path(std::string_view);
    static std::string path_to_utf8(const std::filesystem::path &);
    static core::Result<std::filesystem::path> sanitize(std::string_view);
};
class DirectoryCache {
    std::mutex mutex_;
    std::unordered_set<std::filesystem::path> created_;

  public:
    core::VoidResult ensure(const std::filesystem::path &);
};
class ConflictTracker {
    std::mutex mutex_;
    std::unordered_map<std::string, size_t> names_;

  public:
    std::filesystem::path unique(const std::filesystem::path &);
};
} // namespace assetstudio::exporter
