#include "io/FileOps.hpp"
#include <list>
#include <mutex>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace assetstudio::io {
using namespace core;
namespace fs = std::filesystem;
struct HandleLease::File {
#ifdef _WIN32
    NativeHandle handle = INVALID_HANDLE_VALUE;
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
#else
    NativeHandle handle = -1;
    ~File() { if (handle >= 0) close(handle); }
#endif
};
NativeHandle HandleLease::native_handle() const noexcept { return file_->handle; }
Result<std::uint64_t> HandleLease::size() const {
#ifdef _WIN32
    LARGE_INTEGER length;
    if (!GetFileSizeEx(native_handle(), &length))
        return detail::io_error(static_cast<int>(GetLastError()), "GetFileSizeEx");
    return static_cast<std::uint64_t>(length.QuadPart);
#else
    struct stat info{};
    if (fstat(native_handle(), &info) != 0) return detail::io_error(errno, "fstat");
    if (!S_ISREG(info.st_mode) || info.st_size < 0)
        return std::unexpected(Error{ErrorCode::NotSupported, "Expected a regular file"});
    return static_cast<std::uint64_t>(info.st_size);
#endif
}
Result<std::size_t> HandleLease::pread(std::uint64_t offset, std::span<std::byte> output) const {
    return detail::read_at({native_handle(), offset, output});
}
void HandleLease::drop_pages(std::uint64_t offset, std::size_t length) const noexcept {
#ifdef POSIX_FADV_DONTNEED
    if (length && offset <= INT64_MAX && length <= INT64_MAX - offset)
        posix_fadvise(native_handle(), static_cast<off_t>(offset), static_cast<off_t>(length), POSIX_FADV_DONTNEED);
#else
    (void)offset;
    (void)length;
#endif
}

struct BoundedFdCache::State {
    explicit State(std::size_t capacity) : limit(capacity) {}
    std::size_t limit;
    std::mutex mutex;
    using List = std::list<std::pair<fs::path, HandleLease>>;
    List entries;
    std::unordered_map<fs::path, List::iterator> index;
    void evict() {
        index.erase(entries.back().first);
        entries.pop_back();
    }
};
BoundedFdCache::BoundedFdCache(std::size_t limit) : state_(std::make_unique<State>(limit)) {}
BoundedFdCache::~BoundedFdCache() = default;
void BoundedFdCache::clear() {
    std::lock_guard lock(state_->mutex);
    state_->index.clear();
    state_->entries.clear();
}
std::size_t BoundedFdCache::size() const {
    std::lock_guard lock(state_->mutex);
    return state_->entries.size();
}

Result<HandleLease> BoundedFdCache::acquire(const fs::path& path) {
    std::error_code ec;
    auto key = fs::absolute(path, ec);
    if (ec) return std::unexpected(Error{ErrorCode::IoError, ec.message(), path.string()});
    auto& s = *state_;
    std::lock_guard lock(s.mutex);
    if (auto it = s.index.find(key); it != s.index.end()) {
        s.entries.splice(s.entries.begin(), s.entries, it->second);
        return it->second->second;
    }
    auto file = std::make_shared<HandleLease::File>();
    for (;;) {
#ifdef _WIN32
        file->handle = CreateFileW(key.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (file->handle != INVALID_HANDLE_VALUE) break;
        auto code = static_cast<int>(GetLastError());
        if (code != ERROR_TOO_MANY_OPEN_FILES || s.entries.empty())
            return detail::io_error(code, key.string());
#else
        file->handle = open(key.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (file->handle >= 0) break;
        int code = errno;
        if (code == EINTR) continue;
        if ((code != EMFILE && code != ENFILE) || s.entries.empty())
            return detail::io_error(code, key.string());
#endif
        s.evict();
    }
    HandleLease lease(std::move(file));
    if (s.limit) {
        s.entries.emplace_front(key, lease);
        try {
            s.index.emplace(key, s.entries.begin());
        } catch (...) {
            s.entries.pop_front();
            throw;
        }
        if (s.entries.size() > s.limit) s.evict();
    }
    return lease;
}
} // namespace assetstudio::io
