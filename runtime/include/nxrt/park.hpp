// Thread suspension (svcSetThreadActivity / svcGetThreadContext3). A guest thread runs recompiled code on a host thread and has no safe points,
// so it is stopped where it is only while it is outside the run-time. While it is inside the run-time (a supervisor call, a host function) it
// may hold host locks: it is then paused logically, and parks itself when it leaves the run-time. Either way the guest registers in its Ctx
// are stable once the pause is acknowledged.
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#if !defined(_WIN32)
#include <semaphore.h>
#endif

namespace nxrt {

class ThreadPark {
public:
    ThreadPark();
    ~ThreadPark();
    ThreadPark(const ThreadPark&) = delete;
    ThreadPark& operator=(const ThreadPark&) = delete;

    std::atomic<int> depth{0};            // > 0 while the thread is inside the run-time
    std::atomic<bool> requested{false};   // a pause was asked for and not yet lifted
    std::atomic<bool> parked{false};      // the thread waits in park()
    bool os_suspended = false;            // Windows: the host thread is suspended by SuspendThread (pauser side only)

    void park();      // block while `requested` (called by the thread itself, with no host lock held)
    void release();   // lift the request and wake the thread

    // Brackets a stay inside the run-time; leaving it parks the thread when a pause is pending.
    struct Scope {
        explicit Scope(ThreadPark& p) : p_(p) { p_.depth.fetch_add(1); }
        ~Scope() { p_.depth.fetch_sub(1); if (p_.requested.load()) p_.park(); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    private:
        ThreadPark& p_;
    };

private:
#if defined(_WIN32)
    std::mutex m_;
    std::condition_variable cv_;
#else
    sem_t sem_;
#endif
};

// POSIX: installs the SIGUSR2 handler that parks the interrupted thread (no-op on Windows). `current` yields the calling guest thread's park state.
void install_park_handler(ThreadPark* (*current)());

} // namespace nxrt
