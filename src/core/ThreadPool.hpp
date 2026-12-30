#pragma once
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace assetstudio::core {
// stop_source provides atomic, one-shot cancellation and synchronized callbacks.
class CancellationToken {
    std::stop_source source_;
public:
    bool cancel() noexcept { return source_.request_stop(); }
    bool is_cancelled() const noexcept { return source_.stop_requested(); }
    std::stop_token token() const noexcept { return source_.get_token(); }
    // Keep the returned registration alive for the desired callback lifetime.
    template<class F> [[nodiscard]] auto on_cancel(F callback) const {
        return std::stop_callback<F>(token(), std::move(callback));
    }
    void wait() const;
};

class ThreadPool {
public:
    explicit ThreadPool(std::size_t workers = 0, std::size_t queue_limit = 1024);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    template<class F, class... Args>
    auto submit(F&& fn, Args&&... args) {
        using R = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;
        std::packaged_task<R()> task(
            [f = std::forward<F>(fn), ...a = std::forward<Args>(args)]() mutable -> R {
                return std::invoke(std::move(f), std::move(a)...);
            });
        auto future = task.get_future();
        enqueue(std::move(task));
        return future;
    }

    void drain();
    void shutdown(); // Reject new work and join after all accepted tasks finish.
    std::size_t worker_count() const noexcept { return workers_.size(); }
    std::size_t queue_size() const;
private:
#if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
    using Task = std::move_only_function<void()>;
#else
    class Task {
        struct Concept {
            virtual ~Concept() = default;
            virtual void invoke() = 0;
        };
        template<class F>
        struct Model final : Concept {
            F fn;
            explicit Model(F f) : fn(std::move(f)) {}
            void invoke() override { fn(); }
        };
        std::unique_ptr<Concept> impl_;
    public:
        Task() = default;
        Task(std::nullptr_t) noexcept {}
        template<class F>
            requires(!std::same_as<std::remove_cvref_t<F>, Task>)
        Task(F&& f) : impl_(std::make_unique<Model<std::decay_t<F>>>(std::forward<F>(f))) {}
        Task(Task&&) noexcept = default;
        Task& operator=(Task&&) noexcept = default;
        Task& operator=(std::nullptr_t) noexcept {
            impl_.reset();
            return *this;
        }
        void operator()() { impl_->invoke(); }
        explicit operator bool() const noexcept { return static_cast<bool>(impl_); }
    };
#endif
    void enqueue(Task task);
    void run();
    mutable std::mutex mutex_;
    std::condition_variable ready_, space_, idle_;
    std::deque<Task> queue_;
    std::size_t limit_, active_ = 0;
    bool stopping_ = false;
    std::once_flag joined_;
    std::vector<std::thread> workers_;
};

struct Progress {
    std::size_t completed = 0, total = 0;
    std::string stage;
};
using ProgressCallback = std::function<void(const Progress&)>;

class TaskScheduler {
public:
    explicit TaskScheduler(std::size_t cpu_workers = 0, std::size_t io_workers = 2,
                           ProgressCallback callback = {}, std::size_t queue_limit = 1024);
    ~TaskScheduler();
    ThreadPool& cpu() noexcept { return cpu_; }
    ThreadPool& io() noexcept { return io_; }
    void report(const Progress& progress) const;
private:
    ProgressCallback callback_;
    mutable std::recursive_mutex callback_mutex_;
    ThreadPool cpu_, io_;
};
} // namespace assetstudio::core
