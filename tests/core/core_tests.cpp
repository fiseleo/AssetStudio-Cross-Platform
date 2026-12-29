#include <gtest/gtest.h>

#include "core/BufferPool.hpp"
#include "core/Error.hpp"
#include "core/Logging.hpp"
#include "core/MemoryBudget.hpp"
#include "core/OsPriority.hpp"
#include "core/SimdDetect.hpp"
#include "core/ThreadPool.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <future>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

namespace core = assetstudio::core;

constexpr std::size_t kPoolBudget = std::size_t{1} << 20;

} // namespace

// ---------------------------------------------------------------------------
// Error / Result
// ---------------------------------------------------------------------------

TEST(ErrorTest, DefaultErrorAndResultValues) {
    core::Error error;
    EXPECT_EQ(error.code, core::ErrorCode::Ok);
    EXPECT_TRUE(error.message.empty());
    EXPECT_TRUE(error.context.empty());
    EXPECT_NE(core::ErrorCode::Ok, core::ErrorCode::InvalidArgument);
    EXPECT_NE(core::ErrorCode::EndOfFile, core::ErrorCode::Overflow);

    static_assert(std::is_same_v<core::Result<int>, std::expected<int, core::Error>>);
    static_assert(std::is_same_v<core::VoidResult, std::expected<void, core::Error>>);

    core::Result<int> value = 7;
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, 7);

    core::VoidResult nothing;
    EXPECT_TRUE(nothing.has_value());
}

TEST(ErrorTest, PropagatesErrorCodeMessageAndContext) {
    core::Result<int> result =
        std::unexpected(core::Error{core::ErrorCode::BoundsError, "out of bounds", "offset 9"});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, core::ErrorCode::BoundsError);
    EXPECT_EQ(result.error().message, "out of bounds");
    EXPECT_EQ(result.error().context, "offset 9");

    core::VoidResult void_result =
        std::unexpected(core::Error{core::ErrorCode::Cancelled, "cancelled", {}});
    ASSERT_FALSE(void_result.has_value());
    EXPECT_EQ(void_result.error().code, core::ErrorCode::Cancelled);
    EXPECT_EQ(void_result.error().message, "cancelled");
    EXPECT_TRUE(void_result.error().context.empty());
}

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

TEST(LoggingTest, InitAndSetLevelUpdateLoggerLevel) {
    core::logging::init(core::logging::Level::debug);
    EXPECT_EQ(core::logging::logger().level(), core::logging::Level::debug);

    core::logging::set_level(core::logging::Level::warn);
    EXPECT_EQ(core::logging::logger().level(), core::logging::Level::warn);

    core::logging::init();
    EXPECT_EQ(core::logging::logger().level(), core::logging::Level::info);
    EXPECT_FALSE(core::logging::logger().name().empty());

    core::logging::set_level(core::logging::Level::off);
    EXPECT_NO_THROW({
        core::logging::trace("trace {}", 1);
        core::logging::debug("debug {}", 2);
        core::logging::info("info {}", 3);
        core::logging::warn("warn {}", 4);
        core::logging::error("error {}", 5);
    });

    core::logging::init();
    EXPECT_EQ(core::logging::logger().level(), core::logging::Level::info);
}

// ---------------------------------------------------------------------------
// MemoryBudget
// ---------------------------------------------------------------------------

TEST(MemoryBudgetTest, TryAcquireTracksUsedAndPeakBytes) {
    core::MemoryBudget budget(1024);
    EXPECT_EQ(budget.max_bytes(), std::size_t{1024});
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{0});

    auto first = budget.try_acquire(300);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->size(), std::size_t{300});
    EXPECT_EQ(budget.used_bytes(), std::size_t{300});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{300});

    auto second = budget.try_acquire(500);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{800});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{800});

    second->release();
    EXPECT_EQ(second->size(), std::size_t{0});
    EXPECT_EQ(budget.used_bytes(), std::size_t{300});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{800});
    second->release(); // idempotent
    EXPECT_EQ(budget.used_bytes(), std::size_t{300});

    auto third = budget.try_acquire(100);
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{400});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{800});

    third->release();
    first->release();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{800});
}

