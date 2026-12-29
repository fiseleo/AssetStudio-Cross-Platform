#pragma once
#include "core/ThreadPool.hpp"
#include <memory>

namespace assetstudio::gui {
enum class JobStatus { Queued, Running, Completed, Cancelled, Failed };
struct JobInfo {
    uint64_t id;
    std::string label;
    double progress = 0;
    JobStatus status = JobStatus::Queued;
    std::string error;
};
class GuiTaskManager {
  public:
    using Report = std::function<void(double, std::string)>;
    using Job = std::function<void(const core::CancellationToken &, const Report &)>;
    explicit GuiTaskManager(size_t workers = 1, size_t max_entries = 1000);
    ~GuiTaskManager();
    uint64_t submit(std::string label, Job job);
    bool cancel(uint64_t id);
    void wait() { pool_.drain(); }
    std::vector<JobInfo> history() const;
    void log(std::string message);
    std::vector<std::string> logs() const;
  private:
    struct Entry {
        JobInfo info;
        core::CancellationToken token;
        bool cancelling = false;
    };
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<Entry>> jobs_;
    std::deque<std::string> logs_;
    size_t capacity_;
    core::ThreadPool pool_;
};
}
