#pragma once
#include "core/MemoryBudget.hpp"
#include <span>

namespace assetstudio::core {
struct PoolState;
struct BufferBlock;
class PooledBuffer {
public:
    ~PooledBuffer();
    PooledBuffer(PooledBuffer&&) noexcept;
    PooledBuffer& operator=(PooledBuffer&&) noexcept;
    std::span<std::byte> span() noexcept;
    std::span<const std::byte> span() const noexcept;
    std::size_t size() const noexcept;
    std::size_t capacity() const noexcept;
    VoidResult resize(std::size_t size);
    void release() noexcept;
private:
    friend class BufferPool;
    PooledBuffer(std::shared_ptr<PoolState>, std::unique_ptr<BufferBlock>);
    std::shared_ptr<PoolState> pool_;
    std::unique_ptr<BufferBlock> block_;
};

class BufferPool {
public:
    explicit BufferPool(MemoryBudget budget = MemoryBudget::global(), std::size_t max_cached = 16);
    // Idle blocks remain charged until reused, trimmed or evicted under pressure.
    Result<PooledBuffer> acquire(std::size_t bytes);
    void trim();
private:
    std::shared_ptr<PoolState> state_;
};
} // namespace assetstudio::core