TEST(MemoryBudgetTest, RejectsRequestsBeyondLimit) {
    core::MemoryBudget budget(100);

    auto too_large = budget.try_acquire(101);
    ASSERT_FALSE(too_large.has_value());
    EXPECT_EQ(too_large.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});

    auto first = budget.try_acquire(60);
    ASSERT_TRUE(first.has_value());

    auto over = budget.try_acquire(41);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), std::size_t{60});

    auto rest = budget.try_acquire(40);
    ASSERT_TRUE(rest.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{100});

    auto blocked = budget.try_acquire(1);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), std::size_t{100});
}

TEST(MemoryBudgetTest, ShrinkResizeAndErrors) {
    core::MemoryBudget budget(1000);

    auto reservation = budget.try_acquire(400);
    ASSERT_TRUE(reservation.has_value());

    ASSERT_TRUE(reservation->shrink(250).has_value());
    EXPECT_EQ(reservation->size(), std::size_t{250});
    EXPECT_EQ(budget.used_bytes(), std::size_t{250});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{400});

    auto shrink_up = reservation->shrink(300);
    ASSERT_FALSE(shrink_up.has_value());
    EXPECT_EQ(shrink_up.error().code, core::ErrorCode::InvalidArgument);
    EXPECT_EQ(reservation->size(), std::size_t{250});
    EXPECT_EQ(budget.used_bytes(), std::size_t{250});

    ASSERT_TRUE(reservation->resize(600).has_value());
    EXPECT_EQ(reservation->size(), std::size_t{600});
    EXPECT_EQ(budget.used_bytes(), std::size_t{600});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{600});

    ASSERT_TRUE(reservation->resize(600).has_value()); // no-op
    EXPECT_EQ(budget.used_bytes(), std::size_t{600});

    auto too_big = reservation->resize(1001);
    ASSERT_FALSE(too_big.has_value());
    EXPECT_EQ(too_big.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(reservation->size(), std::size_t{600});
    EXPECT_EQ(budget.used_bytes(), std::size_t{600});

    auto other = budget.try_acquire(400);
    ASSERT_TRUE(other.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{1000});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{1000});

    auto grow_blocked = reservation->resize(601);
    ASSERT_FALSE(grow_blocked.has_value());
    EXPECT_EQ(grow_blocked.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(reservation->size(), std::size_t{600});
    EXPECT_EQ(budget.used_bytes(), std::size_t{1000});

    other->release();
    ASSERT_TRUE(reservation->resize(900).has_value());
    EXPECT_EQ(reservation->size(), std::size_t{900});
    EXPECT_EQ(budget.used_bytes(), std::size_t{900});
    EXPECT_EQ(budget.peak_bytes(), std::size_t{1000});

    ASSERT_TRUE(reservation->shrink(0).has_value());
    EXPECT_EQ(reservation->size(), std::size_t{0});
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});

    reservation->release();
    auto inactive_grow = reservation->resize(10);
    ASSERT_FALSE(inactive_grow.has_value());
    EXPECT_EQ(inactive_grow.error().code, core::ErrorCode::InvalidArgument);
    auto inactive_shrink = reservation->shrink(1);
    ASSERT_FALSE(inactive_shrink.has_value());
    EXPECT_EQ(inactive_shrink.error().code, core::ErrorCode::InvalidArgument);
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(MemoryBudgetTest, MoveSemanticsTransferOwnership) {
    core::MemoryBudget budget(1000);

    auto original = budget.try_acquire(120);
    ASSERT_TRUE(original.has_value());

    core::MemoryReservation moved(std::move(*original));
    EXPECT_EQ(original->size(), std::size_t{0});
    EXPECT_EQ(moved.size(), std::size_t{120});
    EXPECT_EQ(budget.used_bytes(), std::size_t{120});

    auto target = budget.try_acquire(80);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{200});

    *target = std::move(moved);
    EXPECT_EQ(target->size(), std::size_t{120});
    EXPECT_EQ(moved.size(), std::size_t{0});
    EXPECT_EQ(budget.used_bytes(), std::size_t{120});

    core::MemoryReservation empty;
    EXPECT_EQ(empty.size(), std::size_t{0});
    *target = std::move(empty);
    EXPECT_EQ(target->size(), std::size_t{0});
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(MemoryBudgetTest, GlobalBudgetAndSystemRamProbe) {
    auto& global = core::MemoryBudget::global();
    EXPECT_EQ(&global, &core::MemoryBudget::global());
    EXPECT_GT(global.max_bytes(), std::size_t{0});
    EXPECT_LE(global.used_bytes(), global.max_bytes());
    EXPECT_NO_THROW(static_cast<void>(core::detect_system_available_ram()));
}

