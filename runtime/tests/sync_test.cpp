// Address arbiter, process-wide key, WaitForAddress, events and thread lifetime with real host threads.
// Every scenario waits for the exact kernel state it needs before acting, so outcomes are deterministic.
#include "fixture.hpp"
#include "nxrt/park.hpp"
#include <atomic>
#if !defined(_WIN32)
#include <csignal>
#include <pthread.h>
#endif

using namespace nxt;

namespace {
constexpr uint32_t kListeners = 0x40000000;

struct Job {
    uint64_t mutex = 0, key = 0, addr = 0;
    uint32_t owner = 0, tag = 0;
    int64_t timeout = -1;
    int value = 0; uint32_t type = 0;
    std::atomic<uint64_t> result{0xDEAD};
    std::atomic<int> done{0};
    std::atomic<int> order{0};
};
std::atomic<int> g_order{0};

// worker: lock `mutex` owned by `owner` with our handle as tag
void w_lock(Ctx& c) {
    auto* j = reinterpret_cast<Job*>(c.x[0]);
    KThread* t = thread_of(c);
    j->tag = t->handle;
    j->result = sv(c, 0x1A, j->owner, j->mutex, t->handle);
    j->order = ++g_order;
    j->done = 1;
}
void w_condwait(Ctx& c) {
    auto* j = reinterpret_cast<Job*>(c.x[0]);
    KThread* t = thread_of(c);
    j->tag = t->handle;
    j->result = sv(c, 0x1C, j->mutex, j->key, t->handle, uint64_t(j->timeout));
    j->order = ++g_order;
    j->done = 1;
}
void w_waitaddr(Ctx& c) {
    auto* j = reinterpret_cast<Job*>(c.x[0]);
    j->result = sv(c, 0x34, j->addr, j->type, uint64_t(uint32_t(j->value)), uint64_t(j->timeout));
    j->order = ++g_order;
    j->done = 1;
}
void w_waitsync(Ctx& c) {
    auto* j = reinterpret_cast<Job*>(c.x[0]);
    uint32_t* hs = reinterpret_cast<uint32_t*>(c.mem + j->addr);
    j->result = sv(c, 0x18, 0, j->addr, 1, uint64_t(j->timeout));
    (void)hs;
    j->value = int(int32_t(c.x[1]));
    j->done = 1;
}
void w_exit(Ctx& c) { auto* j = reinterpret_cast<Job*>(c.x[0]); j->done = 1; sv(c, 0x0A); }

std::atomic<uint32_t>* word(Fix& f, uint64_t a) { return reinterpret_cast<std::atomic<uint32_t>*>(f.p->mem.host(a)); }

void test_mutex_priority_handoff() {
    Fix f; uint64_t H = f.heap();
    uint64_t M = H + 0x100;
    uint32_t me = f.tmain->handle;
    word(f, M)->store(me | kListeners);                  // we own the mutex and waiters are expected
    Job b, c2;
    b.owner = me; b.mutex = M; c2.owner = me; c2.mutex = M;
    g_order = 0;
    uint32_t hb = f.spawn(w_lock, reinterpret_cast<uint64_t>(&b), 50);       // lower priority
    CHECK(f.blocked(hb, WaitKind::ArbLock));
    uint32_t hc = f.spawn(w_lock, reinterpret_cast<uint64_t>(&c2), 30);      // higher priority (smaller number)
    CHECK(f.blocked(hc, WaitKind::ArbLock));
    // unlock: highest priority waiter (c) gets the mutex, more waiters remain -> listeners bit
    CHECK_EQ(f.p->arbitrate_unlock(*f.tmain, M), 0u);
    CHECK(f.wait_for([&] { return c2.done.load() == 1; }));
    CHECK_EQ(c2.result.load(), 0ull);
    CHECK_EQ(word(f, M)->load(), hc | kListeners);
    CHECK_EQ(b.done.load(), 0);
    // c releases (as a guest would, through the arbiter): b becomes the owner, no more waiters
    KThread* tc = f.thr(hc).get();
    CHECK_EQ(f.p->arbitrate_unlock(*tc, M), 0u);
    CHECK(f.wait_for([&] { return b.done.load() == 1; }));
    CHECK_EQ(word(f, M)->load(), hb);
    CHECK_EQ(f.p->arbitrate_unlock(*f.thr(hb), M), 0u);
    CHECK_EQ(word(f, M)->load(), 0u);
    // when the word does not carry (owner | listeners), ArbitrateLock returns at once with success
    word(f, M)->store(0);
    Job d; d.owner = me; d.mutex = M;
    uint32_t hd = f.spawn(w_lock, reinterpret_cast<uint64_t>(&d));
    CHECK(f.wait_for([&] { return d.done.load() == 1; }));
    CHECK_EQ(d.result.load(), 0ull);
    CHECK(f.exited(hd));
}

void test_bad_args() {
    Fix f; uint64_t H = f.heap();
    CHECK_EQ(f.p->arbitrate_unlock(*f.tmain, H + 2), rc::InvalidAddress);
    CHECK_EQ(f.p->arbitrate_unlock(*f.tmain, 0x1000), rc::InvalidCurrentMemory);
    word(f, H)->store(0x1234 | kListeners);
    CHECK_EQ(f.p->arbitrate_lock(*f.tmain, 0x1234, H, f.tmain->handle), rc::InvalidHandle);
}

void test_condvar_signal_acquires_free_mutex() {
    Fix f; uint64_t H = f.heap();
    uint64_t M = H, K = H + 8;
    Job w; w.mutex = M; w.key = K;
    // the waiter first owns the mutex (as libnx does before waiting)
    uint32_t hw = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&w));
    CHECK(f.blocked(hw, WaitKind::CondVar));
    CHECK_EQ(word(f, M)->load(), 0u);          // kernel unlocked the mutex address (no waiters)
    CHECK_EQ(word(f, K)->load(), 1u);          // and flagged the key
    CHECK(f.p->dump_threads().find("WaitProcessWideKey") != std::string::npos);   // what the watchdog prints
    f.p->signal_pwk(K, 1);
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    CHECK_EQ(w.result.load(), 0ull);
    CHECK_EQ(word(f, M)->load(), hw);          // woken thread owns the mutex
    CHECK_EQ(word(f, K)->load(), 0u);          // no waiter left on the key
}

