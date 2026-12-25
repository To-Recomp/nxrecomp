// Host thread with an explicit stack size (std::thread cannot set one). Guest recursion runs on the
// host stack, so guest threads need far more than the Windows default of 1 MiB.
#pragma once
#include <cstddef>
#include <functional>
#include <memory>

namespace nxrt {

class HostThread {
public:
    HostThread();
    ~HostThread();
    HostThread(const HostThread&) = delete;
    HostThread& operator=(const HostThread&) = delete;
    bool start(size_t stack_bytes, std::function<void()> fn);
    bool joinable() const { return started_ && !done_; }
    bool started() const { return started_; }
    void join();
    void detach();
    // Stop the thread wherever it is (Windows) / interrupt it with SIGUSR2 so that its handler can park it (POSIX).
    void suspend();   // Windows only
    void resume();    // Windows only
    void interrupt(); // POSIX only
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool started_ = false, done_ = false;
};

// Windows: ask for 1 ms timer ticks for this process (the default of 15.6 ms rounds every sleep and timed wait up to the next tick, which breaks a 16.7 ms
// frame cadence) and opt out of the Windows 11 rule that ignores that request for processes without a visible window. No-op elsewhere, and with
// NXRT_DEFAULT_TIMER=1 (to compare against the system default).
void raise_timer_resolution();

} // namespace nxrt