TEST(MemoryBudgetTest, AcquireHonorsCancelledTokenBeforeWaiting) {
    core::MemoryBudget budget(64);
    core::CancellationToken token;
    EXPECT_TRUE(token.cancel());

    auto result = budget.acquire(32, &token);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, core::ErrorCode::Cancelled);
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(MemoryBudgetTest, AcquireCancelsWhileWaiting) {
    core::MemoryBudget budget(64);
    auto hold = budget.try_acquire(64);
    ASSERT_TRUE(hold.has_value());

    core::CancellationToken token;
    std::promise<void> started;
    auto started_future = started.get_future();
    std::atomic<int> outcome{0};

    std::thread waiter([&] {
        started.set_value();
        auto result = budget.acquire(32, &token);
        if (result.has_value()) {
            outcome.store(1);
        } else {
            outcome.store(result.error().code == core::ErrorCode::Cancelled ? 2 : 3);
        }
    });

    ASSERT_EQ(started_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    token.cancel();
    waiter.join();

    EXPECT_EQ(outcome.load(), 2);
    EXPECT_EQ(budget.used_bytes(), std::size_t{64});
}

TEST(MemoryBudgetTest, AcquireWaitsForRelease) {
    core::MemoryBudget budget(64);
    auto hold = budget.try_acquire(64);
    ASSERT_TRUE(hold.has_value());

    std::promise<void> started;
    auto started_future = started.get_future();
    std::atomic<int> outcome{0};
    std::atomic<std::size_t> granted{0};

    std::thread waiter([&] {
        started.set_value();
        auto result = budget.acquire(32);
        if (result.has_value()) {
            outcome.store(1);
            granted.store(result->size());
        } else {
            outcome.store(2);
        }
    });

    ASSERT_EQ(started_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(outcome.load(), 0);
    EXPECT_EQ(budget.used_bytes(), std::size_t{64});

    hold->release();
    waiter.join();

    EXPECT_EQ(outcome.load(), 1);
    EXPECT_EQ(granted.load(), std::size_t{32});
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(MemoryBudgetTest, ConcurrentAcquireAndReleaseStaysWithinBudget) {
    core::MemoryBudget budget(256);
    constexpr int thread_count = 8;
    constexpr int iterations = 100;
    std::atomic<int> failures{0};

    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int i = 0; i < thread_count; ++i) {
        workers.emplace_back([&] {
            for (int j = 0; j < iterations; ++j) {
                auto result = budget.acquire(64);
                if (!result || result->size() != std::size_t{64}) {
                    failures.fetch_add(1);
                    continue;
                }
                if (budget.used_bytes() > budget.max_bytes()) failures.fetch_add(1);
                std::this_thread::yield();
            }
        });
    }
    for (auto& worker : workers) worker.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
    EXPECT_GE(budget.peak_bytes(), std::size_t{64});
    EXPECT_LE(budget.peak_bytes(), budget.max_bytes());
}

// ---------------------------------------------------------------------------
// BufferPool
// ---------------------------------------------------------------------------

TEST(BufferPoolTest, ReusesBlocksBySizeClass) {
    core::MemoryBudget budget(kPoolBudget);
    core::BufferPool pool(budget, 4);

    auto first = pool.acquire(100);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->size(), std::size_t{100});
    EXPECT_EQ(first->capacity(), std::size_t{128});
    EXPECT_EQ(first->span().size(), std::size_t{100});
    EXPECT_EQ(budget.used_bytes(), std::size_t{128});

    auto* address = first->span().data();
    ASSERT_NE(address, nullptr);
    first->span()[0] = static_cast<std::byte>(0x2A);
    first->release();
    EXPECT_EQ(first->size(), std::size_t{0});
    EXPECT_EQ(first->capacity(), std::size_t{0});
    EXPECT_TRUE(first->span().empty());
    EXPECT_EQ(budget.used_bytes(), std::size_t{128});

    auto second = pool.acquire(120);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->capacity(), std::size_t{128});
    EXPECT_EQ(second->span().data(), address);
    EXPECT_EQ(std::to_integer<unsigned>(second->span()[0]), 0x2Au);
    EXPECT_EQ(budget.used_bytes(), std::size_t{128});

    second->release();
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
    EXPECT_GT(budget.peak_bytes(), std::size_t{0});
}

