// HLE services driven through real CMIF messages (see Rpc in fixture.hpp). Expected values are hand
// computed (calendar dates, parcel bytes, mixing) or taken from the switchbrew layouts.
#include "fixture.hpp"
#include "nxrt/service_list.hpp"
#include "nxrt/nvdrv.hpp"
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace nxt;

namespace {

// Backend whose audio pull callbacks are driven by the test and whose pad is scripted.
struct FakeBackend : HostBackend {
    struct Input : HostInput { PadState* pad; PadState poll() override { return *pad; } };
    struct Sink : AudioSink {
        AudioPull* slot; bool* started;
        void start() override { *started = true; }
        void stop() override { *started = false; }
    };
    PadState pad; AudioPull pull; bool started = false;
    std::unique_ptr<HostInput> make_input() override { auto i = std::make_unique<Input>(); i->pad = &pad; return i; }
    std::unique_ptr<AudioSink> make_audio(uint32_t, uint32_t, AudioPull p) override {
        pull = std::move(p); auto s = std::make_unique<Sink>(); s->slot = &pull; s->started = &started; return s;
    }
};

struct S : Fix {
    std::shared_ptr<FakeBackend> be = std::make_shared<FakeBackend>();
    std::vector<std::string> logs;
    S() {
        p->host = be;
        p->log_hook = [this](const std::string& t, const std::string& l) { logs.push_back(t + ": " + l); };
        services_register_all(*p);
    }
    std::shared_ptr<Interface> make(const char* name) { return p->services.at(name)(*p); }
};

std::vector<uint8_t> i64(int64_t v) { return bytes_of(v); }

void put_cal(std::vector<uint8_t>& v, uint16_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s) {
    uint8_t c[8] = {uint8_t(y & 0xFF), uint8_t(y >> 8), mo, d, h, mi, s, 0};
    append(v, c, 8);
}

// Calendar times follow the guest's time zone, daylight saving included.
void test_time_zone() {
    S s;
    // central Europe in 2026: +1 h, +2 h from 29 March 01:00 UTC to 25 October 01:00 UTC
    s.p->cfg.utc_offset = [](int64_t t) { return t >= 1774746000 && t < 1792890000 ? 7200 : 3600; };
    Rpc mgr(s, s.make("time:u"));
    Rpc zone(s, mgr.call(3).moved[0]);
    uint64_t H = s.heap();
    auto check = [&](int64_t utc, int month, int day, int hour, int32_t offset, int32_t dst, const char* name) {
        auto r = zone.call(101, i64(utc));
        CHECK_EQ(r.data[2], month); CHECK_EQ(r.data[3], day); CHECK_EQ(r.data[4], hour);
        CHECK_EQ(std::string(reinterpret_cast<const char*>(&r.data[16])), std::string(name));
        CHECK_EQ(Rpc::get<int32_t>(r, 24), dst); CHECK_EQ(Rpc::get<int32_t>(r, 28), offset);
        std::vector<uint8_t> pl; put_cal(pl, 2026 + (utc >= 1798759800), uint8_t(month), uint8_t(day), uint8_t(hour), r.data[5], r.data[6]);
        zone.call(202, pl, {}, {{H, 8}});
        int64_t back; std::memcpy(&back, s.p->mem.host(H), 8); CHECK_EQ(back, utc);
    };
    check(1767225600, 1, 1, 1, 3600, 0, "+01");          // 2026-01-01 00:00 UTC
    check(1774745999, 3, 29, 1, 3600, 0, "+01");         // the last second of winter time
    check(1774746000, 3, 29, 3, 7200, 1, "+02");         // 02:00 to 02:59 does not exist
    check(1782864000, 7, 1, 2, 7200, 1, "+02");          // 2026-07-01 00:00 UTC
    check(1798759800, 1, 1, 0, 3600, 0, "+01");          // 2026-12-31 23:30 UTC is already 2027
    s.p->cfg.utc_offset = [](int64_t) { return -12600; };
    auto r = zone.call(101, i64(0));
    CHECK_EQ(Rpc::get<uint16_t>(r, 0), 1969u); CHECK_EQ(r.data[4], 20); CHECK_EQ(r.data[5], 30);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(&r.data[16])), std::string("-0330"));
#ifndef _WIN32
    // no override: the host's zone
    const char* old = std::getenv("TZ");
    const std::string saved = old ? old : "";
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1); tzset();
    s.p->cfg.utc_offset = nullptr;
    r = zone.call(101, i64(1782864000));
    CHECK_EQ(r.data[4], 2); CHECK_EQ(Rpc::get<int32_t>(r, 28), 7200);
    if (old) setenv("TZ", saved.c_str(), 1); else unsetenv("TZ");
    tzset();
#else
    // no override: the host's zone, winter and summer, as the CRT sees it once MSYS2's TZ is out of the way
    _putenv_s("TZ", ""); _tzset();
    s.p->cfg.utc_offset = nullptr;
    for (int64_t utc : {int64_t(1767268800), int64_t(1782907200)}) {          // noon UTC, 1 January and 1 July 2026
        time_t tt = utc; tm lt{};
        CHECK_EQ(localtime_s(&lt, &tt), 0);
        r = zone.call(101, i64(utc));
        CHECK_EQ(r.data[3], lt.tm_mday); CHECK_EQ(r.data[4], lt.tm_hour); CHECK_EQ(r.data[5], lt.tm_min);
        CHECK_EQ(Rpc::get<int32_t>(r, 24), int32_t(lt.tm_isdst > 0));
    }
