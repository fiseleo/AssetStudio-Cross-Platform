#include "GuiTaskManager.hpp"
#include "core/Error.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace assetstudio::gui {
GuiTaskManager::GuiTaskManager(size_t workers, size_t max_entries)
    : capacity_(max_entries), pool_(workers) {}

GuiTaskManager::~GuiTaskManager() {
    for (auto &job : jobs_)
        cancel(job->info.id);
    pool_.shutdown();
}

uint64_t GuiTaskManager::submit(std::string label, Job job) {
    auto entry = std::make_shared<Entry>();
    {
        std::lock_guard lock(mutex_);
        entry->info = {jobs_.size() + 1, std::move(label), 0, JobStatus::Queued, {}};
        jobs_.push_back(entry);
    }
    pool_.submit([this, entry, work = std::move(job)] {
        auto &info = entry->info;
        auto &token = entry->token;
        {
            std::lock_guard lock(mutex_);
            if (entry->cancelling) {
                info.status = JobStatus::Cancelled;
                return;
            }
            info.status = JobStatus::Running;
        }
        std::optional<std::string> error;
        try {
            work(token, [this, entry](double fraction, std::string stage) {
                std::lock_guard lock(mutex_);
                if (std::isfinite(fraction))
                    entry->info.progress = std::clamp(fraction, 0., 1.);
                if (!stage.empty())
                    entry->info.label = std::move(stage);
            });
        } catch (const core::Error &e) {
            error = e.message;
        } catch (const std::exception &e) {
            error = e.what();
        } catch (...) {
            error = "Unknown exception";
        }
        std::lock_guard lock(mutex_);
        if (entry->cancelling)
            info.status = JobStatus::Cancelled;
        else if (error) {
            info.status = JobStatus::Failed;
            info.error = error->empty() ? "Unknown error" : std::move(*error);
        } else {
            info.progress = 1;
            info.status = JobStatus::Completed;
        }
    });
    return entry->info.id;
}

bool GuiTaskManager::cancel(uint64_t id) {
    std::unique_lock lock(mutex_);
    if (!id || id > jobs_.size())
        return false;
    auto entry = jobs_[id - 1];
    auto status = entry->info.status;
    if (entry->cancelling || (status != JobStatus::Queued && status != JobStatus::Running))
        return false;
    entry->cancelling = true;
    lock.unlock(); // stop callbacks may call back into the manager
    return entry->token.cancel();
}

std::vector<JobInfo> GuiTaskManager::history() const {
    std::lock_guard lock(mutex_);
    std::vector<JobInfo> result;
    result.reserve(jobs_.size());
    for (auto &entry : jobs_)
        result.push_back(entry->info);
    return result;
}

void GuiTaskManager::log(std::string message) {
    std::lock_guard lock(mutex_);
    if (capacity_) {
        if (logs_.size() == capacity_)
            logs_.pop_front();
        logs_.push_back(std::move(message));
    }
}

std::vector<std::string> GuiTaskManager::logs() const {
    std::lock_guard lock(mutex_);
    return {logs_.begin(), logs_.end()};
}
}