TEST(BufferPoolTest, ResizeShrinksGrowsAndCopies) {
    core::MemoryBudget budget(kPoolBudget);
    core::BufferPool pool(budget, 4);

    auto buffer = pool.acquire(100);
    ASSERT_TRUE(buffer.has_value());
    ASSERT_EQ(buffer->capacity(), std::size_t{128});
    for (std::size_t i = 0; i < 100; ++i)
        buffer->span()[i] = static_cast<std::byte>(i & std::size_t{0xFF});

    ASSERT_TRUE(buffer->resize(64).has_value());
    EXPECT_EQ(buffer->size(), std::size_t{64});
    EXPECT_EQ(buffer->capacity(), std::size_t{128});
    EXPECT_EQ(buffer->span().size(), std::size_t{64});
    for (std::size_t i = 0; i < 64; ++i)
        EXPECT_EQ(std::to_integer<std::size_t>(buffer->span()[i]), i);

    ASSERT_TRUE(buffer->resize(128).has_value());
    EXPECT_EQ(buffer->size(), std::size_t{128});
    EXPECT_EQ(buffer->capacity(), std::size_t{128});
    for (std::size_t i = 0; i < 128; ++i)
        buffer->span()[i] = static_cast<std::byte>((i + 7) & std::size_t{0xFF});

    auto* old_address = buffer->span().data();
    ASSERT_TRUE(buffer->resize(1000).has_value());
    EXPECT_EQ(buffer->size(), std::size_t{1000});
    EXPECT_EQ(buffer->capacity(), std::size_t{1024});
    EXPECT_NE(buffer->span().data(), old_address);
    for (std::size_t i = 0; i < 128; ++i)
        EXPECT_EQ(std::to_integer<std::size_t>(buffer->span()[i]),
                  (i + 7) & std::size_t{0xFF});

    buffer->release();
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(BufferPoolTest, ResizeFailureKeepsOriginalBuffer) {
    core::MemoryBudget budget(256);
    core::BufferPool pool(budget, 4);

    auto buffer = pool.acquire(200);
    ASSERT_TRUE(buffer.has_value());
    EXPECT_EQ(buffer->capacity(), std::size_t{256});
    buffer->span()[0] = static_cast<std::byte>(0x7F);

    auto result = buffer->resize(257);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(buffer->size(), std::size_t{200});
    EXPECT_EQ(buffer->capacity(), std::size_t{256});
    EXPECT_EQ(std::to_integer<unsigned>(buffer->span()[0]), 0x7Fu);
    EXPECT_EQ(budget.used_bytes(), std::size_t{256});
}

TEST(BufferPoolTest, ReleasedBufferRejectsResize) {
    core::MemoryBudget budget(1024);
    core::BufferPool pool(budget, 4);

    auto buffer = pool.acquire(64);
    ASSERT_TRUE(buffer.has_value());
    buffer->release();

    auto result = buffer->resize(64);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, core::ErrorCode::InvalidArgument);
    EXPECT_EQ(buffer->size(), std::size_t{0});
    EXPECT_EQ(buffer->capacity(), std::size_t{0});
    buffer->release(); // idempotent
}