#endif
}

void test_time() {
    S s;
    s.p->cfg.utc_offset = [](int64_t) { return 0; };
    Rpc tz(s, s.make("time:u")); 
    auto z = tz.call(3);
    CHECK_EQ(z.r, 0u);
    Rpc zone(s, z.moved[0]);
    auto cal = [&](int64_t t) { return zone.call(101, i64(t)); };
    auto r = cal(0);
    CHECK_EQ(r.r, 0u);
    CHECK_EQ(Rpc::get<uint16_t>(r, 0), 1970u); CHECK_EQ(r.data[2], 1); CHECK_EQ(r.data[3], 1);
    CHECK_EQ(r.data[4], 0); CHECK_EQ(r.data[5], 0); CHECK_EQ(r.data[6], 0);
    CHECK_EQ(Rpc::get<uint32_t>(r, 8), 4u);              // Thursday
    CHECK_EQ(Rpc::get<uint32_t>(r, 12), 0u);             // day of year
    CHECK_EQ(std::string(reinterpret_cast<const char*>(&r.data[16])), std::string("UTC"));
    r = cal(951782400);                                  // 2000-02-29 00:00:00 UTC, a Tuesday, day 59 of the year
    CHECK_EQ(Rpc::get<uint16_t>(r, 0), 2000u); CHECK_EQ(r.data[2], 2); CHECK_EQ(r.data[3], 29);
    CHECK_EQ(Rpc::get<uint32_t>(r, 8), 2u); CHECK_EQ(Rpc::get<uint32_t>(r, 12), 59u);
    r = cal(1700000000);                                 // 2023-11-14 22:13:20 UTC, Tuesday, day 317
    CHECK_EQ(Rpc::get<uint16_t>(r, 0), 2023u); CHECK_EQ(r.data[2], 11); CHECK_EQ(r.data[3], 14);
    CHECK_EQ(r.data[4], 22); CHECK_EQ(r.data[5], 13); CHECK_EQ(r.data[6], 20);
    CHECK_EQ(Rpc::get<uint32_t>(r, 8), 2u); CHECK_EQ(Rpc::get<uint32_t>(r, 12), 317u);
    r = cal(-1);                                         // 1969-12-31 23:59:59, Wednesday, day 364
    CHECK_EQ(Rpc::get<uint16_t>(r, 0), 1969u); CHECK_EQ(r.data[2], 12); CHECK_EQ(r.data[3], 31);
    CHECK_EQ(r.data[4], 23); CHECK_EQ(r.data[5], 59); CHECK_EQ(r.data[6], 59);
    CHECK_EQ(Rpc::get<uint32_t>(r, 8), 3u); CHECK_EQ(Rpc::get<uint32_t>(r, 12), 364u);
    // calendar -> posix
    uint64_t H = s.heap();
    std::vector<uint8_t> pl; put_cal(pl, 2000, 2, 29, 0, 0, 0);
    auto px = zone.call(202, pl, {}, {{H, 8}});
    CHECK_EQ(px.r, 0u); CHECK_EQ(Rpc::get<int32_t>(px), 1);
    int64_t t; std::memcpy(&t, s.p->mem.host(H), 8); CHECK_EQ(t, 951782400);
    // clock objects
    Rpc mgr(s, s.make("time:u"));
    auto uc = mgr.call(0); Rpc clock(s, uc.moved[0]);
    auto now = clock.call(0);
    CHECK(Rpc::get<int64_t>(now) > 1700000000);
    // The SDK does not call GetCurrentTime: it computes "now" from the time shared memory, as below. A record with the
    // wrong size or clock source id makes it fail and the game shows 1970/01/01.
    auto sh = mgr.call(20);
    CHECK_EQ(sh.copied.size(), 1u);
    auto shm = s.p->handles.get_as<KSharedMemory>(sh.copied[0]);
    auto slot = [&](uint64_t at, size_t size, void* out) {      // {u32 counter, pad, 2 x record}
        uint32_t counter = 0; shm->read(at, &counter, 4);
        shm->read(at + 8 + (counter & 1) * size, out, size);
    };
    struct Adjust { int64_t base_ns, multiplier, shift, from, to; uint8_t source[16]; } adj{};
    struct Context { int64_t offset, updated; uint8_t source[16]; } user{};
    static_assert(sizeof(Adjust) == 0x38 && sizeof(Context) == 0x20);
    slot(0x38, sizeof user, &user);
    slot(0xD0, sizeof adj, &adj);
    CHECK(std::memcmp(user.source, adj.source, 16) == 0);
    CHECK(user.source[0] != 0);
    int64_t tick_ns = int64_t(double(s.p->tick()) * 1e9 / 19200000.0);
    int64_t step = ((tick_ns - adj.base_ns) * adj.multiplier >> adj.shift) + adj.from;
    step = adj.multiplier < 0 ? std::max(step, adj.to) : std::min(step, adj.to);
    int64_t computed = (tick_ns + step) / 1000000000 + user.offset;
    CHECK(std::llabs(computed - Rpc::get<int64_t>(now)) <= 2);
}

