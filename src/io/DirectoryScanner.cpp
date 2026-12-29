#include "io/DirectoryScanner.hpp"
#include "io/FileOps.hpp"
#include <set>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace assetstudio::io {
namespace fs = std::filesystem;
using namespace core;

VoidResult DirectoryScanner::scan(const fs::path& root, const Callback& callback,
                                  const CancellationToken* cancel) const {
    if (!callback) return std::unexpected(Error{ErrorCode::InvalidArgument, "Missing directory callback"});
    auto cancelled = [&] { return cancel && cancel->is_cancelled(); };
    auto stopped = [] { return std::unexpected(Error{ErrorCode::Cancelled, "Directory scan cancelled"}); };
    // Retain only active ancestors, allowing distinct symlink aliases without cycles.
    std::set<fs::path> ancestors;
    auto visit = [&](auto& self, const fs::path& directory) -> VoidResult {
        if (cancelled()) return stopped();
        fs::path identity;
        if (follow_) {
            std::error_code ec;
            identity = fs::canonical(directory, ec);
            if (ec) return std::unexpected(Error{ErrorCode::IoError, ec.message(), directory.string()});
            if (!ancestors.insert(identity).second) return {};
        }
#ifdef _WIN32
        WIN32_FIND_DATAW info{};
        struct Search {
            HANDLE handle;
            ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
        } search{FindFirstFileExW((directory / L"*").c_str(), FindExInfoBasic, &info,
                                  FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
        if (search.handle == INVALID_HANDLE_VALUE) {
            auto code = GetLastError();
            if (code != ERROR_FILE_NOT_FOUND)
                return detail::io_error(static_cast<int>(code), directory.string());
        }
        while (search.handle != INVALID_HANDLE_VALUE) {
            if (cancelled()) return stopped();
            std::wstring_view name(info.cFileName);
            if (name != L"." && name != L"..") {
                DirEntry entry{directory / name, (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                               (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0, {}};
                entry.is_regular = !entry.is_dir && !entry.is_symlink;
                if (!entry.is_dir)
                    entry.file_size_hint = (std::uintmax_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
                callback(entry);
                if (cancelled()) return stopped();
                if (entry.is_dir && (!entry.is_symlink || follow_)) {
                    auto result = self(self, entry.path);
                    if (!result) return result;
                }
            }
            if (!FindNextFileW(search.handle, &info)) {
                auto code = GetLastError();
                if (code != ERROR_NO_MORE_FILES)
                    return detail::io_error(static_cast<int>(code), directory.string());
                break;
            }
        }
#else
        struct Directory {
            DIR* handle;
            ~Directory() { if (handle) closedir(handle); }
        } dir{opendir(directory.c_str())};
        if (!dir.handle) {
            auto code = errno;
            return detail::io_error(code, directory.string());
        }
        for (;;) {
            if (cancelled()) return stopped();
            errno = 0;
            auto* item = readdir(dir.handle);
            if (!item) {
                auto code = errno;
                if (code) return detail::io_error(code, directory.string());
                break;
            }
            std::string_view name(item->d_name);
            if (name == "." || name == "..") continue;
            DirEntry entry{directory / name, false, false, {}};
            bool unknown = true;
#ifdef DT_UNKNOWN
            unknown = item->d_type == DT_UNKNOWN;
            entry.is_regular = item->d_type == DT_REG;
            entry.is_dir = item->d_type == DT_DIR;
            entry.is_symlink = item->d_type == DT_LNK;
#endif
            struct stat info{};
            if (unknown) {
                if (lstat(entry.path.c_str(), &info) != 0) {
                    auto code = errno;
                    return detail::io_error(code, entry.path.string());
                }
                entry.is_symlink = S_ISLNK(info.st_mode);
                entry.is_dir = S_ISDIR(info.st_mode);
                entry.is_regular = S_ISREG(info.st_mode);
                if (entry.is_regular) entry.file_size_hint = static_cast<std::uintmax_t>(info.st_size);
            }
            if (entry.is_symlink && follow_) {
                if (stat(entry.path.c_str(), &info) == 0) {
                    entry.is_dir = S_ISDIR(info.st_mode);
                    entry.is_regular = S_ISREG(info.st_mode);
                }
                else if (errno != ENOENT && errno != ELOOP) {
                    auto code = errno;
                    return detail::io_error(code, entry.path.string());
                }
            }
            callback(entry);
            if (cancelled()) return stopped();
            if (entry.is_dir && (!entry.is_symlink || follow_)) {
                auto result = self(self, entry.path);
                if (!result) return result;
            }
        }
#endif
        if (follow_) ancestors.erase(identity);
        return {};
    };
    return visit(visit, root);
}
} // namespace assetstudio::io