TEST(BufferPoolTest, IntegratesWithMemoryBudgetAndEvictsIdleBlocks) {
    core::MemoryBudget budget(1024);
    core::BufferPool pool(budget, 4);

    auto too_large = pool.acquire(1025);
    ASSERT_FALSE(too_large.has_value());
    EXPECT_EQ(too_large.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});

    auto first = pool.acquire(512);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->capacity(), std::size_t{512});
    EXPECT_EQ(budget.used_bytes(), std::size_t{512});
    first->release();
    EXPECT_EQ(budget.used_bytes(), std::size_t{512}); // idle blocks stay charged

    auto second = pool.acquire(1024);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->capacity(), std::size_t{1024});
    EXPECT_EQ(budget.used_bytes(), std::size_t{1024});
    second->release();
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});

    auto one = pool.acquire(300);
    ASSERT_TRUE(one.has_value());
    auto two = pool.acquire(100);
    ASSERT_TRUE(two.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{640});

    auto three = pool.acquire(512);
    ASSERT_FALSE(three.has_value());
    EXPECT_EQ(three.error().code, core::ErrorCode::LimitExceeded);
    EXPECT_EQ(budget.used_bytes(), std::size_t{640});

    one->release();
    two->release();
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(BufferPoolTest, RespectsMaxCachedBlocks) {
    core::MemoryBudget budget(1024);
    core::BufferPool pool(budget, 1);

    auto a = pool.acquire(100);
    auto b = pool.acquire(100);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(a->capacity(), std::size_t{128});
    EXPECT_EQ(b->capacity(), std::size_t{128});
    EXPECT_EQ(budget.used_bytes(), std::size_t{256});

    a->release();
    EXPECT_EQ(budget.used_bytes(), std::size_t{256});
    b->release();
    EXPECT_EQ(budget.used_bytes(), std::size_t{128}); // second idle block was dropped

    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(BufferPoolTest, MoveTransfersOwnership) {
    core::MemoryBudget budget(1024);
    core::BufferPool pool(budget, 4);

    auto source = pool.acquire(100);
    ASSERT_TRUE(source.has_value());
    auto* address = source->span().data();

    core::PooledBuffer moved(std::move(*source));
    EXPECT_EQ(source->size(), std::size_t{0});
    EXPECT_EQ(source->capacity(), std::size_t{0});
    EXPECT_EQ(moved.size(), std::size_t{100});
    EXPECT_EQ(moved.span().data(), address);
    EXPECT_EQ(budget.used_bytes(), std::size_t{128});

    auto target = pool.acquire(65);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(budget.used_bytes(), std::size_t{256});

    *target = std::move(moved);
    EXPECT_EQ(target->size(), std::size_t{100});
    EXPECT_EQ(moved.size(), std::size_t{0});
    EXPECT_EQ(budget.used_bytes(), std::size_t{256});

    target->release();
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
}

TEST(BufferPoolTest, ConcurrentAcquireUseAndRelease) {
    core::MemoryBudget budget(kPoolBudget);
    core::BufferPool pool(budget, 16);
    constexpr int thread_count = 8;
    constexpr int iterations = 100;
    std::atomic<int> failures{0};

    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int t = 0; t < thread_count; ++t) {
        workers.emplace_back([&pool, &failures, t] {
            for (int i = 0; i < iterations; ++i) {
                const std::size_t requested =
                    std::size_t{64} +
                    (static_cast<std::size_t>(t + i) % std::size_t{5}) * std::size_t{64};
                auto buffer = pool.acquire(requested);
                if (!buffer || buffer->size() != requested ||
                    buffer->span().size() != requested) {
                    failures.fetch_add(1);
                    continue;
                }
                const auto tag = static_cast<std::byte>(
                    (static_cast<unsigned>(t) * 31u + static_cast<unsigned>(i)) & 0xFFu);
                buffer->span()[0] = tag;
                buffer->span()[requested - 1] = tag;
                if (buffer->span()[0] != tag || buffer->span()[requested - 1] != tag)
                    failures.fetch_add(1);
                buffer->release();
            }
        });
    }
    for (auto& worker : workers) worker.join();

    EXPECT_EQ(failures.load(), 0);
    pool.trim();
    EXPECT_EQ(budget.used_bytes(), std::size_t{0});
    EXPECT_LE(budget.peak_bytes(), budget.max_bytes());
}