void test_set_and_apm() {
    S s;
    Rpc set(s, s.make("set"));
    CHECK(std::memcmp(set.call(0).data.data(), "en-US\0\0\0", 8) == 0);
    CHECK_EQ(Rpc::get<int32_t>(set.call(3)), 18);
    CHECK_EQ(Rpc::get<int32_t>(set.call(4)), 1);
    uint64_t H = s.heap();
    auto l = set.call(1, {}, {}, {{H, 18 * 8}});
    CHECK_EQ(Rpc::get<int32_t>(l), 18);
    CHECK(std::memcmp(s.p->mem.host(H + 8), "en-US", 5) == 0);
    CHECK(std::memcmp(s.p->mem.host(H + 16), "fr\0", 3) == 0);
    CHECK(std::memcmp(set.call(2, bytes_of(int32_t(3))).data.data(), "de", 2) == 0);
    CHECK(set.call(2, bytes_of(int32_t(99))).r != 0);
    Rpc apm(s, s.make("apm"));
    auto sess = apm.call(0);
    Rpc as(s, sess.moved[0]);
    std::vector<uint8_t> pl; uint32_t mode = 1, cfg = 0x20004; append(pl, &mode, 4); append(pl, &cfg, 4);
    CHECK_EQ(as.call(0, pl).r, 0u);
    CHECK_EQ(Rpc::get<uint32_t>(as.call(1, bytes_of(mode))), 0x20004u);
    CHECK_EQ(Rpc::get<uint32_t>(as.call(1, bytes_of(uint32_t(0)))), 0x00010000u);
}

void test_applet() {
    S s;
    Rpc oe(s, s.make("appletOE"));
    auto px = oe.call(0, bytes_of(uint64_t(0)));
    Rpc proxy(s, px.moved[0]);
    auto csg = proxy.call(0); Rpc common(s, csg.moved[0]);
    auto ev = common.call(0);
    CHECK_EQ(ev.copied.size(), 1u);
    auto event = s.p->handles.get_as<KReadableEvent>(ev.copied[0]);
    CHECK(event && event->is_signaled());                         // the launch focus message is pending
    CHECK_EQ(Rpc::get<uint32_t>(common.call(1)), 15u);            // FocusStateChanged
    CHECK(!event->is_signaled());
    CHECK_EQ(common.call(1).r, 0x680u);                           // no more messages
    CHECK_EQ(Rpc::get<uint8_t>(common.call(5)), 1);               // docked
    CHECK_EQ(Rpc::get<uint8_t>(common.call(9)), 1);               // in focus
    CHECK_EQ(Rpc::get<uint8_t>(common.call(8)), 0);
    auto res = common.call(60);
    CHECK_EQ(Rpc::get<int32_t>(res, 0), 1920); CHECK_EQ(Rpc::get<int32_t>(res, 4), 1080);
    auto fn = proxy.call(20); Rpc funcs(s, fn.moved[0]);
    CHECK(std::memcmp(funcs.call(21).data.data(), "en-US", 5) == 0);
    CHECK_EQ(Rpc::get<uint8_t>(funcs.call(40)), 1);
    auto sc = proxy.call(1); Rpc self(s, sc.moved[0]);
    CHECK_EQ(Rpc::get<uint64_t>(self.call(40)), 1ull);            // managed layer id
    auto wc = proxy.call(2); Rpc win(s, wc.moved[0]);
    CHECK_EQ(win.call(10).r, 0u);
}

void test_lm() {
    S s;
    Rpc lm(s, s.make("lm"));
    auto lg = lm.call(0, {}, {}, {}, {}, true);
    Rpc logger(s, lg.moved[0]);
    uint64_t H = s.heap();
    // LogPacketHeader: pid, tid, flags(head|tail = 3), pad, severity 2 (warn), verbosity 0, payload size 14
    uint8_t* b = s.p->mem.host(H);
    std::memset(b, 0, 0x100);
    b[16] = 3; b[18] = 2;
    uint32_t psz = 2 + 5 + 2 + 5; std::memcpy(b + 20, &psz, 4);
    uint8_t* d = b + 0x18;
    d[0] = 6; d[1] = 5; std::memcpy(d + 2, "mymod", 5);          // module
    d[7] = 2; d[8] = 5; std::memcpy(d + 9, "hello", 5);          // message
    CHECK_EQ(logger.call(0, {}, {{H, 0x18 + psz}}).r, 0u);
    CHECK_EQ(s.logs.size(), 1u);
    CHECK_EQ(s.logs[0], std::string("guest-log: warn mymod: hello"));
    // two packets: head only then tail only are concatenated
    std::memset(b, 0, 0x100);
    b[16] = 1; b[18] = 1; psz = 2 + 3; std::memcpy(b + 20, &psz, 4); d[0] = 2; d[1] = 3; std::memcpy(d + 2, "abc", 3);
    CHECK_EQ(logger.call(0, {}, {{H, 0x18 + psz}}).r, 0u);
    CHECK_EQ(s.logs.size(), 1u);
    b[16] = 2; d[0] = 2; d[1] = 3; std::memcpy(d + 2, "def\0", 3);
    CHECK_EQ(logger.call(0, {}, {{H, 0x18 + psz}}).r, 0u);
    CHECK_EQ(s.logs.size(), 2u);
    CHECK_EQ(s.logs[1], std::string("guest-log: info : abcdef"));
}

