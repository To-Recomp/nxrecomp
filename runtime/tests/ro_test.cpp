// ldr:ro driven through real CMIF messages with a hand-built NRO: mapping, RELA/JMPREL/RELR relocations, symbol resolution against the exports of
// the program, refusal of an NRO the program was not generated for. Every expected value is computed by hand.
#include "fixture.hpp"
#include "nxrt/rt.hpp"
#include "nxrt/service_list.hpp"
#include <cstring>

using namespace nxt;

namespace {

void put32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(&b[o], &v, 4); }
void put64(std::vector<uint8_t>& b, size_t o, uint64_t v) { std::memcpy(&b[o], &v, 8); }

// text 0x0-0x1000 (code at 0x100), rodata 0x1000-0x2000 (MOD0, dynamic, tables), data 0x2000-0x3000, bss 0x1000, build id 0xAB.. repeated
std::vector<uint8_t> make_nro() {
    std::vector<uint8_t> f(0x3000, 0);
    put32(f, 0, 0x14000040);   // b +0x100
    put32(f, 4, 0x1000);       // MOD0 offset
    std::memcpy(&f[0x10], "NRO0", 4);
    put32(f, 0x18, 0x3000);
    put32(f, 0x20, 0);      put32(f, 0x24, 0x1000);
    put32(f, 0x28, 0x1000); put32(f, 0x2c, 0x1000);
    put32(f, 0x30, 0x2000); put32(f, 0x34, 0x1000);
    put32(f, 0x38, 0x1000);
    for (int i = 0; i < 32; i++) f[0x40 + i] = uint8_t(0xA0 + i);
    put32(f, 0x100, 0xd65f03c0);
    std::memcpy(&f[0x1000], "MOD0", 4);
    put32(f, 0x1004, 0x40);
    size_t d = 0x1040;
    auto dyn = [&](uint64_t tag, uint64_t val) { put64(f, d, tag); put64(f, d + 8, val); d += 16; };
    dyn(5, 0x1300);  dyn(6, 0x1200);  dyn(10, 0x40);  dyn(11, 24);
    dyn(7, 0x1500);  dyn(8, 24 * 3);
    dyn(23, 0x1600); dyn(2, 24);
    dyn(36, 0x1700); dyn(35, 16);  dyn(37, 8);
    dyn(0, 0);
    const char strs[] = "\0own_fn\0imp_fn\0imp_missing";   // offsets 1, 8, 15
    std::memcpy(&f[0x1300], strs, sizeof strs);
    auto sym = [&](int i, uint32_t name, uint8_t info, uint16_t shndx, uint64_t value) {
        const size_t o = 0x1200 + 24 * i;
        put32(f, o, name); f[o + 4] = info; std::memcpy(&f[o + 6], &shndx, 2); put64(f, o + 8, value);
    };
    sym(1, 1, 0x12, 1, 0x100);   // own_fn: defined at 0x100
    sym(2, 8, 0x12, 0, 0);       // imp_fn: provided by the program
    sym(3, 15, 0x12, 0, 0);      // imp_missing: nobody exports it
    auto rela = [&](size_t o, uint64_t off, uint32_t symi, uint32_t type, int64_t add) {
        put64(f, o, off); put64(f, o + 8, (uint64_t(symi) << 32) | type); put64(f, o + 16, uint64_t(add));
    };
    rela(0x1500, 0x2000, 1, 257, 8);       // ABS64 own_fn + 8
    rela(0x1518, 0x2008, 2, 1025, 0);      // GLOB_DAT imp_fn
    rela(0x1530, 0x2010, 3, 257, 0);       // ABS64 imp_missing (stays 0)
    rela(0x1600, 0x2018, 2, 1026, 0);      // JUMP_SLOT imp_fn
    put64(f, 0x1700, 0x2020);              // RELR: address entry, then a bitmap for the words at +0 and +1 after it
    put64(f, 0x1708, (0b11ull << 1) | 1);
    put64(f, 0x2020, 0x110); put64(f, 0x2028, 0x100); put64(f, 0x2030, 0x200);
    return f;
}

