#include "core/BufferPool.hpp"
#include <algorithm>
#include <bit>
#include <mutex>
#include <vector>

namespace assetstudio::core {
struct BufferBlock {
    MemoryReservation reservation;
    std::unique_ptr<std::byte[]> data;
    std::size_t size;
};

struct PoolState {
    MemoryBudget budget;
    std::mutex mutex;
    std::vector<std::unique_ptr<BufferBlock>> idle;
    std::size_t limit;

    PoolState(MemoryBudget b, std::size_t count) : budget(std::move(b)), limit(count) {
        idle.reserve(limit);
    }

    Result<std::unique_ptr<BufferBlock>> take(std::size_t bytes) {
        if (bytes > budget.max_bytes())
            return std::unexpected(Error{ErrorCode::LimitExceeded, "Buffer exceeds budget"});
        auto capacity = bytes && bytes <= std::bit_floor(budget.max_bytes())
            ? std::bit_ceil(bytes) : bytes;
        std::unique_lock lock(mutex);
        auto it = std::ranges::find_if(idle, [&](const auto& b) {
            return b->reservation.size() == capacity || b->reservation.size() == bytes;
        });
        if (it != idle.end()) {
            auto block = std::move(*it);
            idle.erase(it);
            block->size = bytes;
            return block;
        }
        auto reservation = budget.try_acquire(capacity);
        while (!reservation && !idle.empty()) {
            idle.pop_back();
            reservation = budget.try_acquire(capacity);
        }
        lock.unlock();
        if (!reservation) {
            capacity = bytes;
            reservation = budget.try_acquire(bytes);
            if (!reservation) return std::unexpected(reservation.error());
        }
        try {
            auto block = std::make_unique<BufferBlock>();
            block->reservation = std::move(*reservation);
            block->data = std::make_unique_for_overwrite<std::byte[]>(capacity);
            block->size = bytes;
            return block;
        } catch (const std::bad_alloc&) {
            return std::unexpected(Error{ErrorCode::LimitExceeded, "Buffer allocation failed"});
        }
    }
};

BufferPool::BufferPool(MemoryBudget budget, std::size_t limit)
    : state_(std::make_shared<PoolState>(std::move(budget), limit)) {}
Result<PooledBuffer> BufferPool::acquire(std::size_t bytes) {
    auto block = state_->take(bytes);
    if (!block) return std::unexpected(block.error());
    return PooledBuffer(state_, std::move(*block));
}
void BufferPool::trim() {
    std::lock_guard lock(state_->mutex);
    state_->idle.clear();
}

PooledBuffer::PooledBuffer(std::shared_ptr<PoolState> pool, std::unique_ptr<BufferBlock> block)
    : pool_(std::move(pool)), block_(std::move(block)) {}
PooledBuffer::PooledBuffer(PooledBuffer&&) noexcept = default;
PooledBuffer& PooledBuffer::operator=(PooledBuffer&& other) noexcept {
    if (this != &other) {
        release();
        pool_ = std::move(other.pool_);
        block_ = std::move(other.block_);
    }
    return *this;
}
PooledBuffer::~PooledBuffer() { release(); }
void PooledBuffer::release() noexcept {
    if (block_) {
        std::lock_guard lock(pool_->mutex);
        if (pool_->idle.size() < pool_->limit) pool_->idle.push_back(std::move(block_));
        else block_.reset();
    }
    pool_.reset();
}
std::size_t PooledBuffer::size() const noexcept { return block_ ? block_->size : 0; }
std::size_t PooledBuffer::capacity() const noexcept { return block_ ? block_->reservation.size() : 0; }
std::span<std::byte> PooledBuffer::span() noexcept {
    return {block_ ? block_->data.get() : nullptr, size()};
}
std::span<const std::byte> PooledBuffer::span() const noexcept {
    return {block_ ? block_->data.get() : nullptr, size()};
}
VoidResult PooledBuffer::resize(std::size_t bytes) {
    if (!block_) return std::unexpected(Error{ErrorCode::InvalidArgument, "Released buffer"});
    if (bytes <= capacity()) {
        block_->size = bytes;
        return {};
    }
    auto next = pool_->take(bytes);
    if (!next) return std::unexpected(next.error());
    std::ranges::copy(span(), (*next)->data.get());
    *this = PooledBuffer(pool_, std::move(*next));
    return {};
}
} // namespace assetstudio::core
