#include "nxrt/hostthread.hpp"
#include <cstdlib>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#include <csignal>
#endif

namespace nxrt {

struct HostThread::Impl {
#if defined(_WIN32)
    HANDLE h = nullptr;
#else
    pthread_t t{};
#endif
};

namespace {
struct Start { std::function<void()> fn; };
#if defined(_WIN32)
unsigned __stdcall tramp(void* p) { std::unique_ptr<Start> s(static_cast<Start*>(p)); s->fn(); return 0; }
#else
void* tramp(void* p) { std::unique_ptr<Start> s(static_cast<Start*>(p)); s->fn(); return nullptr; }
#endif
}

bool HostThread::start(size_t stack, std::function<void()> fn) {
    impl_ = std::make_unique<Impl>();
    auto* s = new Start{std::move(fn)};
#if defined(_WIN32)
    uintptr_t h = _beginthreadex(nullptr, unsigned(stack), tramp, s, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) { delete s; return false; }
    impl_->h = reinterpret_cast<HANDLE>(h);
#else
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    int r = pthread_create(&impl_->t, &a, tramp, s);
    pthread_attr_destroy(&a);
    if (r != 0) { delete s; return false; }
#endif
    started_ = true;
    return true;
}

void HostThread::join() {
    if (!started_ || done_) return;
#if defined(_WIN32)
    WaitForSingleObject(impl_->h, INFINITE); CloseHandle(impl_->h);
#else
    pthread_join(impl_->t, nullptr);
#endif
    done_ = true;
}

void HostThread::detach() {
    if (!started_ || done_) return;
#if defined(_WIN32)
    CloseHandle(impl_->h);
#else
    pthread_detach(impl_->t);
#endif
    done_ = true;
}

void HostThread::suspend() {
#if defined(_WIN32)
    if (impl_ && impl_->h) SuspendThread(impl_->h);
#endif
}
void HostThread::resume() {
#if defined(_WIN32)
    if (impl_ && impl_->h) ResumeThread(impl_->h);
#endif
}
void HostThread::interrupt() {
#if !defined(_WIN32)
    if (impl_) pthread_kill(impl_->t, SIGUSR2);
#endif
}

void raise_timer_resolution() {
#if defined(_WIN32)
    if (const char* d = std::getenv("NXRT_DEFAULT_TIMER")) if (d[0] == '1') return;
    // winmm and the newer kernel32 entry are looked up at run time: nothing to link, and older systems simply lack the second one.
    if (HMODULE mm = LoadLibraryA("winmm.dll")) {
        using TimeBeginPeriod = UINT(WINAPI*)(UINT);
        if (auto f = reinterpret_cast<TimeBeginPeriod>(reinterpret_cast<void*>(GetProcAddress(mm, "timeBeginPeriod")))) f(1);
    }
    struct PowerThrottling { ULONG Version, ControlMask, StateMask; } st{1, 0x4 /* PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION */, 0};
    using SetProcInfo = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
    if (auto f = reinterpret_cast<SetProcInfo>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"))))
        f(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof st);
#endif
}

HostThread::HostThread() = default;
HostThread::~HostThread() { if (started_ && !done_) detach(); }

} // namespace nxrt