void test_audout() {
    S s;
    Rpc mgr(s, s.make("audout:u"));
    uint64_t H = s.heap();
    std::vector<uint8_t> pl; uint32_t rate = 48000; uint16_t ch = 2, rsv = 0; uint64_t aruid = 0;
    append(pl, &rate, 4); append(pl, &ch, 2); append(pl, &rsv, 2); append(pl, &aruid, 8);
    auto o = mgr.call(1, pl, {{H, 0x20}}, {{H + 0x100, 0x20}}, {0x1234});
    CHECK_EQ(o.r, 0u);
    CHECK_EQ(Rpc::get<uint32_t>(o, 0), 48000u); CHECK_EQ(Rpc::get<uint32_t>(o, 4), 2u); CHECK_EQ(Rpc::get<uint32_t>(o, 8), 2u);
    Rpc out(s, o.moved[0]);
    CHECK_EQ(Rpc::get<uint32_t>(out.call(0)), 1u);                 // stopped
    auto evh = out.call(4);
    auto event = s.p->handles.get_as<KReadableEvent>(evh.copied[0]);
    // two buffers of 100 and 50 stereo frames; samples encode (buffer, frame) so the mix is checkable
    int16_t* b1 = reinterpret_cast<int16_t*>(s.p->mem.host(H + 0x1000));
    int16_t* b2 = reinterpret_cast<int16_t*>(s.p->mem.host(H + 0x2000));
    for (int i = 0; i < 100; i++) { b1[2 * i] = int16_t(i + 1); b1[2 * i + 1] = int16_t(-(i + 1)); }
    for (int i = 0; i < 50; i++) { b2[2 * i] = int16_t(1000 + i); b2[2 * i + 1] = int16_t(2000 + i); }
    auto desc = [&](uint64_t at, uint64_t ptr, uint64_t bytes) {
        uint64_t d[5] = {0, ptr, bytes, bytes, 0}; std::memcpy(s.p->mem.host(at), d, sizeof d); };
    desc(H + 0x300, H + 0x1000, 400); desc(H + 0x340, H + 0x2000, 200);
    CHECK_EQ(out.call(3, bytes_of(uint64_t(0xAAAA)), {{H + 0x300, 0x28}}).r, 0u);
    CHECK_EQ(out.call(3, bytes_of(uint64_t(0xBBBB)), {{H + 0x340, 0x28}}).r, 0u);
    CHECK_EQ(Rpc::get<uint8_t>(out.call(6, bytes_of(uint64_t(0xAAAA)))), 1);
    CHECK_EQ(Rpc::get<uint8_t>(out.call(6, bytes_of(uint64_t(0xCCCC)))), 0);
    CHECK_EQ(Rpc::get<uint32_t>(out.call(9)), 2u);
    CHECK_EQ(out.call(1).r, 0u);
    CHECK(s.be->started);
    CHECK_EQ(Rpc::get<uint32_t>(out.call(0)), 0u);                 // started
    std::vector<int16_t> mix(120 * 2);
    s.be->pull(mix.data(), 120);
    CHECK_EQ(mix[0], 1); CHECK_EQ(mix[1], -1); CHECK_EQ(mix[2 * 99], 100); CHECK_EQ(mix[2 * 99 + 1], -100);
    CHECK_EQ(mix[2 * 100], 1000); CHECK_EQ(mix[2 * 119 + 1], 2019);        // first 20 frames of buffer 2
    CHECK(event->is_signaled());
    auto rel = out.call(5, {}, {}, {{H + 0x400, 0x40}});
    CHECK_EQ(Rpc::get<uint32_t>(rel), 1u);
    uint64_t tag; std::memcpy(&tag, s.p->mem.host(H + 0x400), 8); CHECK_EQ(tag, 0xAAAAull);
    CHECK(!event->is_signaled());
    CHECK_EQ(Rpc::get<uint64_t>(out.call(10)), 120ull);
    s.be->pull(mix.data(), 60);                                    // 30 frames left of buffer 2, then silence
    CHECK_EQ(mix[0], 1020); CHECK_EQ(mix[2 * 29 + 1], 2049); CHECK_EQ(mix[2 * 30], 0); CHECK_EQ(mix[2 * 59 + 1], 0);
    CHECK_EQ(Rpc::get<uint32_t>(out.call(5, {}, {}, {{H + 0x400, 0x40}})), 1u);
    std::memcpy(&tag, s.p->mem.host(H + 0x400), 8); CHECK_EQ(tag, 0xBBBBull);
    CHECK_EQ(Rpc::get<uint64_t>(out.call(10)), 150ull);
    // stopped streams output silence and keep their queue
    CHECK_EQ(out.call(3, bytes_of(uint64_t(0xDDDD)), {{H + 0x300, 0x28}}).r, 0u);
    CHECK_EQ(out.call(2).r, 0u);
    mix.assign(mix.size(), 7); s.be->pull(mix.data(), 10);
    CHECK_EQ(mix[0], 0); CHECK_EQ(Rpc::get<uint32_t>(out.call(9)), 1u);
    CHECK_EQ(Rpc::get<uint8_t>(out.call(11)), 1);                  // flush returns the pending buffer
    CHECK_EQ(Rpc::get<uint32_t>(out.call(5, {}, {}, {{H + 0x400, 0x40}})), 1u);
}

