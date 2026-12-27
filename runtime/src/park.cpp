#include "nxrt/park.hpp"
#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <pthread.h>
#endif

namespace nxrt {

#if defined(_WIN32)
ThreadPark::ThreadPark() = default;
ThreadPark::~ThreadPark() = default;

void ThreadPark::park() {
    std::unique_lock<std::mutex> lk(m_);
    parked.store(true);
    cv_.wait(lk, [this] { return !requested.load(); });
    parked.store(false);
}
void ThreadPark::release() {
    { std::lock_guard<std::mutex> lk(m_); requested.store(false); }
    cv_.notify_all();
}
void install_park_handler(ThreadPark* (*)()) {}
#else
ThreadPark::ThreadPark() { sem_init(&sem_, 0, 0); }
ThreadPark::~ThreadPark() { sem_destroy(&sem_); }

// Only async-signal-safe calls: atomics, pthread_sigmask and sem_wait.
void ThreadPark::park() {
    // The pause signal stays blocked: a handler run between the test of `requested` and sem_wait would park on top of this call, take the
    // only post of release(), and leave this call asleep for ever.
    sigset_t pause, old;
    sigemptyset(&pause);
    sigaddset(&pause, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &pause, &old);
    do {
        parked.store(true);
        while (requested.load()) sem_wait(&sem_);   // EINTR: the loop re-tests the request
        parked.store(false);
    } while (requested.load());   // paused again before `parked` was cleared: that pauser believes the thread is parked
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
}
void ThreadPark::release() {
    requested.store(false);
    sem_post(&sem_);   // a surplus post only makes a later park() re-test its request once
}

namespace {
ThreadPark* (*g_current)() = nullptr;
void on_pause_signal(int) {
    int saved = errno;
    ThreadPark* p = g_current ? g_current() : nullptr;
    // Inside the run-time the thread may hold host locks: it parks when it leaves (ThreadPark::Scope).
    if (p && p->requested.load() && p->depth.load() == 0) p->park();
    errno = saved;
}
}

void install_park_handler(ThreadPark* (*current)()) {
    g_current = current;
    struct sigaction sa{};
    sa.sa_handler = on_pause_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR2, &sa, nullptr);
}
#endif

} // namespace nxrt
