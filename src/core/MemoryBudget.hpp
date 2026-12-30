#pragma once
#include "core/Error.hpp"
#include <cstddef>
#include <memory>

namespace assetstudio::core {
class CancellationToken;
struct BudgetState;
std::size_t detect_system_total_ram() noexcept;
std::size_t detect_system_available_ram() noexcept;

class MemoryReservation {
public:
    MemoryReservation() = default;
    ~MemoryReservation();
    MemoryReservation(MemoryReservation&&) noexcept;
    MemoryReservation& operator=(MemoryReservation&&) noexcept;
    std::size_t size() const noexcept { return bytes_; }
    VoidResult shrink(std::size_t new_size);
    VoidResult resize(std::size_t new_size); // Growth is nonblocking.
    void release() noexcept;
private:
    friend class MemoryBudget;
    MemoryReservation(std::shared_ptr<BudgetState> state, std::size_t bytes)
        : state_(std::move(state)), bytes_(bytes) {}
    std::shared_ptr<BudgetState> state_;
    std::size_t bytes_ = 0;
};

// Copies participate in the same budget.
class MemoryBudget {
public:
    explicit MemoryBudget(std::size_t max_bytes);
    static MemoryBudget& global();
    std::size_t max_bytes() const noexcept;
    std::size_t used_bytes() const noexcept;
    std::size_t peak_bytes() const noexcept;
    Result<MemoryReservation> try_acquire(std::size_t bytes);
    Result<MemoryReservation> acquire(std::size_t bytes, const CancellationToken* cancel = nullptr);
private:
    std::shared_ptr<BudgetState> state_;
};
} // namespace assetstudio::core
