// Function analysis on a hand-built module: a `br` through a table of function pointers (a dispatch on an object's type) hands control to other functions and
// takes any index that is not in the table to an address chosen at run time. Such a function returns; its callers go on after the call.
#include "analysis.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
static int fails = 0;

constexpr uint64_t kBase = 0x10000, kTop = 0x10000, kHandler = 0x10300, kDispatch = 0x10200, kTable = 0x10800;

static uint32_t bl(uint64_t pc, uint64_t t) { return 0x94000000u | uint32_t(((t - pc) >> 2) & 0x3ffffff); }

static nxa::Program make_program() {
    nxa::Program p;
    nxa::Module m;
    m.name = "dispatch"; m.base = kBase; m.text_begin = kBase; m.text_end = kBase + 0x400; m.end = kBase + 0x2000;
    m.image.assign(0x1000, 0);
    auto w32 = [&](uint64_t a, uint32_t v) { std::memcpy(&m.image[a - kBase], &v, 4); };
    auto w64 = [&](uint64_t a, uint64_t v) { std::memcpy(&m.image[a - kBase], &v, 8); };
    const uint32_t ret = 0xd65f03c0, stp = 0xa9bf7bfd, ldp = 0xa8c17bfd;
    // dispatch: x8 = table; x2 = table[x9]; br x2
    w32(kDispatch, 0xd2a00028);       // movz x8, #1, lsl #16
    w32(kDispatch + 4, 0xf2810008);   // movk x8, #0x800
    w32(kDispatch + 8, 0xf8697902);   // ldr x2, [x8, x9, lsl #3]
    w32(kDispatch + 12, 0xd61f0040);  // br x2
    w32(kHandler, 0xd28000a0);        // mov x0, #5
    w32(kHandler + 4, ret);
    w32(kTop, stp); w32(kTop + 4, bl(kTop + 4, kHandler)); w32(kTop + 8, bl(kTop + 8, kDispatch)); w32(kTop + 12, 0xd2800020); w32(kTop + 16, ldp); w32(kTop + 20, ret);   // top: handler(); dispatch(); x0 = 1; return
    w64(kTable, kHandler);            // one entry in range; the next word is not code
    p.mods.push_back(std::move(m));
    p.entry = kTop;
    nxa::discover(p);
    return p;
}

int main() {
    nxa::Program p = make_program();
    auto fn = [&](uint64_t e) -> const nxa::Function* { auto it = p.by_entry.find(e); return it == p.by_entry.end() ? nullptr : &p.fns[it->second]; };
    const nxa::Function *d = fn(kDispatch), *h = fn(kHandler), *top = fn(kTop);
    CHECK(d && h && top);
    if (!(d && h && top)) { std::printf("d=%p h=%p top=%p fns=%zu\n", (const void*)d, (const void*)h, (const void*)top, p.fns.size()); for (auto& f : p.fns) std::printf("  %llx tables=%zu noreturn=%d pcs=%zu\n", (unsigned long long)f.entry, f.tables.size(), f.noreturn, f.pcs.size()); return 1; }
    CHECK(d->tables.count(kDispatch + 12));
    CHECK(!d->noreturn);
    CHECK(!h->noreturn);
    CHECK(std::binary_search(top->pcs.begin(), top->pcs.end(), kTop + 12));      // the code after the call is reachable
    CHECK(std::binary_search(top->pcs.begin(), top->pcs.end(), kTop + 20));
    if (!fails) std::printf("analysis_test: ok\n");
    return fails ? 1 : 0;
}