// ---------------------------------------------------------------------------
// ThreadPool / TaskScheduler / CancellationToken
// ---------------------------------------------------------------------------

TEST(ThreadPoolTest, RunsTasksAndReturnsFutures) {
    core::ThreadPool pool(4, 64);
    EXPECT_EQ(pool.worker_count(), std::size_t{4});
    EXPECT_EQ(pool.queue_size(), std::size_t{0});

    std::vector<std::future<int>> futures;
    futures.reserve(32);
    for (int i = 0; i < 32; ++i)
        futures.push_back(pool.submit([](int value) { return value * 2; }, i));

    for (int i = 0; i < 32; ++i) {
        auto& future = futures[static_cast<std::size_t>(i)];
        ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        EXPECT_EQ(future.get(), i * 2);
    }
    pool.drain();
    EXPECT_EQ(pool.queue_size(), std::size_t{0});
}

TEST(ThreadPoolTest, NeverExceedsBoundedWorkerCount) {
    core::ThreadPool pool(3, 128);
    EXPECT_EQ(pool.worker_count(), std::size_t{3});

    std::atomic<int> active{0};
    std::atomic<int> max_active{0};
    std::mutex id_mutex;
    std::set<std::thread::id> ids;
    std::vector<std::future<void>> futures;
    futures.reserve(48);

    for (int i = 0; i < 48; ++i) {
        futures.push_back(pool.submit([&] {
            const int now = active.fetch_add(1) + 1;
            int observed = max_active.load();
            while (observed < now && !max_active.compare_exchange_weak(observed, now)) {}
            {
                std::lock_guard lock(id_mutex);
                ids.insert(std::this_thread::get_id());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            active.fetch_sub(1);
        }));
    }
    for (auto& future : futures) future.get();

    EXPECT_GE(max_active.load(), 1);
    EXPECT_LE(max_active.load(), 3);
    {
        std::lock_guard lock(id_mutex);
        EXPECT_LE(ids.size(), std::size_t{3});
        EXPECT_GT(ids.size(), std::size_t{0});
    }
    pool.drain();
}

TEST(ThreadPoolTest, SingleWorkerSupportsNestedSubmit) {
    core::ThreadPool pool(1, 8);
    auto outer = pool.submit([&pool] {
        auto inner = pool.submit([] { return 42; });
        return inner.get() + 1;
    });
    ASSERT_EQ(outer.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(outer.get(), 43);
    pool.drain();
}

TEST(ThreadPoolTest, RejectsZeroQueueLimit) {
    EXPECT_THROW(static_cast<void>(core::ThreadPool(1, 0)), std::invalid_argument);
}

TEST(ThreadPoolTest, ShutdownJoinsAcceptedTasksAndRejectsNewWork) {
    core::ThreadPool pool(2, 16);
    auto future = pool.submit([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return 7;
    });
    pool.shutdown();
    ASSERT_EQ(future.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    EXPECT_EQ(future.get(), 7);
    pool.shutdown(); // idempotent
    EXPECT_EQ(pool.queue_size(), std::size_t{0});
    EXPECT_THROW((void)pool.submit([] { return 1; }), std::runtime_error);
}

TEST(CancellationTokenTest, CancelIsOneShotAndInvokesCallbacks) {
    core::CancellationToken token;
    EXPECT_FALSE(token.is_cancelled());
    EXPECT_FALSE(token.token().stop_requested());

    std::atomic<int> callbacks{0};
    {
        auto registration = token.on_cancel([&] { callbacks.fetch_add(1); });
        EXPECT_TRUE(token.cancel());
        EXPECT_TRUE(token.is_cancelled());
        EXPECT_TRUE(token.token().stop_requested());
        EXPECT_EQ(callbacks.load(), 1);
        EXPECT_FALSE(token.cancel());
        EXPECT_EQ(callbacks.load(), 1);
    }

    [[maybe_unused]] auto late = token.on_cancel([&] { callbacks.fetch_add(10); });
    EXPECT_EQ(callbacks.load(), 11);
}

TEST(CancellationTokenTest, WaitUnblocksAfterCancel) {
    core::CancellationToken token;
    std::atomic<bool> returned{false};
    std::thread waiter([&] {
        token.wait();
        returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_FALSE(returned.load());
    token.cancel();
    waiter.join();
    EXPECT_TRUE(returned.load());
}

TEST(CancellationTokenTest, WaitReturnsImmediatelyWhenAlreadyCancelled) {
    core::CancellationToken token;
    token.cancel();
    token.wait();
    EXPECT_TRUE(token.is_cancelled());
}

TEST(TaskSchedulerTest, RunsSeparateCpuAndIoPools) {
    core::TaskScheduler scheduler(2, 3);
    EXPECT_EQ(scheduler.cpu().worker_count(), std::size_t{2});
    EXPECT_EQ(scheduler.io().worker_count(), std::size_t{3});

    auto cpu_value = scheduler.cpu().submit([] { return 11; });
    auto io_value = scheduler.io().submit([] { return 22; });
    ASSERT_EQ(cpu_value.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(io_value.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(cpu_value.get(), 11);
    EXPECT_EQ(io_value.get(), 22);

    std::mutex id_mutex;
    std::set<std::thread::id> cpu_ids;
    std::set<std::thread::id> io_ids;
    std::vector<std::future<void>> tasks;
    tasks.reserve(16);
    for (int i = 0; i < 8; ++i) {
        tasks.push_back(scheduler.cpu().submit([&] {
            std::lock_guard lock(id_mutex);
            cpu_ids.insert(std::this_thread::get_id());
        }));
        tasks.push_back(scheduler.io().submit([&] {
            std::lock_guard lock(id_mutex);
            io_ids.insert(std::this_thread::get_id());
        }));
    }
    for (auto& task : tasks) task.get();
    scheduler.cpu().drain();
    scheduler.io().drain();

    bool overlap = false;
    for (const auto& id : cpu_ids) overlap = overlap || (io_ids.count(id) != 0);
    EXPECT_FALSE(overlap);
    EXPECT_FALSE(cpu_ids.empty());
    EXPECT_FALSE(io_ids.empty());
    EXPECT_LE(cpu_ids.size(), std::size_t{2});
    EXPECT_LE(io_ids.size(), std::size_t{3});
}

TEST(TaskSchedulerTest, ForwardsProgressToCallback) {
    std::mutex mutex;
    std::vector<core::Progress> seen;
    core::TaskScheduler scheduler(1, 1, [&](const core::Progress& progress) {
        std::lock_guard lock(mutex);
        seen.push_back(progress);
    });

    scheduler.report(core::Progress{std::size_t{1}, std::size_t{10}, "scan"});
    scheduler.report(core::Progress{std::size_t{10}, std::size_t{10}, "done"});

    std::lock_guard lock(mutex);
    ASSERT_EQ(seen.size(), std::size_t{2});
    EXPECT_EQ(seen[0].completed, std::size_t{1});
    EXPECT_EQ(seen[0].total, std::size_t{10});
    EXPECT_EQ(seen[0].stage, "scan");
    EXPECT_EQ(seen[1].completed, std::size_t{10});
    EXPECT_EQ(seen[1].total, std::size_t{10});
    EXPECT_EQ(seen[1].stage, "done");
}

TEST(TaskSchedulerTest, ReportIsThreadSafe) {
    std::atomic<int> calls{0};
    core::TaskScheduler scheduler(1, 1, [&](const core::Progress&) { calls.fetch_add(1); });
    constexpr int thread_count = 4;
    constexpr int reports_per_thread = 25;
    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int i = 0; i < thread_count; ++i) {
        workers.emplace_back([&] {
            for (int j = 0; j < reports_per_thread; ++j)
                scheduler.report(
                    core::Progress{std::size_t{0}, std::size_t{0}, "concurrent"});
        });
    }
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(calls.load(), thread_count * reports_per_thread);
}

TEST(TaskSchedulerTest, ReportWithoutCallbackIsNoOp) {
    core::TaskScheduler scheduler(1, 1);
    EXPECT_NO_THROW(
        scheduler.report(core::Progress{std::size_t{0}, std::size_t{1}, "noop"}));
}

// ---------------------------------------------------------------------------
// OsPriority
// ---------------------------------------------------------------------------

TEST(OsPriorityTest, CallsAreNoexceptAndSafe) {
    static_assert(std::is_same_v<decltype(core::set_current_thread_low_priority()), bool>);
    static_assert(std::is_same_v<decltype(core::set_process_low_priority()), bool>);
    static_assert(noexcept(core::set_current_thread_low_priority()));
    static_assert(noexcept(core::set_process_low_priority()));
    EXPECT_NO_THROW(static_cast<void>(core::set_current_thread_low_priority()));
    EXPECT_NO_THROW(static_cast<void>(core::set_process_low_priority()));
}

// ---------------------------------------------------------------------------
// SimdDetect
// ---------------------------------------------------------------------------

TEST(SimdDetectTest, FlagsAreConsistentWithActiveName) {
    static_assert(std::is_same_v<decltype(core::has_sse42()), bool>);
    static_assert(std::is_same_v<decltype(core::has_avx2()), bool>);
    static_assert(std::is_same_v<decltype(core::has_neon()), bool>);
    static_assert(std::is_same_v<decltype(core::active_simd_name()), std::string_view>);
    static_assert(noexcept(core::has_sse42()));
    static_assert(noexcept(core::has_avx2()));
    static_assert(noexcept(core::has_neon()));
    static_assert(noexcept(core::active_simd_name()));

    const bool sse42_a = core::has_sse42();
    const bool sse42_b = core::has_sse42();
    const bool avx2_a = core::has_avx2();
    const bool avx2_b = core::has_avx2();
    const bool neon_a = core::has_neon();
    const bool neon_b = core::has_neon();
    EXPECT_EQ(sse42_a, sse42_b);
    EXPECT_EQ(avx2_a, avx2_b);
    EXPECT_EQ(neon_a, neon_b);

    const std::string_view name = core::active_simd_name();
    EXPECT_FALSE(name.empty());
    EXPECT_EQ(name, core::active_simd_name());
    if (avx2_a) {
        EXPECT_EQ(name, "AVX2");
    } else if (sse42_a) {
        EXPECT_EQ(name, "SSE4.2");
    } else if (neon_a) {
        EXPECT_EQ(name, "NEON");
    } else {
        EXPECT_EQ(name, "Scalar");
    }
}