void test_hid() {
    S s;
    Rpc hid(s, s.make("hid"));
    auto ar = hid.call(0, bytes_of(uint64_t(0x50)));
    Rpc res(s, ar.moved[0]);
    auto sh = res.call(0);
    CHECK_EQ(sh.copied.size(), 1u);
    auto shm = s.p->handles.get_as<KSharedMemory>(sh.copied[0]);
    CHECK(shm && shm->size == 0x40000);
    std::vector<uint8_t> st; uint32_t style = 1; uint64_t aruid = 0x50; append(st, &style, 4); append(st, "\0\0\0\0", 4); append(st, &aruid, 8);   // u32, pad, u64 (natural alignment)
    CHECK_EQ(hid.call(100, st).r, 0u);
    CHECK_EQ(Rpc::get<uint32_t>(hid.call(101, bytes_of(aruid))), 1u);
    s.be->pad.connected = true; s.be->pad.buttons = NPAD_A | NPAD_Plus; s.be->pad.lx = 12345; s.be->pad.ry = -777;
    CHECK_EQ(hid.call(103, bytes_of(aruid)).r, 0u);
    // wait for the updater thread to publish samples
    auto rd64 = [&](uint64_t off) { uint64_t v; shm->read(off, &v, 8); return v; };
    // Offsets derived by hand from the libnx structures: npad 0 at 0x9A00; FullKey lifo at +0x28 (style u32 @0, assignment u32 @4,
    // full key colour 0xC @8, joy colour 0x14 @0x14); lifo header 0x20 bytes {timestamp, buffer count 17, tail, count}; entries 0x30 each.
    const uint64_t npad = 0x9A00, lifo = npad + 0x28, entries = lifo + 0x20;
    bool ok = false;
    for (int i = 0; i < 500 && !ok; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); ok = rd64(lifo + 24) >= 2; }
    CHECK(ok);
    uint32_t style_set; shm->read(npad, &style_set, 4);
    CHECK_EQ(style_set, 1u);
    CHECK_EQ(rd64(lifo + 8), 17ull);
    uint64_t tail = rd64(lifo + 16);
    CHECK(tail < 17);
    CHECK(rd64(lifo + 24) <= 16);                                   // the count saturates at 16, never 17
    CHECK(rd64(lifo) > 0);                                           // timestamp (system tick)
    uint64_t e = entries + tail * 0x30;
    CHECK_EQ(rd64(e + 16), uint64_t(NPAD_A | NPAD_Plus));            // buttons: A = bit 0, Plus = bit 10 -> 0x401
    CHECK_EQ(rd64(e + 16), 0x401ull);
    int32_t lx, ry; shm->read(e + 24, &lx, 4); shm->read(e + 36, &ry, 4);
    CHECK_EQ(lx, 12345); CHECK_EQ(ry, -777);
    uint32_t attr; shm->read(e + 40, &attr, 4); CHECK_EQ(attr, 3u);   // connected | wired
    CHECK_EQ(rd64(e), 2 * rd64(e + 8));                              // the entry's atomic counter is even (readers retry on odd) and tracks the state's sampling number
    // the sampling number grows by one per entry: the previous slot holds number-1
    uint64_t prev = entries + ((tail + 16) % 17) * 0x30;
    CHECK_EQ(rd64(prev + 8) + 1, rd64(e + 8));
    // ring behaviour: after enough updates the count stays 16 and the tail wraps modulo 17
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK_EQ(rd64(lifo + 24), 16ull);
    CHECK(rd64(lifo + 16) < 17);
    // scripted input: a press scheduled by the configuration shows up without any host pad
    s.be->pad = PadState{};
    s.p->cfg.scripted_input.push_back(ScriptedInput{uint64_t(NPAD_B), 0.0, 3600.0, true, 16384, -16384, 0, 0});
    ok = false;
    for (int i = 0; i < 500 && !ok; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        uint64_t t2 = rd64(lifo + 16), e2 = entries + t2 * 0x30;
        int32_t sx, sy; shm->read(e2 + 24, &sx, 4); shm->read(e2 + 28, &sy, 4);
        ok = rd64(e2 + 16) == uint64_t(NPAD_B) && sx == 16384 && sy == -16384;
    }
    CHECK(ok);
    s.p->cfg.scripted_input.clear();
    // --control: a line appended to the file while the game runs is a press that starts now; lines present at the start are ignored
    {
        std::string path = (std::filesystem::temp_directory_path() / "nxrt_control_test.txt").string();
        { std::ofstream o(path); o << "press X 3600\n"; }
        s.p->cfg.control_file = path;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto held = [&](uint64_t bit) { uint64_t t4 = rd64(lifo + 16); return rd64(entries + t4 * 0x30 + 16) == bit; };
        CHECK(!held(NPAD_X));
        { std::ofstream o(path, std::ios::app); o << "press Y 3600\nstick 1 0 3600\n"; }
        ok = false;
        for (int i = 0; i < 500 && !ok; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); ok = held(NPAD_Y); }
        CHECK(ok);
        int32_t cx; shm->read(entries + rd64(lifo + 16) * 0x30 + 24, &cx, 4); CHECK_EQ(cx, 32767);
        // an absolute start time: a press scheduled far ahead is not held now, one whose time has come is
        s.p->cfg.scripted_input.clear();
        { std::ofstream o(path, std::ios::app); o << "press X 3600 100000\n"; }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(!held(NPAD_X));
        { std::ofstream o(path, std::ios::app); o << "press X 3600 0.001\n"; }
        ok = false;
        for (int i = 0; i < 500 && !ok; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); ok = held(NPAD_X); }
        CHECK(ok);
        s.p->cfg.control_file.clear(); s.p->cfg.scripted_input.clear();
        std::filesystem::remove(path);
    }
    s.be->pad.connected = true; s.be->pad.buttons = NPAD_A | NPAD_Plus; s.be->pad.lx = 12345; s.be->pad.ry = -777;
    // the guest sees the same bytes in its mapping, and host updates keep flowing into it
    Ctx& c = s.tmain->ctx; c.rt = s.tmain; c.mem = s.p->mem.base();
    uint64_t at = layout::kAliasBase;
    CHECK_EQ(sv(c, 0x13, sh.copied[0], at, 0x40000, 1), 0ull);
    uint64_t t0 = *reinterpret_cast<uint64_t*>(s.p->mem.host(at + lifo + 16));
    bool moved = false;
    for (int i = 0; i < 500 && !moved; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); moved = *reinterpret_cast<uint64_t*>(s.p->mem.host(at + lifo + 16)) != t0; }
    CHECK(moved);
    CHECK_EQ(sv(c, 0x14, sh.copied[0], at, 0x40000), 0ull);
    // no host pad: the virtual controller stays connected (a console always has one) with no buttons held
    s.be->pad = PadState{};
    ok = false;
    for (int i = 0; i < 500 && !ok; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        uint64_t t3 = rd64(lifo + 16), e3 = entries + t3 * 0x30;
        shm->read(npad, &style_set, 4); ok = style_set == 1 && rd64(e3 + 16) == 0;
    }
    CHECK(ok);
}

