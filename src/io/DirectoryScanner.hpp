#pragma once
#include "core/Error.hpp"
#include "core/ThreadPool.hpp"
#include <filesystem>
#include <optional>

namespace assetstudio::io {
struct DirEntry {
    std::filesystem::path path;
    bool is_dir;
    bool is_symlink;
    std::optional<std::uintmax_t> file_size_hint;
    bool is_regular = false;
};

class DirectoryScanner {
public:
    using Callback = std::function<void(const DirEntry&)>;
    explicit DirectoryScanner(bool follow_symlinks = false) : follow_(follow_symlinks) {}
    core::VoidResult scan(const std::filesystem::path& root, const Callback& callback,
                          const core::CancellationToken* cancel = nullptr) const;
private:
    bool follow_;
};
} // namespace assetstudio::io