void test_condvar_signal_with_held_mutex() {
    Fix f; uint64_t H = f.heap();
    uint64_t M = H, K = H + 8;
    Job w; w.mutex = M; w.key = K;
    uint32_t hw = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&w));
    CHECK(f.blocked(hw, WaitKind::CondVar));
    word(f, M)->store(f.tmain->handle);        // another thread took the mutex meanwhile
    f.p->signal_pwk(K, 1);
    CHECK(f.blocked(hw, WaitKind::ArbLock));   // moved to the mutex wait list, still asleep
    CHECK_EQ(word(f, M)->load(), f.tmain->handle | kListeners);
    CHECK_EQ(w.done.load(), 0);
    CHECK_EQ(f.p->arbitrate_unlock(*f.tmain, M), 0u);
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    CHECK_EQ(w.result.load(), 0ull);
    CHECK_EQ(word(f, M)->load(), hw);
}

void test_condvar_timeout_and_count() {
    Fix f; uint64_t H = f.heap();
    uint64_t M = H, K = H + 8;
    // timeout: result 0xEA01 after at least the delay, mutex word untouched
    Job w; w.mutex = M; w.key = K; w.timeout = 30'000'000;
    auto t0 = std::chrono::steady_clock::now();
    uint32_t hw = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&w));
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    auto el = std::chrono::steady_clock::now() - t0;
    CHECK_EQ(w.result.load(), (uint64_t)rc::TimedOut);
    CHECK(el >= std::chrono::milliseconds(30));
    CHECK(f.exited(hw));
    // wake order: count=1 wakes the highest priority waiter first, FIFO inside a priority
    Job a, b, c3; for (Job* j : {&a, &b, &c3}) { j->mutex = M; j->key = K; }
    g_order = 0;
    uint32_t ha = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&a), 40);
    CHECK(f.blocked(ha, WaitKind::CondVar));
    uint32_t hb = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&b), 35);
    CHECK(f.blocked(hb, WaitKind::CondVar));
    uint32_t hc = f.spawn(w_condwait, reinterpret_cast<uint64_t>(&c3), 40);
    CHECK(f.blocked(hc, WaitKind::CondVar));
    f.p->signal_pwk(K, 1);
    CHECK(f.wait_for([&] { return b.done.load() == 1; }));
    CHECK_EQ(word(f, K)->load(), 1u);                       // two still waiting
    CHECK_EQ(a.done.load() + c3.done.load(), 0);
    // b now owns the mutex: signalling the rest with count -1 (all) parks them on the mutex
    f.p->signal_pwk(K, -1);
    CHECK(f.blocked(ha, WaitKind::ArbLock));
    CHECK(f.blocked(hc, WaitKind::ArbLock));
    CHECK_EQ(word(f, K)->load(), 0u);
    CHECK_EQ(word(f, M)->load(), hb | kListeners);
    // unlock chain: b -> a (arrived first at the same priority as c) -> c
    CHECK_EQ(f.p->arbitrate_unlock(*f.thr(hb), M), 0u);
    CHECK(f.wait_for([&] { return a.done.load() == 1; }));
    CHECK_EQ(word(f, M)->load(), ha | kListeners);
    CHECK_EQ(f.p->arbitrate_unlock(*f.thr(ha), M), 0u);
    CHECK(f.wait_for([&] { return c3.done.load() == 1; }));
    CHECK_EQ(word(f, M)->load(), hc);
}

