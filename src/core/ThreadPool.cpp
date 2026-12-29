#include "core/ThreadPool.hpp"
#include <algorithm>
#include <latch>
#include <stdexcept>

namespace assetstudio::core {
namespace {
thread_local ThreadPool* current_pool = nullptr;
}

void CancellationToken::wait() const {
    std::latch done(1);
    auto registration = on_cancel([&] { done.count_down(); });
    done.wait();
}

ThreadPool::ThreadPool(std::size_t workers, std::size_t queue_limit) : limit_(queue_limit) {
    if (!limit_) throw std::invalid_argument("queue_limit must be positive");
    if (!workers) workers = std::max(1u, std::thread::hardware_concurrency());
    workers_.reserve(workers);
    try {
        while (workers_.size() < workers)
            workers_.emplace_back([this] { run(); });
    } catch (...) {
        shutdown();
        throw;
    }
}

ThreadPool::~ThreadPool() { shutdown(); }

void ThreadPool::enqueue(Task task) {
    std::unique_lock lock(mutex_);
    // Inline nested work so even a single worker can wait on its child.
    if (current_pool == this && !stopping_) {
        lock.unlock();
        task();
        return;
    }
    space_.wait(lock, [&] { return stopping_ || queue_.size() < limit_; });
    if (stopping_) throw std::runtime_error("thread pool shut down");
    queue_.push_back(std::move(task));
    ready_.notify_one();
}

void ThreadPool::run() {
    current_pool = this;
    std::unique_lock lock(mutex_);
    for (;;) {
        ready_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) return;
        Task task = std::move(queue_.front());
        queue_.pop_front();
        ++active_;
        space_.notify_one();
        lock.unlock();
        task();
        task = nullptr;
        lock.lock();
        if (--active_ == 0 && queue_.empty()) idle_.notify_all();
    }
}

std::size_t ThreadPool::queue_size() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

void ThreadPool::drain() {
    if (current_pool == this) throw std::logic_error("worker cannot drain its pool");
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !active_ && queue_.empty(); });
}

void ThreadPool::shutdown() {
    if (current_pool == this) throw std::logic_error("worker cannot join itself");
    std::call_once(joined_, [&] {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_all();
        space_.notify_all();
        for (auto& worker : workers_) worker.join();
    });
}

TaskScheduler::TaskScheduler(std::size_t cpu_workers, std::size_t io_workers,
                             ProgressCallback callback, std::size_t limit)
    : callback_(std::move(callback)), cpu_(cpu_workers, limit), io_(io_workers, limit) {}

TaskScheduler::~TaskScheduler() {
    cpu_.drain();
    io_.drain();
    cpu_.shutdown();
    io_.shutdown();
}

void TaskScheduler::report(const Progress& progress) const {
    std::lock_guard lock(callback_mutex_);
    if (callback_) callback_(progress);
}
} // namespace assetstudio::core
