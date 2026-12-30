#include <utility>
#include "Output.hpp"
#include "unity/Parse.hpp"
#include <atomic>
#include <cstdio>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
namespace assetstudio::exporter::detail {
using namespace unity::detail;
namespace fs = std::filesystem;
namespace {
constexpr size_t chunk = 256u << 10;
#ifndef _WIN32
struct Descriptor {
    int fd;
    ~Descriptor() {
        if (fd >= 0)
            ::close(fd);
    }
};
#ifdef __APPLE__
fs::path normalize_system_root(const fs::path &p) {
    auto it = p.begin();
    if (it == p.end() || *it != "/")
        return p;
    ++it;
    if (it == p.end())
        return p;
    const auto first = it->native();
    if (first != "var" && first != "tmp" && first != "etc")
        return p;
    fs::path out = "/private";
    for (; it != p.end(); ++it)
        out /= *it;
    return out;
}
#endif
int directory(const fs::path &raw_path) {
#ifdef __APPLE__
    const fs::path path = normalize_system_root(raw_path);
#else
    const fs::path &path = raw_path;
#endif
    Descriptor parent{open(path.is_absolute() ? "/" : ".", O_DIRECTORY | O_CLOEXEC | O_RDONLY)};
    for (const auto &part : path.relative_path()) {
        require(parent.fd >= 0, "Cannot open output directory", ErrorCode::IoError);
        int next = openat(parent.fd, part.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY);
        close(parent.fd);
        parent.fd = next;
    }
    return std::exchange(parent.fd, -1);
}
#endif
void write_bytes(FILE *file, const void *data, size_t n) {
    if (n)
        require(std::fwrite(data, 1, n, file) == n, "Short output write", ErrorCode::IoError);
}
void transfer(FILE *file, const unity::ResourceFile &source) {
    uint64_t at = 0;
#ifdef __linux__
    if (!source.disk_path().empty()) {
        Descriptor input{open(source.disk_path().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
        require(input.fd >= 0, "Cannot open copy source", ErrorCode::IoError);
        range(source.disk_offset(), source.size(), INT64_MAX);
        off_t offset = off_t(source.disk_offset());
        require(!std::fflush(file), "Cannot flush output header", ErrorCode::IoError);
        while (at < source.size()) {
            auto n = copy_file_range(input.fd, &offset, fileno(file), nullptr,
                                     std::min<uint64_t>(source.size() - at, 1u << 30), 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            at += uint64_t(n);
        }
    }
#endif
    while (at < source.size()) {
        auto n = size_t(std::min<uint64_t>(chunk, source.size() - at));
        auto bytes = take(source.read_range(at, n));
        write_bytes(file, bytes.data(), bytes.size());
        at += n;
    }
}
} // namespace
Result<bool> write_output(const fs::path &path, const Output &out, bool skip, bool sync) {
    return checked([&] {
        static std::atomic_uint64_t serial{};
        auto tmp = ".assetstudio-" +
                   std::to_string(
#ifdef _WIN32
                       GetCurrentProcessId()
#else
                       getpid()
#endif
                           ) +
                   "-" + std::to_string(serial++) + ".tmp";
#ifdef _WIN32
        auto temp = path.parent_path() / tmp;
        FILE *fp = _wfopen(temp.c_str(), L"wbx");
        require(fp, "Cannot create temporary file", ErrorCode::IoError);
        struct Cleanup {
            const fs::path &p;
            ~Cleanup() { DeleteFileW(p.c_str()); }
        } cleanup{temp};
#else
        Descriptor dir{directory(path.parent_path())};
        require(dir.fd >= 0, "Unsafe output directory", ErrorCode::IoError);
        int fd = openat(dir.fd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
        require(fd >= 0, "Cannot create temporary output", ErrorCode::IoError);
        struct Cleanup {
            int dir;
            const char *name;
            ~Cleanup() { unlinkat(dir, name, 0); }
        } cleanup{dir.fd, tmp.c_str()};
        FILE *fp = fdopen(fd, "wb");
        if (!fp) {
            close(fd);
            throw Error{ErrorCode::IoError, "Cannot open output stream"};
        }
#endif
        auto close_file = [](FILE *stream) { std::fclose(stream); };
        std::unique_ptr<FILE, decltype(close_file)> file(fp, close_file);
        thread_local std::array<char, chunk> buffer;
        require(!setvbuf(fp, buffer.data(), _IOFBF, buffer.size()), "Cannot buffer output");
        write_bytes(fp, out.bytes.data(), out.bytes.size());
        if (out.raw)
            transfer(fp, *out.raw);
        require(!std::fflush(fp), "Cannot flush output", ErrorCode::IoError);
#ifdef _WIN32
        if (sync)
            require(!_commit(_fileno(fp)), "Cannot sync output");
#else
        if (sync)
            require(!fsync(fd), "Cannot sync output");
#endif
        require(!std::fclose(file.release()), "Cannot close output", ErrorCode::IoError);
#ifdef _WIN32
        if (!MoveFileExW(temp.c_str(), path.c_str(), skip ? 0 : MOVEFILE_REPLACE_EXISTING)) {
            if (skip && GetLastError() == ERROR_ALREADY_EXISTS)
                return false;
            throw Error{ErrorCode::IoError, "Cannot publish output"};
        }
#else
        auto leaf = path.filename();
        if (skip) {
            if (linkat(dir.fd, tmp.c_str(), dir.fd, leaf.c_str(), 0)) {
                if (errno == EEXIST)
                    return false;
                throw Error{ErrorCode::IoError, "Cannot publish output"};
            }
        } else
            require(!renameat(dir.fd, tmp.c_str(), dir.fd, leaf.c_str()), "Cannot rename output",
                    ErrorCode::IoError);
        if (sync)
            require(!fsync(dir.fd), "Cannot sync directory");
#endif
        return true;
    });
}
} // namespace assetstudio::exporter::detail