void test_wait_for_address() {
    Fix f; uint64_t H = f.heap();
    uint64_t A = H + 0x40;
    word(f, A)->store(5);
    Job w; w.addr = A; w.type = 2; w.value = 5; w.timeout = -1;      // WaitIfEqual
    uint32_t hw = f.spawn(w_waitaddr, reinterpret_cast<uint64_t>(&w));
    CHECK(f.blocked(hw, WaitKind::AddrArb));
    CHECK_EQ(f.p->signal_to_address(A, 0, 0, 1), 0u);
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    CHECK_EQ(w.result.load(), 0ull);
    // not equal -> InvalidState immediately
    Job n; n.addr = A; n.type = 2; n.value = 6;
    f.spawn(w_waitaddr, reinterpret_cast<uint64_t>(&n));
    CHECK(f.wait_for([&] { return n.done.load() == 1; }));
    CHECK_EQ(n.result.load(), (uint64_t)rc::InvalidState);
    // DecrementAndWaitIfLessThan: 5 < 8 -> decrements to 4 and waits; timeout -> 0xEA01
    Job d; d.addr = A; d.type = 1; d.value = 8; d.timeout = 20'000'000;
    f.spawn(w_waitaddr, reinterpret_cast<uint64_t>(&d));
    CHECK(f.wait_for([&] { return d.done.load() == 1; }));
    CHECK_EQ(d.result.load(), (uint64_t)rc::TimedOut);
    CHECK_EQ(word(f, A)->load(), 4u);
    // SignalAndIncrementIfEqual: wrong expected value -> InvalidState; right value increments
    CHECK_EQ(f.p->signal_to_address(A, 1, 9, 1), rc::InvalidState);
    CHECK_EQ(f.p->signal_to_address(A, 1, 4, 1), 0u);
    CHECK_EQ(word(f, A)->load(), 5u);
    // ModifyBasedOnWaitingThreadCount with no waiter adds 1; with one waiter and count<=0 subtracts 2
    CHECK_EQ(f.p->signal_to_address(A, 2, 5, -1), 0u);
    CHECK_EQ(word(f, A)->load(), 6u);
    Job w2; w2.addr = A; w2.type = 2; w2.value = 6;
    uint32_t h2 = f.spawn(w_waitaddr, reinterpret_cast<uint64_t>(&w2));
    CHECK(f.blocked(h2, WaitKind::AddrArb));
    CHECK_EQ(f.p->signal_to_address(A, 2, 6, -1), 0u);
    CHECK_EQ(word(f, A)->load(), 4u);
    CHECK(f.wait_for([&] { return w2.done.load() == 1; }));
}