void test_vi_and_nvdrv() {
    S s;
    Rpc root(s, s.make("vi:u"));
    auto ds = root.call(0, bytes_of(uint32_t(0)));
    Rpc disp(s, ds.moved[0]);
    uint64_t H = s.heap();
    auto name = std::vector<uint8_t>(0x40, 0); std::memcpy(name.data(), "Default", 7);
    auto od = disp.call(1010, name);
    CHECK_EQ(od.r, 0u); CHECK_EQ(Rpc::get<uint64_t>(od), 1ull);
    auto res = disp.call(1102, bytes_of(uint64_t(1)));
    CHECK_EQ(Rpc::get<int64_t>(res, 0), 1920); CHECK_EQ(Rpc::get<int64_t>(res, 8), 1080);
    std::vector<uint8_t> ol = name; uint64_t layer = 1, aruid = 0; append(ol, &layer, 8); append(ol, &aruid, 8);
    auto ly = disp.call(2020, ol, {}, {{H, 0x100}}, {}, true);
    CHECK_EQ(ly.r, 0u); CHECK_EQ(Rpc::get<int64_t>(ly), 0x3C);
    // parcel: header {payload size 0x28, payload offset 0x10, objects size 4, objects offset 0x38}, flat binder object
    // {type 2, flags 0, binder id 1, cookie 0, "dispdrv\0"} then the object offset table
    uint32_t w[4]; std::memcpy(w, s.p->mem.host(H), 16);
    CHECK_EQ(w[0], 0x28u); CHECK_EQ(w[1], 0x10u); CHECK_EQ(w[2], 4u); CHECK_EQ(w[3], 0x38u);
    int32_t type; std::memcpy(&type, s.p->mem.host(H + 0x10), 4); CHECK_EQ(type, 2);
    int64_t id; std::memcpy(&id, s.p->mem.host(H + 0x18), 8); CHECK_EQ(id, 1);
    CHECK(std::memcmp(s.p->mem.host(H + 0x28), "dispdrv\0", 8) == 0);
    auto ld = disp.call(1000, {}, {}, {{H + 0x200, 0x60}});
    CHECK_EQ(Rpc::get<uint64_t>(ld), 1ull);
    CHECK(std::memcmp(s.p->mem.host(H + 0x200), "Default", 8) == 0);
    auto ve = disp.call(5202, bytes_of(uint64_t(1)));
    CHECK_EQ(ve.copied.size(), 1u);
    auto vev = s.p->handles.get_as<KReadableEvent>(ve.copied[0]);
    bool fired = false;
    for (int i = 0; i < 400 && !fired; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); fired = vev->is_signaled(); }
    CHECK(fired);
    // nvdrv
    Rpc nv(s, s.make("nvdrv"));
    CHECK_EQ(nv.call(3, bytes_of(uint32_t(0x100000)), {}, {}, {0x10, 0x11}).r, 0u);
    auto open_dev = [&](const char* path) {
        std::memset(s.p->mem.host(H + 0x300), 0, 0x40); std::strcpy(reinterpret_cast<char*>(s.p->mem.host(H + 0x300)), path);
        auto op = nv.call(0, {}, {{H + 0x300, 0x40}});
        CHECK_EQ(Rpc::get<uint32_t>(op, 4), 0u);
        return Rpc::get<int32_t>(op, 0);
    };
    // ioctl helper: argument block in/out through A and B buffers, returns the nvdrv result
    auto ioctl = [&](int32_t fd, uint32_t code, std::vector<uint8_t>& blk) {
        uint64_t in = H + 0x1000, out = H + 0x2000;
        std::memcpy(s.p->mem.host(in), blk.data(), blk.size());
        std::vector<uint8_t> pl; append(pl, &fd, 4); append(pl, &code, 4);
        auto r = nv.call(1, pl, {{in, blk.size()}}, {{out, blk.size()}});
        std::memcpy(blk.data(), s.p->mem.host(out), blk.size());
        return Rpc::get<uint32_t>(r);
    };
    auto w32 = [](std::vector<uint8_t>& v, size_t o, uint32_t x) { std::memcpy(&v[o], &x, 4); };
    auto r32 = [](const std::vector<uint8_t>& v, size_t o) { uint32_t x; std::memcpy(&x, &v[o], 4); return x; };
    auto w64 = [](std::vector<uint8_t>& v, size_t o, uint64_t x) { std::memcpy(&v[o], &x, 8); };
    auto r64 = [](const std::vector<uint8_t>& v, size_t o) { uint64_t x; std::memcpy(&x, &v[o], 8); return x; };
    int32_t nvmap = open_dev("/dev/nvmap");
    CHECK_EQ(nvmap, 1);
    // nvmap: CREATE 0xC0080101 (size rounds up to a page), ALLOC 0xC0200104, PARAM 0xC00C0109
    std::vector<uint8_t> cr(8, 0); w32(cr, 0, 0x1800);
    CHECK_EQ(ioctl(nvmap, 0xC0080101, cr), 0u);
    uint32_t handle = r32(cr, 4);
    CHECK(handle != 0);
    std::vector<uint8_t> al(0x20, 0); w32(al, 0, handle); w32(al, 12, 0x20000); al[16] = 0; w64(al, 24, 0);
    CHECK_EQ(ioctl(nvmap, 0xC0200104, al), (uint32_t)nv::InsufficientMemory);       // no backing address: refused
    w64(al, 24, H + 0x10000);
    CHECK_EQ(ioctl(nvmap, 0xC0200104, al), 0u);
    std::vector<uint8_t> pa(12, 0); w32(pa, 0, handle); w32(pa, 4, 1);               // size
    CHECK_EQ(ioctl(nvmap, 0xC00C0109, pa), 0u); CHECK_EQ(r32(pa, 8), 0x2000u);
    w32(pa, 4, 2); CHECK_EQ(ioctl(nvmap, 0xC00C0109, pa), 0u); CHECK_EQ(r32(pa, 8), 0x20000u);
    w32(pa, 4, 99); CHECK_EQ(ioctl(nvmap, 0xC00C0109, pa), (uint32_t)nv::BadParameter);
    // ctrl-gpu GET_CHARACTERISTICS 0xC0B04705
    int32_t ctrl = open_dev("/dev/nvhost-ctrl-gpu");
    std::vector<uint8_t> ch(0xB0, 0);
    CHECK_EQ(ioctl(ctrl, 0xC0B04705, ch), 0u);
    CHECK_EQ(r64(ch, 0), 0xA0ull);
    CHECK_EQ(r32(ch, 16), 0x120u); CHECK_EQ(r32(ch, 20), 0xBu); CHECK_EQ(r32(ch, 24), 0xA1u);   // arch, impl, rev
    CHECK_EQ(r64(ch, 16 + 16), 0x40000ull);                                                       // L2 cache size
    CHECK_EQ(r64(ch, 16 + 80), 0x55ull);                                                          // flags
    CHECK_EQ(r32(ch, 16 + 88), 0x902Du); CHECK_EQ(r32(ch, 16 + 92), 0xB197u);                     // 2D, 3D class
    CHECK_EQ(r64(ch, 16 + 144), 0x6230326d67ull);                                                 // "gm20b"
    auto cev = nv.call(4, [] { std::vector<uint8_t> v; int32_t fd = 2; uint32_t e = 1; append(v, &fd, 4); append(v, &e, 4); return v; }());
    CHECK_EQ(cev.copied.size(), 1u);
    // as-gpu: ALLOC_SPACE 0xC0182102, MAP_BUFFER_EX 0xC0284106, UNMAP 0xC0084105, GET_VA_REGIONS 0xC0404108
    int32_t as = open_dev("/dev/nvhost-as-gpu");
    std::vector<uint8_t> vr(0x40, 0);
    CHECK_EQ(ioctl(as, 0xC0404108, vr), 0u);
    CHECK_EQ(r32(vr, 8), 0x30u); CHECK_EQ(r64(vr, 16), 0x20000000ull); CHECK_EQ(r64(vr, 40), 0x400000000ull);
    CHECK_EQ(r64(vr, 32), (0x400000000ull - 0x20000000ull) / 0x1000);
    std::vector<uint8_t> mp(0x28, 0); w32(mp, 8, handle); w32(mp, 12, 0x1000); w64(mp, 24, 0x2000);
    CHECK_EQ(ioctl(as, 0xC0284106, mp), 0u);
    uint64_t va = r64(mp, 32);
    CHECK(va >= 0x20000000ull && va % 0x1000 == 0);
    NvState& nst = nv_state(*s.p);
    CHECK_EQ(nst.gpu_maps.at(va).guest, H + 0x10000);
    std::vector<uint8_t> mp2(0x28, 0); w32(mp2, 8, handle); w32(mp2, 12, 0x1000); w64(mp2, 24, 0x1000);
    CHECK_EQ(ioctl(as, 0xC0284106, mp2), 0u);
    CHECK(r64(mp2, 32) >= va + 0x2000);                                                          // disjoint from the first mapping
    std::vector<uint8_t> um(8, 0); w64(um, 0, va);
    CHECK_EQ(ioctl(as, 0xC0084105, um), 0u);
    CHECK_EQ(ioctl(as, 0xC0084105, um), (uint32_t)nv::BadParameter);                              // already unmapped
    // channel: ALLOC_GPFIFO_EX2 0xC018481B returns the syncpoint of the channel in the fence
    int32_t gpu = open_dev("/dev/nvhost-gpu");
    std::vector<uint8_t> gf(0x18, 0); w32(gf, 0, 0x800);
    CHECK_EQ(ioctl(gpu, 0xC018481B, gf), 0u);
    CHECK(r32(gf, 12) != 0);
    CHECK_EQ(Rpc::get<uint32_t>(nv.call(2, bytes_of(int32_t(nvmap)))), 0u);
    CHECK_EQ(Rpc::get<uint32_t>(nv.call(2, bytes_of(int32_t(nvmap)))), (uint32_t)nv::BadParameter);
}

