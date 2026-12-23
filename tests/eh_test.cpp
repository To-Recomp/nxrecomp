// C++ landing pads: the exception tables are read into landing pads owned by the right functions, and the generated code resumes at a pad when the guest
// unwinder branches to it (see tests/eh_fixture.hpp for the program).
#include "eh_fixture.hpp"
#include "nxrt/rt.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace nxrt;

#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
static int fails = 0;

void f_10000(Ctx&); void f_10100(Ctx&); void f_10200(Ctx&); void f_10300(Ctx&); void f_10400(Ctx&);
static GuestFn lookup(uint64_t a) {
    switch (a) { case 0x10000: return f_10000; case 0x10100: return f_10100; case 0x10200: return f_10200; case 0x10300: return f_10300; case 0x10400: return f_10400; default: return nullptr; }
}
void nxrt_dispatch(Ctx& c, uint64_t t) { if (GuestFn f = lookup(t)) f(c); else throw LandingPad{t, c.x[30]}; }
void nxrt_svc(Ctx&, uint32_t) { std::abort(); }
[[noreturn]] void nxrt_undefined(Ctx&, uint32_t w, uint64_t pc) { std::printf("undefined %08x at %llx\n", w, (unsigned long long)pc); std::abort(); }
[[noreturn]] void nxrt_brk(Ctx&, uint32_t) { std::abort(); }
[[noreturn]] void nxrt_bad_landing_pad(Ctx&, uint64_t t) { std::printf("bad landing pad %llx\n", (unsigned long long)t); std::abort(); }
void nxrt_poll(Ctx&) {}
uint64_t nxrt_sysreg_read(Ctx&, uint32_t) { std::abort(); }
void nxrt_sysreg_write(Ctx&, uint32_t, uint64_t) { std::abort(); }

static void test_tables() {
    nxa::Program p = ehfix::make_program();
    auto fn = [&](uint64_t e) -> const nxa::Function* { auto it = p.by_entry.find(e); return it == p.by_entry.end() ? nullptr : &p.fns[it->second]; };
    CHECK(p.eh_fdes.count(ehfix::kF) && p.eh_fdes.count(ehfix::kM) && p.eh_fdes.size() == 2);
    CHECK(p.eh_pads.size() == 2);
    const nxa::Function *f = fn(ehfix::kF), *m = fn(ehfix::kM), *top = fn(ehfix::kTop);
    CHECK(f && m && top);
    if (!(f && m && top)) return;
    CHECK(f->origin == nxa::Origin::BlTarget || f->origin == nxa::Origin::Eh);
    CHECK(f->pads == std::vector<uint64_t>{ehfix::kPadF});              // reached only because the LSDA names it: nothing branches there
    CHECK(m->pads == std::vector<uint64_t>{ehfix::kPadM});
    CHECK(top->pads.empty());
    CHECK(std::binary_search(f->pcs.begin(), f->pcs.end(), ehfix::kPadF + 8));
    CHECK(!std::binary_search(f->pcs.begin(), f->pcs.end(), ehfix::kPadM));
}

static uint64_t run(GuestFn fn, std::vector<uint8_t>& mem, uint64_t& sp_after, bool& escaped) {
    Ctx c{};
    c.mem = mem.data(); c.sp = 0x8000;
    escaped = false;
    try { fn(c); } catch (const LandingPad&) { escaped = true; }
    sp_after = c.sp;
    return c.x[0];
}

static void test_unwind() {
    std::vector<uint8_t> mem(0x10000);
    uint64_t sp; bool esc;
    // G branches into F's pad through M's frame: M does not own the target, F does and its frame contains the restored sp
    CHECK(run(f_10000, mem, sp, esc) == 42 && !esc);
    CHECK(sp == 0x8000);                                                // the pad's `ldp ..., #16` and the callers' epilogues balance the stack
    // an address inside translated code that no function owns as a landing pad leaves every frame
    Ctx c{}; c.mem = mem.data(); c.sp = 0x8000; esc = false;
    try { f_10400(c); } catch (const LandingPad& lp) { esc = lp.target == ehfix::kNotPad; }
    CHECK(esc);
    // the pad's owner must be on the host stack
    c = Ctx{}; c.mem = mem.data(); c.sp = 0x8000; esc = false;
    try { f_10200(c); } catch (const LandingPad& lp) { esc = lp.target == ehfix::kPadF; }   // M called directly: F's pad is not in this stack, so the exception escapes
    CHECK(esc);
}

int main() {
    test_tables();
    test_unwind();
    if (!fails) std::printf("eh_test: ok\n");
    return fails ? 1 : 0;
}