void test_events_and_wait_sync() {
    Fix f; uint64_t H = f.heap();
    // create an event pair through the svc interface from the test's own context
    Ctx& c = f.tmain->ctx; c.rt = f.tmain; c.mem = f.p->mem.base();
    CHECK_EQ(sv(c, 0x45), 0ull);
    uint32_t hw = uint32_t(c.x[1]), hr = uint32_t(c.x[2]);
    // timeout 0 on an unsignalled event
    uint32_t* hs = reinterpret_cast<uint32_t*>(f.p->mem.host(H));
    hs[0] = hr;
    CHECK_EQ(sv(c, 0x18, 0, H, 1, 0), (uint64_t)rc::TimedOut);
    CHECK_EQ(sv(c, 0x17, hr), (uint64_t)rc::InvalidState);          // ResetSignal on an unsignalled event
    // wait with 2 handles: event and a worker thread
    Job w; w.addr = H; w.timeout = -1;
    hs[0] = hr;
    uint32_t hth = f.spawn(w_waitsync, reinterpret_cast<uint64_t>(&w));
    CHECK(f.blocked(hth, WaitKind::Sync));
    CHECK_EQ(sv(c, 0x11, hw), 0ull);                                  // SignalEvent
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    CHECK_EQ(w.result.load(), 0ull);
    // level triggered: still signalled
    hs[1] = hr;
    CHECK_EQ(sv(c, 0x18, 0, H + 4, 1, 0), 0ull); CHECK_EQ(c.x[1], 0ull);
    CHECK_EQ(sv(c, 0x17, hr), 0ull);                                  // ResetSignal clears it
    CHECK_EQ(sv(c, 0x18, 0, H + 4, 1, 0), (uint64_t)rc::TimedOut);
    // ClearEvent through the writable handle
    sv(c, 0x11, hw); CHECK_EQ(sv(c, 0x12, hw), 0ull);
    CHECK_EQ(sv(c, 0x18, 0, H + 4, 1, 0), (uint64_t)rc::TimedOut);
    // invalid handle
    hs[2] = 0xDEAD0;
    CHECK_EQ(sv(c, 0x18, 0, H + 8, 1, 0), (uint64_t)rc::InvalidHandle);
    // too many handles
    CHECK_EQ(sv(c, 0x18, 0, H, 0x41, 0), (uint64_t)rc::OutOfRange);
    // CloseHandle
    CHECK_EQ(sv(c, 0x16, hw), 0ull);
    CHECK_EQ(sv(c, 0x16, hw), (uint64_t)rc::InvalidHandle);
}

