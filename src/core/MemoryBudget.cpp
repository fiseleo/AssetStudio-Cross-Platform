#include "core/MemoryBudget.hpp"
#include "core/ThreadPool.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <unistd.h>
#endif

namespace assetstudio::core {
std::size_t detect_system_total_ram() noexcept {
#ifdef _WIN32
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status))
        return static_cast<std::size_t>(std::min<unsigned long long>(status.ullTotalPhys, maximum));
#elif defined(__APPLE__)
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    int mib[] = {CTL_HW, HW_MEMSIZE};
    std::uint64_t mem = 0;
    std::size_t length = sizeof(mem);
    if (sysctl(mib, 2, &mem, &length, nullptr, 0) == 0)
        return static_cast<std::size_t>(std::min<std::uint64_t>(mem, maximum));
#else
    auto bytes = [](unsigned long long count, unsigned long long unit) {
        constexpr auto maximum = std::numeric_limits<std::size_t>::max();
        return count > maximum / unit ? maximum : static_cast<std::size_t>(count * unit);
    };
    if (auto* file = std::fopen("/proc/meminfo", "r")) {
        char line[256];
        unsigned long long kb = 0;
        while (std::fgets(line, sizeof line, file))
            if (std::sscanf(line, "MemTotal: %llu", &kb) == 1) break;
        std::fclose(file);
        if (kb) return bytes(kb, 1024);
    }
#ifdef _SC_PHYS_PAGES
    const auto pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && size > 0)
        return bytes(static_cast<unsigned long long>(pages), static_cast<unsigned long long>(size));
#endif
#endif
    return 0;
}

std::size_t detect_system_available_ram() noexcept {
    unsigned long long bytes = 0;
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) bytes = status.ullAvailPhys;
#elif defined(__APPLE__)
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&stats), &count) == KERN_SUCCESS)
        bytes = (static_cast<unsigned long long>(stats.free_count) + stats.inactive_count) * vm_page_size;
#else
    if (auto* file = std::fopen("/proc/meminfo", "r")) {
        char line[256];
        unsigned long long kb;
        while (std::fgets(line, sizeof line, file)) {
            if (std::sscanf(line, "MemAvailable: %llu", &kb) == 1) {
                bytes = kb * 1024;
                break;
            }
        }
        std::fclose(file);
    }
#ifdef _SC_AVPHYS_PAGES
    if (!bytes) {
        const auto pages = sysconf(_SC_AVPHYS_PAGES), size = sysconf(_SC_PAGESIZE);
        if (pages > 0 && size > 0)
            bytes = static_cast<unsigned long long>(pages) * static_cast<unsigned long long>(size);
    }
#endif
#endif
    return static_cast<std::size_t>(std::min<unsigned long long>(bytes, std::numeric_limits<std::size_t>::max()));
}

struct BudgetState {
    explicit BudgetState(std::size_t maximum) : limit(maximum) {}
    const std::size_t limit;
    std::atomic_size_t used{0}, peak{0};
    std::mutex mutex;
    std::condition_variable_any changed;

    bool reserve(std::size_t bytes) {
        auto old = used.load();
        do {
            if (bytes > limit - old) return false;
        } while (!used.compare_exchange_weak(old, old + bytes));
        auto high = peak.load();
        while (high < old + bytes && !peak.compare_exchange_weak(high, old + bytes)) {}
        return true;
    }
    void give_back(std::size_t bytes) {
        if (!bytes) return;
        {
            std::lock_guard lock(mutex);
            used.fetch_sub(bytes);
        }
        changed.notify_all();
    }
};

static auto exhausted() {
    return std::unexpected(Error{ErrorCode::LimitExceeded, "Memory budget exceeded"});
}

MemoryBudget::MemoryBudget(std::size_t bytes) : state_(std::make_shared<BudgetState>(bytes)) {}
MemoryBudget& MemoryBudget::global() {
    static MemoryBudget budget([] {
        auto available = detect_system_available_ram();
        return available ? available / 2 : std::size_t{256} << 20;
    }());
    return budget;
}
std::size_t MemoryBudget::max_bytes() const noexcept { return state_->limit; }
std::size_t MemoryBudget::used_bytes() const noexcept { return state_->used.load(); }
std::size_t MemoryBudget::peak_bytes() const noexcept { return state_->peak.load(); }

Result<MemoryReservation> MemoryBudget::try_acquire(std::size_t bytes) {
    if (!state_->reserve(bytes)) return exhausted();
    return MemoryReservation(state_, bytes);
}

Result<MemoryReservation> MemoryBudget::acquire(std::size_t bytes, const CancellationToken* cancel) {
    if (bytes > max_bytes()) return exhausted();
    const auto token = cancel ? cancel->token() : std::stop_token{};
    std::unique_lock lock(state_->mutex);
    while (!token.stop_requested()) {
        if (state_->reserve(bytes)) return MemoryReservation(state_, bytes);
        state_->changed.wait(lock, token, [&] { return bytes <= max_bytes() - used_bytes(); });
    }
    return std::unexpected(Error{ErrorCode::Cancelled, "Memory request cancelled"});
}

MemoryReservation::MemoryReservation(MemoryReservation&& other) noexcept
    : state_(std::move(other.state_)), bytes_(std::exchange(other.bytes_, 0)) {}
MemoryReservation& MemoryReservation::operator=(MemoryReservation&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}
MemoryReservation::~MemoryReservation() { release(); }
void MemoryReservation::release() noexcept {
    if (state_) state_->give_back(std::exchange(bytes_, 0));
    state_.reset();
}
VoidResult MemoryReservation::shrink(std::size_t size) {
    if (size > bytes_) return std::unexpected(Error{ErrorCode::InvalidArgument, "Cannot shrink to larger size"});
    return resize(size);
}
VoidResult MemoryReservation::resize(std::size_t size) {
    if (size == bytes_) return {};
    if (!state_) return std::unexpected(Error{ErrorCode::InvalidArgument, "Inactive reservation"});
    if (size < bytes_) state_->give_back(bytes_ - size);
    else if (!state_->reserve(size - bytes_)) return exhausted();
    bytes_ = size;
    return {};
}
} // namespace assetstudio::core
