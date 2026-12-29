#include "io/FileOps.hpp"
#include <algorithm>
#include <cerrno>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#ifdef ASSETSTUDIO_HAS_IO_URING
#include <liburing.h>
#endif

namespace assetstudio::io {
using namespace core;
namespace {
template<class Request>
Result<std::size_t> transfer(Request request) {
    constexpr bool reading = std::is_same_v<Request, ReadRequest>;
    if (request.offset > INT64_MAX || request.buffer.size() > INT64_MAX - request.offset)
        return std::unexpected(Error{ErrorCode::Overflow, "File offset overflow"});
    std::size_t done = 0;
    while (done < request.buffer.size()) {
        auto offset = request.offset + done;
        auto* ptr = request.buffer.data() + done;
        auto count = std::min<std::size_t>(request.buffer.size() - done, 1u << 30);
#ifdef _WIN32
        OVERLAPPED operation{};
        operation.Offset = static_cast<DWORD>(offset);
        operation.OffsetHigh = static_cast<DWORD>(offset >> 32);
        operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!operation.hEvent) return detail::io_error(static_cast<int>(GetLastError()), "CreateEventW");
        DWORD n = 0;
        BOOL ok;
        if constexpr (reading)
            ok = ReadFile(request.handle, ptr, static_cast<DWORD>(count), &n, &operation);
        else
            ok = WriteFile(request.handle, ptr, static_cast<DWORD>(count), &n, &operation);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
            ok = GetOverlappedResult(request.handle, &operation, &n, TRUE);
        auto code = GetLastError();
        CloseHandle(operation.hEvent);
        if (!ok && reading && code == ERROR_HANDLE_EOF) break;
        if (!ok) return detail::io_error(static_cast<int>(code), reading ? "ReadFile" : "WriteFile");
#else
        ssize_t n;
        if constexpr (reading)
            n = ::pread(request.handle, ptr, count, static_cast<off_t>(offset));
        else
            n = ::pwrite(request.handle, ptr, count, static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            return detail::io_error(errno, reading ? "pread" : "pwrite");
        }
#endif
        if (!n) {
            if (reading) break;
            return std::unexpected(Error{ErrorCode::IoError, "Zero-length write"});
        }
        done += static_cast<std::size_t>(n);
    }
    return done;
}

template<class Request>
BatchResults synchronous(std::span<const Request> requests) {
    BatchResults results;
    results.reserve(requests.size());
    for (auto request : requests) results.push_back(transfer(request));
    return results;
}

#ifdef ASSETSTUDIO_HAS_IO_URING
template<class Request>
BatchResults ring_batch(std::span<const Request> requests) {
    constexpr unsigned depth = 64;
    if (requests.empty()) return {};
    io_uring ring{};
    if (io_uring_queue_init(depth, &ring, 0) < 0) return synchronous(requests);
    struct Guard {
        io_uring* ring;
        ~Guard() { io_uring_queue_exit(ring); }
    } guard{&ring};
    BatchResults results(requests.size());
    for (std::size_t base = 0; base < requests.size();) {
        auto end = base + std::min<std::size_t>(depth, requests.size() - base);
        unsigned pending = 0;
        for (auto i = base; i < end; ++i) {
            auto r = requests[i];
            if (r.buffer.empty() || r.buffer.size() > INT32_MAX || r.offset > INT64_MAX - r.buffer.size()) {
                results[i] = transfer(r);
                continue;
            }
            auto* sqe = io_uring_get_sqe(&ring);
            auto count = static_cast<unsigned>(r.buffer.size());
            if constexpr (std::is_same_v<Request, ReadRequest>)
                io_uring_prep_read(sqe, r.handle, r.buffer.data(), count, r.offset);
            else
                io_uring_prep_write(sqe, r.handle, r.buffer.data(), count, r.offset);
            sqe->user_data = i;
            ++pending;
        }
        unsigned submitted = 0;
        while (submitted < pending) {
            int n = io_uring_submit(&ring);
            if (n == -EINTR) continue;
            if (n <= 0) return BatchResults(requests.size(), detail::io_error(n ? -n : EIO, "io_uring_submit"));
            submitted += static_cast<unsigned>(n);
        }
        while (pending) {
            io_uring_cqe* event = nullptr;
            int status = io_uring_wait_cqe(&ring, &event);
            if (status == -EINTR) continue;
            if (status < 0) return BatchResults(requests.size(), detail::io_error(-status, "io_uring_wait_cqe"));
            auto i = static_cast<std::size_t>(event->user_data);
            int n = event->res;
            io_uring_cqe_seen(&ring, event);
            --pending;
            if (n < 0 && n != -EINTR) {
                results[i] = detail::io_error(-n, "io_uring completion");
                continue;
            }
            auto r = requests[i];
            auto done = static_cast<std::size_t>(std::max(n, 0));
            r.offset += done;
            r.buffer = r.buffer.subspan(done);
            results[i] = transfer(r);
            if (results[i]) *results[i] += done;
        }
        base = end;
    }
    return results;
}
#endif
}

Result<std::size_t> detail::read_at(ReadRequest request) { return transfer(request); }
BatchResults PosixPreadBackend::read_batch(std::span<const ReadRequest> r) { return synchronous(r); }
BatchResults PosixPreadBackend::write_batch(std::span<const WriteRequest> r) { return synchronous(r); }
#ifdef ASSETSTUDIO_HAS_IO_URING
BatchResults IoUringBackend::read_batch(std::span<const ReadRequest> r) { return ring_batch(r); }
BatchResults IoUringBackend::write_batch(std::span<const WriteRequest> r) { return ring_batch(r); }
#endif
} // namespace assetstudio::io
