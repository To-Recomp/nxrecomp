// End-to-end test of the run-time with a synthetic exefs (hand-built NSO0 + main.npdm) and a "guest"
// made of plain C++ functions registered through the generated-program dispatch table: loader,
// layout, memory image, process start (x0/x1/pc), SVCs, CMIF IPC bytes, domains, guest threads and
// guest-hosted sessions.
#include "fixture.hpp"
#include "nxrt/services.hpp"
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace nxt;
namespace fs = std::filesystem;

namespace {

void put32(std::vector<uint8_t>& v, size_t o, uint32_t x) { std::memcpy(&v[o], &x, 4); }
void put64(std::vector<uint8_t>& v, size_t o, uint64_t x) { std::memcpy(&v[o], &x, 8); }

std::vector<uint8_t> make_nso() {
    std::vector<uint8_t> f(0x100 + 0x1000 + 0x1000 + 0x100, 0);
    std::memcpy(&f[0], "NSO0", 4);
    put32(f, 0x10, 0x100);  put32(f, 0x14, 0x0000); put32(f, 0x18, 0x1000);   // text
    put32(f, 0x20, 0x1100); put32(f, 0x24, 0x1000); put32(f, 0x28, 0x1000);   // rodata
    put32(f, 0x30, 0x2100); put32(f, 0x34, 0x2000); put32(f, 0x38, 0x100);    // data
    put32(f, 0x3C, 0x2000);                                                  // bss
    for (int i = 0; i < 0x1000; i++) f[0x100 + i] = uint8_t(i * 7);
    std::memcpy(&f[0x1100], "RODATA!!", 8);
    for (int i = 0; i < 0x100; i++) f[0x2100 + i] = uint8_t(0xC0 + (i & 0xF));
    return f;
}

std::vector<uint8_t> make_npdm() {
    std::vector<uint8_t> d(0x80 + 0x200, 0);
    std::memcpy(&d[0], "META", 4);
    d[0x0C] = 0x07; d[0x0E] = 44; d[0x0F] = 0;
    put32(d, 0x1C, 0x100000);
    std::memcpy(&d[0x20], "TestApp", 7);
    put32(d, 0x70, 0x80); put32(d, 0x74, 0x200);
    uint8_t* a = &d[0x80];
    std::memcpy(a, "ACI0", 4);
    put64(d, 0x80 + 0x10, 0x0100A410169A4000ull);
    // SAC at 0x60: "sm:"... entries
    size_t sac = 0x60, n = 0;
    auto svc = [&](const char* s, bool server = false) { size_t l = std::strlen(s); a[sac + n++] = uint8_t((l - 1) | (server ? 0x80 : 0)); std::memcpy(a + sac + n, s, l); n += l; };
    svc("set"); svc("test:svc"); svc("fsp-srv");
    put32(d, 0x80 + 0x20, 0x40); put32(d, 0x80 + 0x24, 0x1C);
    put32(d, 0x80 + 0x28, uint32_t(sac)); put32(d, 0x80 + 0x2C, uint32_t(n));
    size_t kc = 0x100;
    put32(d, 0x80 + 0x30, uint32_t(kc)); put32(d, 0x80 + 0x34, 12);
    put32(d, 0x80 + kc + 0, 0x20073b7);          // thread info: prio 28..59, cores 0..2
    put32(d, 0x80 + kc + 4, 0x1fffffcf);         // svc mask word 0
    put32(d, 0x80 + kc + 8, 0x2007fff);          // handle table size 0x200
    return d;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& d) {
    std::ofstream o(p, std::ios::binary); o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}

// ---- test service ------------------------------------------------------------------------------------
class ISub : public Interface {
public:
    explicit ISub(Process& p) : Interface(p, "ISub") { cmd(0, "GetMagic", &ISub::GetMagic); }
    Result GetMagic(IpcCall& c) { c.push<uint32_t>(0x42); return 0; }
};
class ITest : public Interface {
public:
    explicit ITest(Process& p) : Interface(p, "test:svc") {
        cmd(1, "Add", &ITest::Add); cmd(2, "GetSub", &ITest::GetSub); cmd(3, "Fail", &ITest::Fail);
        cmd(4, "BufSum", &ITest::BufSum); cmd(5, "Handles", &ITest::Handles);
    }
    Result Add(IpcCall& c) { uint32_t a = c.pop<uint32_t>(), b = c.pop<uint32_t>(); c.push<uint32_t>(a + b); return 0; }
    Result GetSub(IpcCall& c) { c.out_object(std::make_shared<ISub>(proc)); return 0; }
    Result Fail(IpcCall&) { return 0x1234; }
    Result BufSum(IpcCall& c) {          // sums bytes of the first input buffer, writes the count to out buffer 0
        BufRef in = c.in_buf(0), out = c.out_buf(0);
        uint32_t s = 0; for (uint64_t i = 0; i < in.size; i++) s += in.p[i];
        std::memcpy(out.p, &s, 4);
        c.push<uint64_t>(in.size);
        return 0;
    }
    Result Handles(IpcCall& c) {         // returns the copy handle it received as a copy handle, plus a move handle to a new event
        c.out_copy_handle(c.copy_handle(0));
        c.out_move_handle(proc.add_handle(proc.new_event()));
        c.push<uint8_t>(uint8_t(c.has_pid() ? 1 : 0));
        return 0;
    }
};

// ---- guest side ------------------------------------------------------------------------------------------
struct G {
    Process* p = nullptr;
    uint64_t exit_fn = 0;
    uint32_t sm = 0, test = 0;
    uint32_t server_h = 0, client_h = 0, ev_w = 0, ev_r = 0;
    int worker_ran = 0;
    uint64_t heap = 0;
} g;

uint8_t* M(Ctx& c, uint64_t a) { return c.mem + a; }
uint64_t tls(Ctx& c) { return c.tpidrro_el0; }
uint32_t r32(Ctx& c, uint64_t a) { uint32_t v; std::memcpy(&v, M(c, a), 4); return v; }
void w32(Ctx& c, uint64_t a, uint32_t v) { std::memcpy(M(c, a), &v, 4); }
void w64(Ctx& c, uint64_t a, uint64_t v) { std::memcpy(M(c, a), &v, 8); }

// build a CMIF request in the TLS buffer: raw = words after SFCI header; type 4
void request(Ctx& c, uint32_t cmd, std::initializer_list<uint32_t> payload, bool pid = false, std::initializer_list<uint32_t> copy = {}) {
    uint64_t t = tls(c);
    std::memset(M(c, t), 0, 0x100);
    uint32_t nh = uint32_t(copy.size());
    size_t pos = 8;
    uint32_t w1 = 0;
    if (pid || nh) {
        w1 |= 1u << 31;
        w32(c, t + pos, (pid ? 1u : 0u) | (nh << 1)); pos += 4;
        if (pid) { w64(c, t + pos, 0); pos += 8; }
        for (uint32_t h : copy) { w32(c, t + pos, h); pos += 4; }
    }
    size_t pad0 = (16 - ((t + pos) & 15)) & 15;
    size_t rawbytes = 16 + payload.size() * 4;
    w1 |= uint32_t((pad0 + rawbytes) / 4);
    w32(c, t, 4); w32(c, t + 4, w1);
    pos += pad0;
    w32(c, t + pos, 0x49434653); w32(c, t + pos + 8, cmd);
    size_t i = 0; for (uint32_t v : payload) w32(c, t + pos + 16 + 4 * i++, v);
}
// offset of the SFCO result word in a response (after header/handle desc/padding)
size_t resp_raw(Ctx& c) {
    uint64_t t = tls(c);
    size_t pos = 8;
    uint32_t w1 = r32(c, t + 4);
    if (w1 >> 31) { uint32_t hd = r32(c, t + 8); pos += 4 + 4 * (((hd >> 1) & 15) + ((hd >> 5) & 15)); }
    return pos + ((16 - ((t + pos) & 15)) & 15);
}

void worker(Ctx& c) {            // guest thread: sets a flag, signals the event, then exits
    g.worker_ran = 1;
    CHECK_EQ(sv(c, 0x11, g.ev_w), 0ull);
    sv(c, 0x0A);
}

void server_thread(Ctx& c) {     // guest-hosted session: echo the request with the first data word + 1
    uint64_t hp = g.heap + 0x800;
    w32(c, hp, g.server_h);
    uint32_t reply = 0;
    for (;;) {
        Result r = Result(sv(c, 0x43, 0, hp, 1, reply, uint64_t(-1)));
        if (r != 0) { CHECK_EQ(r, rc::SessionClosed); break; }
        uint64_t t = tls(c);
        w32(c, t + 16 + 16, r32(c, t + 16 + 16) + 1);
        reply = g.server_h;
    }
    g.worker_ran += 10;
    sv(c, 0x0A);
}

void guest_main(Ctx& c) {
    // process start state: x0 = 0, x1 = main thread handle, tpidrro_el0 = TLS
    CHECK_EQ(c.x[0], 0ull);
    CHECK(c.x[1] != 0);
    CHECK_EQ(c.x[1], uint64_t(thread_of(c)->handle));
    CHECK(c.tpidrro_el0 >= layout::kTlsBase);
    uint64_t mi = tls(c) + 0x100;       // user part of TLS as scratch

    // memory image: text RX, rodata R, data RW, bss merged with data
    auto q = [&](uint64_t addr, uint32_t& type, uint32_t& perm, uint64_t& base, uint64_t& size) {
        CHECK_EQ(sv(c, 0x06, mi, 0, addr), 0ull);
        std::memcpy(&base, M(c, mi), 8); std::memcpy(&size, M(c, mi + 8), 8);
        std::memcpy(&type, M(c, mi + 16), 4); std::memcpy(&perm, M(c, mi + 24), 4);
    };
    uint32_t type, perm; uint64_t base, size;
    q(0x8000010, type, perm, base, size);
    CHECK_EQ(type, 3u); CHECK_EQ(perm, 5u); CHECK_EQ(base, 0x8000000ull); CHECK_EQ(size, 0x1000ull);
    CHECK_EQ(M(c, 0x8000000)[3], uint8_t(21));                 // text bytes are readable: 3*7
    q(0x8001000, type, perm, base, size);
    CHECK_EQ(type, 3u); CHECK_EQ(perm, 1u); CHECK(std::memcmp(M(c, 0x8001000), "RODATA!!", 8) == 0);
    q(0x8002000, type, perm, base, size);
    CHECK_EQ(type, 4u); CHECK_EQ(perm, 3u); CHECK_EQ(size, 0x3000ull);   // data page + 0x2000 bss
    CHECK_EQ(M(c, 0x8002000)[1], uint8_t(0xC1)); CHECK_EQ(M(c, 0x8003000)[0], uint8_t(0));
    q(0x8005000, type, perm, base, size);
    CHECK_EQ(type, 0u);

    // GetInfo
    auto info = [&](uint64_t id0, uint64_t id1 = 0) { Result r = Result(sv(c, 0x29, 0, id0, 0xFFFF8000u, id1)); CHECK_EQ(r, 0u); return c.x[1]; };
    CHECK_EQ(info(0), 0x7ull);                                   // cores 0..2
    CHECK_EQ(info(1), 0x0FFFFFFFF0000000ull);                    // priorities 28..59
    CHECK_EQ(info(12), 0x8000000ull);
    CHECK_EQ(info(18), 0x0100A410169A4000ull);
    CHECK(info(11, 0) != info(11, 1));
    CHECK_EQ(sv(c, 0x29, 0, 999, 0xFFFF8000u, 0), (uint64_t)rc::InvalidEnumValue);
    uint64_t heap_base = info(4);

    // heap
    CHECK_EQ(sv(c, 0x01, 0, 0x100001), (uint64_t)rc::InvalidSize);
    CHECK_EQ(sv(c, 0x01, 0, 0x400000), 0ull);
    CHECK_EQ(c.x[1], heap_base);
    g.heap = heap_base;
    q(heap_base + 0x1000, type, perm, base, size);
    CHECK_EQ(type, 5u); CHECK_EQ(perm, 3u); CHECK_EQ(size, 0x400000ull);
    CHECK_EQ(sv(c, 0x01, 0, 0x200000), 0ull);                   // shrink
    q(heap_base + 0x300000, type, perm, base, size);
    CHECK_EQ(type, 0u);

    // MapMemory / UnmapMemory
    uint64_t stack = info(14);
    w32(c, heap_base + 0x100000, 0xFEEDF00D);
    CHECK_EQ(sv(c, 0x04, stack, heap_base + 0x100000, 0x2000), 0ull);
    CHECK_EQ(r32(c, stack), 0xFEEDF00Du);
    q(heap_base + 0x100000, type, perm, base, size); CHECK_EQ(perm, 0u);
    w32(c, stack + 4, 0xABCD);
    CHECK_EQ(sv(c, 0x05, stack, heap_base + 0x100000, 0x2000), 0ull);
    CHECK_EQ(r32(c, heap_base + 0x100004), 0xABCDu);

    // events and a guest thread
    CHECK_EQ(sv(c, 0x45), 0ull); g.ev_w = uint32_t(c.x[1]); g.ev_r = uint32_t(c.x[2]);
    uint64_t wfn = g.p->register_host_function(worker, "worker");
    CHECK_EQ(sv(c, 0x08, 0, wfn, 0, heap_base + 0x1F0000, 45, uint64_t(-2)), 0ull);
    uint32_t th = uint32_t(c.x[1]);
    CHECK_EQ(sv(c, 0x08, 0, wfn, 0, 0, 10, uint64_t(-2)), (uint64_t)rc::InvalidPriority);   // outside 28..59
    CHECK_EQ(sv(c, 0x08, 0, wfn, 0, 0, 40, 3), (uint64_t)rc::InvalidCoreId);
    CHECK_EQ(sv(c, 0x0C, 0, th), 0ull); CHECK_EQ(c.x[1], 45ull);
    CHECK_EQ(sv(c, 0x0D, th, 10), (uint64_t)rc::InvalidPriority);
    CHECK_EQ(sv(c, 0x0D, th, 50), 0ull); sv(c, 0x0C, 0, th); CHECK_EQ(c.x[1], 50ull);
    CHECK_EQ(sv(c, 0x09, th), 0ull);
    CHECK_EQ(sv(c, 0x09, th), (uint64_t)rc::InvalidState);
    uint64_t hs = heap_base + 0x10;
    w32(c, hs, g.ev_r);
    CHECK_EQ(sv(c, 0x18, 0, hs, 1, uint64_t(-1)), 0ull);
    CHECK_EQ(g.worker_ran, 1);
    w32(c, hs, th);
    CHECK_EQ(sv(c, 0x18, 0, hs, 1, 1000000000ull), 0ull);       // thread exit is waitable
    CHECK_EQ(sv(c, 0x16, th), 0ull);

    // sm: and the test service
    static const char sm[] = "sm:";
    std::memcpy(M(c, heap_base + 0x20), sm, sizeof sm);
    CHECK_EQ(sv(c, 0x1F, 0, heap_base + 0x20), 0ull);
    g.sm = uint32_t(c.x[1]);
    request(c, 0, {0, 0}, true);                              // Initialize(pid)
    CHECK_EQ(sv(c, 0x21, g.sm), 0ull);
    CHECK_EQ(r32(c, tls(c) + resp_raw(c) + 8), 0u);
    // GetService("test:svc") name: bytes 't','e','s','t',':','s','v','c'
    { uint32_t a, b; std::memcpy(&a, "test", 4); std::memcpy(&b, ":svc", 4); request(c, 1, {a, b}); }
    CHECK_EQ(sv(c, 0x21, g.sm), 0ull);
    {
        uint64_t t = tls(c);
        CHECK(r32(c, t + 4) >> 31);                           // handle descriptor present
        CHECK_EQ((r32(c, t + 8) >> 5) & 15, 1u);              // one move handle
        g.test = r32(c, t + 12);
        CHECK(g.test != 0);
        size_t raw = resp_raw(c);
        CHECK_EQ(r32(c, t + raw), 0x4F434653u);               // SFCO
        CHECK_EQ(r32(c, t + raw + 8), 0u);
    }
    // Add
    request(c, 1, {40, 2});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    {
        uint64_t t = tls(c);
        // no handles: header 8, pad0 = 8 (TLS is 16 aligned), SFCO at +16, sum at +32, words = (8+20+8)/4 = 9
        CHECK_EQ(r32(c, t), 0u); CHECK_EQ(r32(c, t + 4), 9u);
        CHECK_EQ(r32(c, t + 16), 0x4F434653u); CHECK_EQ(r32(c, t + 24), 0u); CHECK_EQ(r32(c, t + 32), 42u);
    }
    request(c, 3, {});                                          // service returns an error result
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    CHECK_EQ(r32(c, tls(c) + 24), 0x1234u);
    // handles: pid + one copy handle echoed, plus a fresh event as move handle
    request(c, 5, {}, true, {g.ev_r});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    {
        uint64_t t = tls(c);
        CHECK_EQ(r32(c, t + 8), (1u << 1) | (1u << 5));
        CHECK_EQ(r32(c, t + 12), g.ev_r);
        uint32_t mv = r32(c, t + 16);
        CHECK(mv != 0 && mv != g.ev_r);
        size_t raw = resp_raw(c);
        CHECK_EQ(M(c, t + raw + 16)[0], 1);                   // payload: pid was present
        CHECK_EQ(sv(c, 0x16, mv), 0ull);
    }
    // object returned as a new session, then queried
    request(c, 2, {});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    uint32_t sub = r32(c, tls(c) + 12);
    request(c, 0, {});
    CHECK_EQ(sv(c, 0x21, sub), 0ull);
    CHECK_EQ(r32(c, tls(c) + 32), 0x42u);
    // control: QueryPointerBufferSize (type 5, cmd 3)
    { uint64_t t = tls(c); std::memset(M(c, t), 0, 0x100); w32(c, t, 5); w32(c, t + 4, 6); w32(c, t + 16, 0x49434653); w32(c, t + 24, 3); }
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    { uint64_t t = tls(c); CHECK_EQ(r32(c, t + 24), 0u); CHECK_EQ(r32(c, t + 32) & 0xFFFF, 0x8000u); }
    // ConvertCurrentObjectToDomain, then the same Add as a domain message, and GetSub returning an object id
    { uint64_t t = tls(c); std::memset(M(c, t), 0, 0x100); w32(c, t, 5); w32(c, t + 4, 6); w32(c, t + 16, 0x49434653); w32(c, t + 24, 0); }
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    CHECK_EQ(r32(c, tls(c) + 32), 1u);                          // root object id
    auto dom = [&](uint32_t obj, uint32_t cmd, std::initializer_list<uint32_t> payload) {
        uint64_t t = tls(c); std::memset(M(c, t), 0, 0x100);
        size_t dsz = 16 + payload.size() * 4;
        w32(c, t, 4); w32(c, t + 4, uint32_t((8 + 16 + dsz) / 4));
        uint8_t* d = M(c, t + 16);
        d[0] = 1; d[1] = 0; uint16_t ds = uint16_t(dsz); std::memcpy(d + 2, &ds, 2); std::memcpy(d + 4, &obj, 4);
        w32(c, t + 32, 0x49434653); w32(c, t + 40, cmd);
        size_t i = 0; for (uint32_t v : payload) w32(c, t + 48 + 4 * i++, v);
    };
    dom(1, 1, {5, 6});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    { uint64_t t = tls(c); CHECK_EQ(r32(c, t + 16), 0u);        // no output objects
      CHECK_EQ(r32(c, t + 32), 0x4F434653u); CHECK_EQ(r32(c, t + 40), 0u); CHECK_EQ(r32(c, t + 48), 11u); }
    dom(1, 2, {});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    uint32_t sub_id;
    { uint64_t t = tls(c); CHECK_EQ(r32(c, t + 16), 1u); CHECK_EQ(r32(c, t + 40), 0u);
      sub_id = r32(c, t + 48); CHECK_EQ(sub_id, 2u); }
    dom(sub_id, 0, {});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    CHECK_EQ(r32(c, tls(c) + 48), 0x42u);
    // domain close, after which the id is gone (the next object reuses it)
    { dom(sub_id, 0, {}); uint64_t t = tls(c); M(c, t + 16)[0] = 2; w32(c, t + 4, uint32_t((8 + 16) / 4)); }
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    dom(1, 2, {});
    CHECK_EQ(sv(c, 0x21, g.test), 0ull);
    CHECK_EQ(r32(c, tls(c) + 48), 2u);
    // buffers: A (send) 4 bytes + B (receive) 4 bytes through map-alias descriptors
    {
        uint64_t in = heap_base + 0x40, out = heap_base + 0x50;
        for (int i = 0; i < 5; i++) M(c, in)[i] = uint8_t(i + 1);                  // 1+2+3+4+5 = 15
        uint64_t t = tls(c); std::memset(M(c, t), 0, 0x100);
        // fresh non-domain session for this part
        // header: type 4, 0 X, 1 A, 1 B ; descriptors at 8 and 20 -> raw at 32 aligned
        w32(c, t, 4 | (1u << 20) | (1u << 24));
        w32(c, t + 4, uint32_t((16 + 16 + 4 + 4) / 4));     // pad 8? descriptors end at 32 -> aligned: no pad
        // A: size 5, addr lo, flags 0
        w32(c, t + 8, 5); w32(c, t + 12, uint32_t(in)); w32(c, t + 16, uint32_t(in >> 32 & 0xF) << 28 | uint32_t(in >> 36 & 7) << 2);
        w32(c, t + 20, 4); w32(c, t + 24, uint32_t(out)); w32(c, t + 28, uint32_t(out >> 32 & 0xF) << 28 | uint32_t(out >> 36 & 7) << 2);
        w32(c, t + 32, 0x49434653); w32(c, t + 40, 4);
        // the session is a domain now: use a fresh connection to the service for a non-domain request
        std::memcpy(M(c, heap_base + 0x20), sm, sizeof sm);
        CHECK_EQ(sv(c, 0x1F, 0, heap_base + 0x20), 0ull);
        uint32_t sm2 = uint32_t(c.x[1]);
        request(c, 0, {0, 0}, true); CHECK_EQ(sv(c, 0x21, sm2), 0ull);
        uint32_t a, b; std::memcpy(&a, "test", 4); std::memcpy(&b, ":svc", 4);
        request(c, 1, {a, b}); CHECK_EQ(sv(c, 0x21, sm2), 0ull);
        uint32_t plain = r32(c, tls(c) + 12);
        // rebuild the buffer request (request() cleared TLS)
        t = tls(c); std::memset(M(c, t), 0, 0x100);
        w32(c, t, 4 | (1u << 20) | (1u << 24)); w32(c, t + 4, uint32_t((16 + 16 + 4 + 4) / 4) - 4 + 4);
        w32(c, t + 8, 5); w32(c, t + 12, uint32_t(in)); w32(c, t + 16, uint32_t(in >> 32 & 0xF) << 28 | uint32_t(in >> 36 & 7) << 2);
        w32(c, t + 20, 4); w32(c, t + 24, uint32_t(out)); w32(c, t + 28, uint32_t(out >> 32 & 0xF) << 28 | uint32_t(out >> 36 & 7) << 2);
        w32(c, t + 32, 0x49434653); w32(c, t + 40, 4);
        CHECK_EQ(sv(c, 0x21, plain), 0ull);
        CHECK_EQ(r32(c, out), 15u);
        uint64_t pr = tls(c) + resp_raw(c);
        CHECK_EQ(r32(c, pr + 8), 0u);
        uint64_t cnt; std::memcpy(&cnt, M(c, pr + 16), 8); CHECK_EQ(cnt, 5ull);
        CHECK_EQ(sv(c, 0x16, plain), 0ull);
    }
    // guest-hosted session: server thread echoes with +1
    CHECK_EQ(sv(c, 0x40, 0, 0, 0, 0), 0ull);
    g.server_h = uint32_t(c.x[1]); g.client_h = uint32_t(c.x[2]);
    uint64_t sfn = g.p->register_host_function(server_thread, "server");
    CHECK_EQ(sv(c, 0x08, 0, sfn, 0, 0, 40, uint64_t(-2)), 0ull);
    uint32_t sth = uint32_t(c.x[1]);
    CHECK_EQ(sv(c, 0x09, sth), 0ull);
    { uint64_t t = tls(c); std::memset(M(c, t), 0, 0x100); w32(c, t, 4); w32(c, t + 4, 6); w32(c, t + 16, 0x49434653); w32(c, t + 32, 100); }
    CHECK_EQ(sv(c, 0x21, g.client_h), 0ull);
    CHECK_EQ(r32(c, tls(c) + 32), 101u);
    CHECK_EQ(sv(c, 0x16, g.client_h), 0ull);                    // closing the client ends the server loop
    w32(c, hs, sth);
    CHECK_EQ(sv(c, 0x18, 0, hs, 1, 5'000'000'000ull), 0ull);
    CHECK(g.worker_ran >= 11);

    // OutputDebugString / Break notification flag
    std::memcpy(M(c, heap_base + 0x60), "hello from guest\n", 17);
    CHECK_EQ(sv(c, 0x27, heap_base + 0x60, 17), 0ull);
    CHECK_EQ(sv(c, 0x26, 0x80000000u, 0, 0), 0ull);
    // unknown SVC numbers abort (not tested here); ExitProcess ends the run with code 0
    sv(c, 0x07);
    CHECK(false);   // unreachable
}

} // namespace

int main() {
    fs::path dir = fs::temp_directory_path() / "nxrt_fake_guest";
    fs::remove_all(dir); fs::create_directories(dir);
    write_file(dir / "rtld", make_nso());
    write_file(dir / "main.npdm", make_npdm());

    static GuestFn table[0x1000 / 4] = {};
    table[0] = guest_main;
    static GeneratedModule mod{"rtld", 0x8000000, 0x8000000, 0x8001000, table};
    static GeneratedProgram prog{1, &mod, 0, nullptr, 0x8000000};

    ProcessConfig cfg; cfg.exefs_dir = dir.string(); cfg.name = "fake";
    Process p(cfg);
    g.p = &p;
    std::string err;
    CHECK(p.load(prog, err));
    if (!err.empty()) std::fprintf(stderr, "load: %s\n", err.c_str());
    CHECK_EQ(p.npdm.title_id, 0x0100A410169A4000ull);
    CHECK_EQ(p.npdm.main_thread_priority, 44u);
    CHECK_EQ(p.npdm.main_stack_size, 0x100000u);
    CHECK(p.npdm.has_service("test:svc")); CHECK(p.npdm.has_service("set")); CHECK(!p.npdm.has_service("hid"));
    CHECK_EQ(p.npdm.services.size(), 3u);
    CHECK_EQ(p.npdm.core_mask(), 7ull);
    CHECK_EQ(p.npdm.prio_min, 28u); CHECK_EQ(p.npdm.prio_max, 59u);
    CHECK_EQ(p.npdm.handle_table_size, 0x200u);
    CHECK(p.npdm.svc_mask[1] && p.npdm.svc_mask[23] && !p.npdm.svc_mask[0] && !p.npdm.svc_mask[24]);   // 0x1fffffcf: bits 5..28 -> svc 1..23
    p.services["test:svc"] = [](Process& pr) { return std::make_shared<ITest>(pr); };
    int code = p.run();
    CHECK_EQ(code, 0);
    fs::remove_all(dir);
    TEST_MAIN_END();
}