void test_cancel_and_thread_exit() {
    Fix f; uint64_t H = f.heap();
    Ctx& c = f.tmain->ctx; c.rt = f.tmain; c.mem = f.p->mem.base();
    CHECK_EQ(sv(c, 0x45), 0ull);
    uint32_t hr = uint32_t(c.x[2]);
    uint32_t* hs = reinterpret_cast<uint32_t*>(f.p->mem.host(H));
    hs[0] = hr;
    Job w; w.addr = H; w.timeout = -1;
    uint32_t hth = f.spawn(w_waitsync, reinterpret_cast<uint64_t>(&w));
    CHECK(f.blocked(hth, WaitKind::Sync));
    CHECK_EQ(sv(c, 0x19, hth), 0ull);                                  // CancelSynchronization
    CHECK(f.wait_for([&] { return w.done.load() == 1; }));
    CHECK_EQ(w.result.load(), (uint64_t)rc::Cancelled);
    CHECK(f.exited(hth));
    // a thread handle is waitable: signalled once the thread exited
    hs[1] = hth;
    CHECK_EQ(sv(c, 0x18, 0, H + 4, 1, 1'000'000'000), 0ull);
    // a thread that calls ExitThread
    Job e;
    uint32_t he = f.spawn(w_exit, reinterpret_cast<uint64_t>(&e));
    hs[2] = he;
    CHECK_EQ(sv(c, 0x18, 0, H + 8, 1, 2'000'000'000), 0ull);
    CHECK(e.done.load() == 1);
    // GetThreadId on a closed/unknown handle
    CHECK_EQ(sv(c, 0x25, 0, 0xBAD0), (uint64_t)rc::InvalidHandle);
}

void test_sleep() {
    Fix f;
    Ctx& c = f.tmain->ctx; c.rt = f.tmain; c.mem = f.p->mem.base();
    auto t0 = std::chrono::steady_clock::now();
    sv(c, 0x0B, 25'000'000);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(25));
    sv(c, 0x0B, 0);   // yield returns at once
}

// --time-scale 4: a 400 ms guest sleep takes about 100 ms of real time while the guest tick counter (19.2 MHz) still advances by the guest duration.
void test_time_scale() {
    Fix f(4.0);
    Ctx& c = f.tmain->ctx; c.rt = f.tmain; c.mem = f.p->mem.base();
    uint64_t k0 = sv(c, 0x1E);
    auto t0 = std::chrono::steady_clock::now();
    sv(c, 0x0B, 400'000'000);
    auto real = std::chrono::steady_clock::now() - t0;
    uint64_t dk = sv(c, 0x1E) - k0;
    CHECK(real >= std::chrono::milliseconds(95));
    CHECK(real < std::chrono::milliseconds(380));
    CHECK(dk >= 7'680'000);                       // 0.4 s * 19.2 MHz
    CHECK(dk < 2 * 7'680'000);                    // not an unscaled clock's 0.4 s either way: well under double
}
} // namespace

#if !defined(_WIN32)
thread_local ThreadPark* t_park = nullptr;

// Pause and resume (svcSetThreadActivity) a thread that keeps entering and leaving the run-time: every resume must let it go on. The pause
// signal can interrupt the thread's own park(), which once left it asleep for ever (Tales of Eternia: a black screen at boot).
void test_park_resume() {
    ThreadPark park;
    std::atomic<uint64_t> progress{0};
    std::atomic<bool> stop{false};
    install_park_handler([] { return t_park; });
    std::thread worker([&] {
        t_park = &park;
        while (!stop.load()) { { ThreadPark::Scope in_runtime(park); } progress++; }
    });
    bool stuck = false;
    for (int round = 0; round < 100000 && !stuck; round++) {
        park.requested.store(true);
        while (!park.parked.load() && park.depth.load() == 0) pthread_kill(worker.native_handle(), SIGUSR2);
        park.release();
        const uint64_t before = progress.load();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (progress.load() == before && !stuck) { stuck = std::chrono::steady_clock::now() > deadline; std::this_thread::yield(); }
    }
    CHECK(!stuck);
    stop = true;
    park.release();   // a stuck worker gets one more wake-up so that the test can end
    worker.join();
}
#endif

int main() {
#if !defined(_WIN32)
    test_park_resume();
#endif
    test_mutex_priority_handoff();
    test_bad_args();
    test_condvar_signal_acquires_free_mutex();
    test_condvar_signal_with_held_mutex();
    test_condvar_timeout_and_count();
    test_wait_for_address();
    test_events_and_wait_sync();
    test_cancel_and_thread_exit();
    test_sleep();
    test_time_scale();
    TEST_MAIN_END();
}
