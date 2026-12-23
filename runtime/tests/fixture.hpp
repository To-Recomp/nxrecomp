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
    explicit Fix(double time_scale = 1.0) {
        cfg.name = "test";
        cfg.time_scale = time_scale;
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

#include "nxrt/services.hpp"
namespace nxt {

// Direct IPC caller for an HLE session (no guest code involved): builds a CMIF request with A/B
// descriptors in the test thread's TLS buffer, runs the session dispatcher and decodes the response.
struct Rpc {
    Fix& f; std::shared_ptr<HleConn> conn;
    struct Buf { uint64_t addr, size; };
    struct Out {
        Result r = 0;                         // SFCO result
        std::vector<uint8_t> data;            // up to 0x60 bytes of response payload after SFCO
        std::vector<uint32_t> moved, copied;
    };
    Rpc(Fix& f_, std::shared_ptr<Interface> root) : f(f_), conn(std::make_shared<HleConn>()) { conn->objects.push_back(std::move(root)); }
    Rpc(Fix& f_, uint32_t session_handle) : f(f_), conn(f_.p->handles.get_as<KClientSession>(session_handle)->hle) {}

    Out call(uint32_t cmd, std::vector<uint8_t> payload = {}, std::vector<Buf> a = {}, std::vector<Buf> b = {}, std::vector<uint32_t> copy = {}, bool pid = false) {
        uint64_t t = f.tmain->tls;
        uint8_t* m = f.p->mem.host(t);
        std::memset(m, 0, 0x100);
        auto w32 = [&](size_t o, uint32_t v) { std::memcpy(m + o, &v, 4); };
        size_t pos = 8;
        uint32_t w1 = 0;
        if (pid || !copy.empty()) {
            w1 |= 1u << 31;
            w32(pos, (pid ? 1u : 0u) | (uint32_t(copy.size()) << 1)); pos += 4;
            if (pid) pos += 8;
            for (uint32_t h : copy) { w32(pos, h); pos += 4; }
        }
        auto map = [&](const Buf& d) {
            w32(pos, uint32_t(d.size)); w32(pos + 4, uint32_t(d.addr));
            w32(pos + 8, uint32_t((d.addr >> 32) & 0xF) << 28 | uint32_t((d.addr >> 36) & 7) << 2 | uint32_t((d.size >> 32) & 0xF) << 24);
            pos += 12;
        };
        for (auto& d : a) map(d);
        for (auto& d : b) map(d);
        size_t pad0 = (16 - ((t + pos) & 15)) & 15;
        size_t rawbytes = 16 + payload.size();
        w1 |= uint32_t((pad0 + ((rawbytes + 3) & ~size_t(3)) + 0) / 4);
        w32(0, 4 | (uint32_t(a.size()) << 20) | (uint32_t(b.size()) << 24));
        w32(4, w1);
        pos += pad0;
        w32(pos, 0x49434653); w32(pos + 8, cmd);
        std::memcpy(m + pos + 16, payload.data(), payload.size());
        Result k = hle_session_request(*f.p, *f.tmain, conn, t, 0x100);
        Out o;
        CHECK_EQ(k, 0u);
        uint32_t rw1; std::memcpy(&rw1, m + 4, 4);
        size_t rp = 8;
        if (rw1 >> 31) {
            uint32_t hd; std::memcpy(&hd, m + 8, 4); rp += 4;
            for (uint32_t i = 0; i < ((hd >> 1) & 15); i++) { uint32_t h; std::memcpy(&h, m + rp, 4); rp += 4; o.copied.push_back(h); }
            for (uint32_t i = 0; i < ((hd >> 5) & 15); i++) { uint32_t h; std::memcpy(&h, m + rp, 4); rp += 4; o.moved.push_back(h); }
        }
        rp += (16 - ((t + rp) & 15)) & 15;
        uint32_t magic; std::memcpy(&magic, m + rp, 4);
        CHECK_EQ(magic, 0x4F434653u);
        std::memcpy(&o.r, m + rp + 8, 4);
        size_t n = std::min<size_t>(0x60, 0x100 - rp - 16);
        o.data.assign(m + rp + 16, m + rp + 16 + n);
        return o;
    }
    template <class T> static T get(const Out& o, size_t off = 0) { T v; std::memcpy(&v, o.data.data() + off, sizeof(T)); return v; }
};
template <class T> std::vector<uint8_t> bytes_of(const T& v) { std::vector<uint8_t> b(sizeof(T)); std::memcpy(b.data(), &v, sizeof(T)); return b; }
inline void append(std::vector<uint8_t>& v, const void* d, size_t n) { v.insert(v.end(), static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + n); }

} // namespace nxt
