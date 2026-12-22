// Test fixture: a Process with memory but no game, and fake guest functions (plain C++ functions
// with the GuestFn signature registered through the same host-function table as real imports).
#pragma once
#include "check.hpp"
#include "nxrt/kernel.hpp"
#include <chrono>
#include <thread>

namespace nxt {
using namespace nxrt;

inline uint64_t sv(Ctx& c, uint32_t n, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0) {
    c.x[0] = a0; c.x[1] = a1; c.x[2] = a2; c.x[3] = a3; c.x[4] = a4; c.x[5] = a5; c.x[6] = a6;
    nxrt_svc(c, n);
    return c.x[0];
}

struct Fix {
    ProcessConfig cfg;
    std::unique_ptr<Process> p;
    KThread* tmain = nullptr;    // kernel-side identity of the test's own thread (never started)
    Fix() {
        cfg.name = "test";
        p = std::make_unique<Process>(cfg);
        std::string e;
        if (!p->init_memory(e)) { std::fprintf(stderr, "init_memory: %s\n", e.c_str()); std::exit(2); }
        tmain = p->new_thread(0, 0, 0, 44, 0, "test-main");
        tmain->started = true;   // counts as a live thread: the process must not end when the workers do
    }
    uint64_t fn(GuestFn f, const char* name = "fake") { return p->register_host_function(f, name); }
    uint64_t heap(uint64_t size = 0x200000) {
        CHECK_EQ(p->mem.map_new(layout::kHeapBase, size, MT_Heap, MP_RW), 0u);
        return layout::kHeapBase;
    }
    // Create+start a guest thread running fake function `f` with `arg`; returns its handle.
    uint32_t spawn(GuestFn f, uint64_t arg, int prio = 44) {
        uint64_t fa = fn(f, "worker");
        KThread* t = p->new_thread(fa, arg, 0, prio, 0, "worker");
        CHECK(t != nullptr);
        p->start_host_thread(*t);
        return t->handle;
    }
    template <class Pred> bool wait_for(Pred pred, int ms = 5000) {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            { std::lock_guard<std::mutex> lk(p->lock); if (pred()) return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    std::shared_ptr<KThread> thr(uint32_t h) { return p->handles.get_as<KThread>(h); }
    bool blocked(uint32_t h, WaitKind k) { auto t = thr(h); return wait_for([&] { return t->wait == k && !t->woken; }); }
    bool exited(uint32_t h) { auto t = thr(h); return wait_for([&] { return t->exited; }); }
};

} // namespace nxt