void test_acc_pctl_csrng() {
    S s;
    Rpc acc(s, s.make("acc:u0"));
    CHECK_EQ(Rpc::get<int32_t>(acc.call(0)), 1);
    uint64_t H = s.heap();
    auto lst = acc.call(2, {}, {}, {{H, 0x80}});
    CHECK_EQ(lst.r, 0u);
    uint8_t uid[16]; std::memcpy(uid, s.p->mem.host(H), 16);
    CHECK_EQ(uid[0], 1); CHECK_EQ(uid[8], 2);
    auto pf = acc.call(5, std::vector<uint8_t>(uid, uid + 16));
    Rpc prof(s, pf.moved[0]);
    auto base = prof.call(1);
    CHECK(std::memcmp(&base.data[0x18], "Player", 6) == 0);
    Rpc pctl(s, s.make("pctl"));
    auto sv_ = pctl.call(0, bytes_of(uint64_t(0)), {}, {}, {}, true);
    Rpc pc(s, sv_.moved[0]);
    CHECK_EQ(Rpc::get<uint8_t>(pc.call(1031)), 0);
    Rpc rng(s, s.make("csrng"));
    std::memset(s.p->mem.host(H), 0, 64);
    CHECK_EQ(rng.call(0, {}, {}, {{H, 64}}).r, 0u);
    int nz = 0; for (int i = 0; i < 64; i++) nz += s.p->mem.host(H)[i] != 0;
    CHECK(nz > 40);
}

