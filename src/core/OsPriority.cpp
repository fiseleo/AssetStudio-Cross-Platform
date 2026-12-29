#include "core/OsPriority.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#ifdef __linux__
#include <cerrno>
#include <charconv>
#include <cstring>
#include <dirent.h>
#include <linux/ioprio.h>
#include <sys/syscall.h>
#endif
#endif

namespace assetstudio::core {
#ifdef __linux__
static bool lower(pid_t tid) {
    const auto id = static_cast<id_t>(tid);
    // Do not raise the priority of a thread that is already running at nice 11..19.
    bool cpu = getpriority(PRIO_PROCESS, id) >= 10 || setpriority(PRIO_PROCESS, id, 10) == 0;
    if (!cpu && errno == ESRCH) return true; // Exited during enumeration.
    auto io = syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, tid, IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0));
    if (io < 0)
        io = syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, tid, IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, 7));
    return cpu && (io == 0 || errno == ESRCH);
}
#endif

bool set_current_thread_low_priority() noexcept {
#ifdef _WIN32
    return SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) ||
           SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
    return lower(static_cast<pid_t>(syscall(SYS_gettid)));
#elif defined(__APPLE__)
    return setpriority(PRIO_DARWIN_THREAD, 0, PRIO_DARWIN_BG) == 0;
#else
    return setpriority(PRIO_PROCESS, 0, 10) == 0;
#endif
}
bool set_process_low_priority() noexcept {
#ifdef _WIN32
    return SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS) != 0;
#elif defined(__linux__)
    // Linux applies both policies per task. New threads inherit their creator's settings.
    auto* tasks = opendir("/proc/self/task");
    if (!tasks) return lower(getpid());
    bool ok = true;
    for (;;) {
        errno = 0;
        auto* entry = readdir(tasks);
        if (!entry) {
            if (errno) ok = false;
            break;
        }
        const char* name = entry->d_name;
        pid_t tid{};
        const auto parsed = std::from_chars(name, name + std::strlen(name), tid);
        if (parsed.ec == std::errc{} && *parsed.ptr == '\0' && !lower(tid)) ok = false;
    }
    closedir(tasks);
    return ok;
#else
    return setpriority(PRIO_PROCESS, 0, 10) == 0;
#endif
}
} // namespace assetstudio::core