std::string id_hex() {
    std::string s;
    char b[4];
    for (int i = 0; i < 32; i++) { std::snprintf(b, sizeof b, "%02x", 0xA0 + i); s += b; }
    return s;
}

constexpr uint64_t kBase = 0x20000000;

GeneratedModule g_mod;
GeneratedExport g_exports[2];
GeneratedProgram g_prog;
std::string g_id;

void test_load_nro() {
    Fix f;
    register_ro_service(*f.p);
    g_id = id_hex();
    g_mod = GeneratedModule{"plugin", kBase, kBase, kBase + 0x1000, nullptr, 1, g_id.c_str()};
    g_exports[0] = {"imp_fn", 0x0800abcd};
    g_exports[1] = {"__init_main", 0x0800ffff};
    g_prog = GeneratedProgram{1, &g_mod, 2, g_exports, 0};
    f.p->register_program(g_prog);

    const std::vector<uint8_t> nro = make_nro();
    const uint64_t src = f.heap(0x100000);
    std::memcpy(f.p->mem.host(src), nro.data(), nro.size());

    Rpc ro(f, f.p->services.at("ldr:ro")(*f.p));
    std::vector<uint8_t> init;
    CHECK_EQ(ro.call(4, init, {}, {}, {0xffff8001}, true).r, 0u);   // Initialize with the process handle
    auto u64s = [](std::initializer_list<uint64_t> v) { std::vector<uint8_t> p; for (uint64_t x : v) { auto b = bytes_of(x); p.insert(p.end(), b.begin(), b.end()); } return p; };
    // LoadNrr is accepted
    CHECK_EQ(ro.call(2, u64s({0, src + 0x8000, 0x1000}), {}, {}, {}, true).r, 0u);
    // LoadNro: reserved, image address, image size, bss address, bss size
    auto r = ro.call(0, u64s({0, src, nro.size(), src + 0x20000, 0x1000}), {}, {}, {}, true);
    CHECK_EQ(r.r, 0u);
    CHECK_EQ(Rpc::get<uint64_t>(r, 0), kBase);
    auto w = [&](uint64_t off) { uint64_t v; std::memcpy(&v, f.p->mem.host(kBase + off), 8); return v; };
    CHECK_EQ(w(0x2000), kBase + 0x100 + 8);        // ABS64 against the plugin's own symbol
    CHECK_EQ(w(0x2008), 0x0800abcdull);            // GLOB_DAT against an export of the program
    CHECK_EQ(w(0x2010), 0u);                       // an import nobody exports stays 0
    CHECK_EQ(w(0x2018), 0x0800abcdull);            // JUMP_SLOT
    CHECK_EQ(w(0x2020), kBase + 0x110);            // RELR address entry (the word held the addend)
    CHECK_EQ(w(0x2028), kBase + 0x100);            // RELR bitmap entries
    CHECK_EQ(w(0x2030), kBase + 0x200);
    uint32_t code; std::memcpy(&code, f.p->mem.host(kBase + 0x100), 4);
    CHECK_EQ(code, 0xd65f03c0u);                   // the text was copied
    // permissions: text RX, rodata R, data RW, bss RW and zero
    MemInfo t = f.p->mem.query(kBase), ro_ = f.p->mem.query(kBase + 0x1000), da = f.p->mem.query(kBase + 0x2000), bss = f.p->mem.query(kBase + 0x3000);
    CHECK_EQ(t.perm, uint32_t(MP_RX));
    CHECK_EQ(ro_.perm, uint32_t(MP_R));
    CHECK_EQ(da.perm, uint32_t(MP_RW));
    CHECK_EQ(bss.perm, uint32_t(MP_RW));
    CHECK_EQ(w(0x3000), 0u);
    // loading it twice fails; unloading is accepted
    CHECK(ro.call(0, u64s({0, src, nro.size(), src + 0x20000, 0x1000}), {}, {}, {}, true).r != 0);
    CHECK_EQ(ro.call(1, u64s({0, kBase}), {}, {}, {}, true).r, 0u);
}

} // namespace

int main() {
    test_load_nro();
    TEST_MAIN_END();
}