void test_sm() {
    S s;
    Rpc sm(s, s.p->named_ports.at("sm:")(*s.p));
    auto name = [](const char* n) { std::vector<uint8_t> v(8, 0); std::memcpy(v.data(), n, std::strlen(n)); return v; };
    CHECK_EQ(sm.call(1, name("set")).r, 0x415u);                  // GetService before Initialize
    CHECK_EQ(sm.call(0, bytes_of(uint64_t(0)), {}, {}, {}, true).r, 0u);
    auto g = sm.call(1, name("set"));
    CHECK_EQ(g.r, 0u); CHECK_EQ(g.moved.size(), 1u);
    Rpc set(s, g.moved[0]);
    CHECK_EQ(Rpc::get<int32_t>(set.call(4)), 1);
    // with an access list (main.npdm) names outside it are refused with ResultNotAllowed, not aborted on
    s.p->npdm.services.push_back({"set", false});
    CHECK_EQ(sm.call(1, name("hid")).r, 0x1015u);
    CHECK_EQ(sm.call(1, name("set")).r, 0u);
    // TIPC flavour (type = 16 + command): Initialize with a pid, then GetService("set") returning a move handle
    auto w32 = [&](uint8_t* m, size_t o, uint32_t v) { std::memcpy(m + o, &v, 4); };
    auto r32 = [&](const uint8_t* m, size_t o) { uint32_t v; std::memcpy(&v, m + o, 4); return v; };
    auto sm2 = std::make_shared<HleConn>(); sm2->objects.push_back(s.p->named_ports.at("sm:")(*s.p));
    uint64_t t = s.tmain->tls; uint8_t* m = s.p->mem.host(t);
    std::memset(m, 0, 0x100);
    w32(m, 0, 16); w32(m, 4, (1u << 31) | 0); w32(m, 8, 1);       // type 16, pid descriptor, no raw data
    CHECK_EQ(hle_session_request(*s.p, *s.tmain, sm2, t, 0x100), 0u);
    CHECK_EQ(r32(m, 0), 16u); CHECK_EQ(r32(m, 4), 1u); CHECK_EQ(r32(m, 8), 0u);          // result 0
    std::memset(m, 0, 0x100);
    w32(m, 0, 17); w32(m, 4, 2); std::memcpy(m + 8, "set", 3);
    CHECK_EQ(hle_session_request(*s.p, *s.tmain, sm2, t, 0x100), 0u);
    CHECK_EQ(r32(m, 0), 17u); CHECK_EQ(r32(m, 4), 0x80000001u); CHECK_EQ(r32(m, 8), 0x20u);
    uint32_t h = r32(m, 12); CHECK_EQ(r32(m, 16), 0u);
    Rpc set2(s, h);
    CHECK_EQ(Rpc::get<int32_t>(set2.call(4)), 1);
}

} // namespace

int main() {
    test_sm();
    test_time();
    test_time_zone();
    test_set_and_apm();
    test_applet();
    test_lm();
    test_audout();
    test_hid();
    test_vi_and_nvdrv();
    test_acc_pctl_csrng();
    TEST_MAIN_END();
}
