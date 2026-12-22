// Unit tests with hand-assembled vectors (assembled with Keystone, expected values worked out by hand):
// decoder fields, integer helpers, bitmask immediates, and analysis of a tiny program with a jump table.
#include "analysis.hpp"
#include "codegen.hpp"
#include "nxrt/a64.hpp"
#include "nxrt/ops.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

using namespace a64;

static void test_decode() {
    Insn i = decode(0xd65f03c0, 0x1000); CHECK(i.op == Op::RET && i.rn == 30);
    i = decode(0x94000002, 0x1000); CHECK(i.op == Op::BL && i.imm == 0x1008);
    i = decode(0x14000000, 0x1000); CHECK(i.op == Op::B && i.imm == 0x1000);
    i = decode(0x540001e8, 0x1004); CHECK(i.op == Op::BCond && i.cond == 8 && i.imm == 0x1040);   // b.hi
    i = decode(0x71000c1f, 0); CHECK(i.op == Op::AddSubImm && i.sub == 1 && i.s == 1 && i.rd == 31 && i.imm == 3 && !i.sf);   // cmp w0,#3
    i = decode(0xd2800140, 0); CHECK(i.op == Op::MovWide && i.sub == 2 && i.imm == 10 && i.sf && i.rd == 0);
    i = decode(0xb0000009, 0x1008); CHECK(i.op == Op::Adr && i.rd == 9 && i.imm == 0x2000);                // adrp
    i = decode(0xb8a0792a, 0); CHECK(i.op == Op::LdStReg && i.sgn && i.size == 2 && i.rd == 10 && i.rn == 9 && i.rm == 0 && i.amt == 2 && i.ext == 3);
    i = decode(0xa9bf7bfd, 0); CHECK(i.op == Op::LdStPair && !i.load && i.mode == 2 && i.imm == -16 && i.rd == 29 && i.ra == 30 && i.rn == 31);
    i = decode(0xa8c17bfd, 0); CHECK(i.op == Op::LdStPair && i.load && i.mode == 1 && i.imm == 16);
    i = decode(0xd40003e1, 0); CHECK(i.op == Op::Svc && i.imm == 0x1f);
    i = decode(0xb4000203, 0x1000); CHECK(i.op == Op::CBZ && i.sub == 0 && i.rd == 3 && i.imm == 0x1040 && i.sf);
    i = decode(0x37380105, 0x1000); CHECK(i.op == Op::TBZ && i.sub == 1 && i.amt == 7 && i.rd == 5 && i.imm == 0x1020);
    i = decode(0x1e222820, 0); CHECK(i.op == Op::Fp2 && i.sub == 2 && i.ftype == 0 && i.rd == 0 && i.rn == 1 && i.rm == 2);   // fadd s0,s1,s2
    i = decode(0xc85ffc41, 0); CHECK(i.op == Op::LdStExcl && i.excl && i.load && i.acq && i.size == 3 && i.rd == 1 && i.rn == 2);   // ldaxr x1,[x2]
    i = decode(0xd53bd040, 0); CHECK(i.op == Op::Mrs && i.imm == 0xDE82 && i.rd == 0);                      // tpidr_el0
    i = decode(0xd53be040, 0); CHECK(i.op == Op::Mrs && i.imm == 0xDF02);                                    // cntvct_el0
    i = decode(0x4e040c20, 0); CHECK(i.op == Op::VCopy && i.aux == 4 && i.opcode == 1 && i.q && i.rd == 0 && i.rn == 1);   // dup v0.4s, w1
    i = decode(0x4c407000, 0); CHECK(i.op == Op::VLdStMulti && i.opcode == 7 && i.load && i.q && i.rn == 0);   // ld1 {v0.16b},[x0]
    i = decode(0xfa450824, 0); CHECK(i.op == Op::CondCmp && i.sub == 1 && i.imm_form && i.amt == 5 && i.imm == 4 && i.cond == 0 && i.rn == 1);
    i = decode(0xd3442c20, 0); CHECK(i.op == Op::Bitfield && i.sub == 2 && i.amt == 4 && i.imm == 11 && i.sf);   // ubfx x0,x1,#4,#8 = ubfm immr 4 imms 11
    i = decode(0xd63f0100, 0); CHECK(i.op == Op::BLR && i.rn == 8);
    i = decode(0x9a821020, 0); CHECK(i.op == Op::CondSel && i.sub == 0 && i.cond == 1 && i.rd == 0 && i.rn == 1 && i.rm == 2);
    i = decode(0x0b020c20, 0); CHECK(i.op == Op::AddSubShift && i.shtype == 0 && i.amt == 3 && !i.sf);
    i = decode(0x00000000, 0); CHECK(i.op == Op::Undef && i.sub == 1);                                       // udf #0
    i = decode(0xe7ffdefe, 0); CHECK(i.op == Op::Undef && i.sub == 0);                                       // SDK trap word
    // bitmask immediates, worked out by hand: N=0 imms=000111 immr=0 (32-bit) -> 0x000000ff replicated every 32 bits
    uint64_t m;
    CHECK(decode_bitmask(0, 0, 7, 32, m) && m == 0x000000ff);
    CHECK(decode_bitmask(1, 0, 0, 64, m) && m == 1);
    CHECK(decode_bitmask(0, 1, 0x3c /*esize 2: 111100*/, 32, m) && m == 0xaaaaaaaa);  // element "01" rotated right by 1 = "10" -> 0xaaaaaaaa
    CHECK(!decode_bitmask(1, 0, 63, 64, m));          // all ones is reserved
}

static void test_ops() {
    using namespace nxrt;
    Ctx c{};
    // 0x7fffffff + 1: result 0x80000000, N=1 Z=0 C=0 V=1
    uint32_t r = ops::add_flags<uint32_t>(c, 0x7fffffff, 1, 0);
    CHECK(r == 0x80000000u && c.n == 1 && c.z == 0 && c.c == 0 && c.vf == 1);
    // 0xffffffff + 1: result 0, Z=1 C=1 V=0
    r = ops::add_flags<uint32_t>(c, 0xffffffffu, 1, 0);
    CHECK(r == 0 && c.n == 0 && c.z == 1 && c.c == 1 && c.vf == 0);
    // cmp 0, 1: result -1, N=1, borrow means C=0, V=0
    r = ops::sub_flags<uint32_t>(c, 0, 1);
    CHECK(r == 0xffffffffu && c.n == 1 && c.z == 0 && c.c == 0 && c.vf == 0);
    // cmp 5, 5: Z=1 C=1
    uint64_t r64 = ops::sub_flags<uint64_t>(c, 5, 5);
    CHECK(r64 == 0 && c.z == 1 && c.c == 1);
    // INT64_MIN - 1 overflows: C=1 (no borrow), V=1
    r64 = ops::sub_flags<uint64_t>(c, 0x8000000000000000ull, 1);
    CHECK(r64 == 0x7fffffffffffffffull && c.vf == 1 && c.c == 1 && c.n == 0);
    // adc with carry in: 0xffffffff + 0 + 1 = 0, C=1
    r = ops::add_flags<uint32_t>(c, 0xffffffffu, 0, 1);
    CHECK(r == 0 && c.c == 1 && c.z == 1);
    CHECK(ops::udiv<uint32_t>(7, 0) == 0);
    CHECK(ops::sdiv<uint32_t>(0x80000000u, 0xffffffffu) == 0x80000000u);
    CHECK(ops::sdiv<uint64_t>(uint64_t(int64_t(-7)), 2) == uint64_t(int64_t(-3)));
    CHECK(ops::rbit<uint32_t>(1) == 0x80000000u);
    CHECK(ops::cls<uint32_t>(0xffffffffu) == 31 && ops::cls<uint32_t>(0) == 31 && ops::cls<uint32_t>(1) == 30);
    CHECK(ops::clz<uint64_t>(1) == 63 && ops::clz<uint32_t>(0) == 32);
    CHECK(ops::shift_val<uint32_t>(0x80000001u, 3, 1) == 0xC0000000u);   // ror #1
    CHECK(ops::shift_val<uint32_t>(0x80000000u, 2, 31) == 0xffffffffu);  // asr #31
    CHECK(ops::extend_val(0xff, 4, 2) == uint64_t(int64_t(-1)) << 2);    // sxtb #2
    CHECK(ops::extend_val(0x1ffff, 1, 0) == 0xffff);                     // uxth
    CHECK(umulh(0xffffffffffffffffull, 0xffffffffffffffffull) == 0xfffffffffffffffeull);
    CHECK(smulh(-1, -1) == 0 && smulh(INT64_MIN, 2) == uint64_t(-1ll));
    CHECK(ops::crc32_update(0xffffffffu, '1', 1, false) == ops::crc32_update(0xffffffffu, 0x31, 1, false));
    // CRC-32 of "123456789" is 0xCBF43926 (init ~0, final xor ~0)
    uint32_t crc = 0xffffffffu;
    for (char ch : std::string("123456789")) crc = ops::crc32_update(crc, uint8_t(ch), 1, false);
    CHECK((crc ^ 0xffffffffu) == 0xCBF43926u);
    crc = 0xffffffffu;
    for (char ch : std::string("123456789")) crc = ops::crc32_update(crc, uint8_t(ch), 1, true);
    CHECK((crc ^ 0xffffffffu) == 0xE3069283u);                          // CRC-32C check value
    // bitfield: ubfx x0,x1,#4,#8: bfm_op kind 2, immr 4, imms 11, wmask 0xfff? -> result (x >> 4) & 0xff
    CHECK(ops::bfm_op<uint64_t>(0, 0x123456, 4, 0xfffull, 0xffull, 11, 2) == 0x45);
    // sbfx: sign extension from bit 11 of 0xf00 >> 4 : field = 0xf0 (8 bits) sign bit set -> 0xffff...f0
    CHECK(ops::bfm_op<uint64_t>(0, 0xf00, 4, 0xfffull, 0xffull, 11, 0) == 0xfffffffffffffff0ull);
    // LSE ldsmin on a byte: min(0x4b, 0x90 as -112) = 0x90; ldsmax gives 0x4b; umin 0x4b; old value returned
    {
        uint8_t mem[16] = {0x4b};
        Ctx m{}; m.mem = mem;
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 5, 0x90) == 0x4b && mem[0] == 0x90);
        mem[0] = 0x4b;
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 4, 0x90) == 0x4b && mem[0] == 0x4b);
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 7, 0x90) == 0x4b && mem[0] == 0x4b);
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 6, 0x90) == 0x4b && mem[0] == 0x90);
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 1, 0x0f) == 0x90 && mem[0] == 0x90);   // ldclr: mem & ~0x0f
        CHECK(ops::atomic_rmw<uint8_t>(m, 0, 8, 0x11) == 0x90 && mem[0] == 0x11);   // swp
    }
    // fp: 1.0f + 2.0f = 3.0f; 0*inf = default NaN
    Ctx f{};
    CHECK(ops::fp_add<float>(f, 1.0f, 2.0f) == 3.0f);
    float nanr = ops::fp_mul<float>(f, 0.0f, std::numeric_limits<float>::infinity());
    CHECK(std::bit_cast<uint32_t>(nanr) == 0x7fc00000u && (f.fpsr & 1));
    // quiet NaN propagation keeps the payload, signaling NaN is quieted
    float snan = std::bit_cast<float>(0x7fa00000u);
    CHECK(std::bit_cast<uint32_t>(ops::fp_add<float>(f, snan, 1.0f)) == 0x7fe00000u);
    // fmax(-0, +0) = +0; fmin(-0, +0) = -0
    CHECK(std::bit_cast<uint32_t>(ops::fp_max<float>(f, -0.0f, 0.0f, false)) == 0);
    CHECK(std::bit_cast<uint32_t>(ops::fp_min<float>(f, 0.0f, -0.0f, false)) == 0x80000000u);
    // fcvtzs of 3.7 = 3, of -3.7 = -3, saturation of 1e20 for 32 bits, NaN -> 0
    CHECK(ops::fp_to_int<float>(f, 3.7f, 3, false, 32, 0) == 3);
    CHECK(ops::fp_to_int<float>(f, -3.7f, 3, false, 32, 0) == uint64_t(int64_t(-3)));
    CHECK(ops::fp_to_int<float>(f, 1e20f, 3, false, 32, 0) == 0x7fffffffu);
    CHECK(ops::fp_to_int<float>(f, std::nanf(""), 3, false, 32, 0) == 0);
    CHECK(ops::fp_to_int<float>(f, 1.5f, 0, true, 32, 0) == 2 && ops::fp_to_int<float>(f, 2.5f, 0, true, 32, 0) == 2);   // ties to even
    CHECK(ops::fp_round_int<double>(f, 2.5, 4, false) == 3.0);        // ties away
}

static void put32(std::vector<uint8_t>& im, size_t off, uint32_t w) { std::memcpy(&im[off], &w, 4); }

static void test_analysis() {
    nxa::Program p;
    nxa::Module m;
    m.name = "t"; m.base = 0x1000; m.text_begin = 0x1000; m.text_end = 0x1304; m.end = 0x3000;
    m.image.assign(0x1100, 0);
    auto W = [&](uint64_t a, uint32_t w) { put32(m.image, a - 0x1000, w); };
    W(0x1000, 0x71000c1f); W(0x1004, 0x540001e8); W(0x1008, 0xb0000009); W(0x100c, 0x91000129); W(0x1010, 0xb8a0792a);
    W(0x1014, 0x8b0a0129); W(0x1018, 0xd61f0120);
    W(0x101c, 0xd2800140); W(0x1020, 0xd65f03c0); W(0x1024, 0xd2800160); W(0x1028, 0xd65f03c0);
    W(0x102c, 0xd2800180); W(0x1030, 0xd65f03c0); W(0x1034, 0xd28001a0); W(0x1038, 0xd65f03c0);
    W(0x103c, 0xd503201f); W(0x1040, 0xd2800000); W(0x1044, 0x9400002f); W(0x1048, 0x1400006e);
    W(0x1100, 0xa9bf7bfd); W(0x1104, 0x9400007f); W(0x1108, 0xa8c17bfd); W(0x110c, 0xd65f03c0);
    W(0x1200, 0xd65f03c0); W(0x1300, 0xd4200020);
    // jump table at 0x2000: 32-bit offsets relative to the table base
    const uint64_t targets[4] = {0x101c, 0x1024, 0x102c, 0x1034};
    for (int k = 0; k < 4; ++k) put32(m.image, 0x1000 + 4 * k, uint32_t(int32_t(int64_t(targets[k]) - 0x2000)));
    p.mods.push_back(m);
    nxa::discover(p);
    const nxa::Function* f0 = nullptr; const nxa::Function* f1 = nullptr; const nxa::Function* f3 = nullptr;
    for (auto& f : p.fns) { if (f.entry == 0x1000) f0 = &f; if (f.entry == 0x1100) f1 = &f; if (f.entry == 0x1300) f3 = &f; }
    CHECK(f0 && f1 && f3);
    if (!(f0 && f1 && f3)) return;
    CHECK(f0->origin == nxa::Origin::Entry && f1->origin == nxa::Origin::BlTarget);
    auto it = f0->tables.find(0x1018);
    CHECK(it != f0->tables.end() && it->second.size() == 4);          // bound from `cmp w0,#3 ; b.hi`: indices 0..3
    if (it != f0->tables.end() && it->second.size() == 4) for (int k = 0; k < 4; ++k) CHECK(it->second[k] == targets[k]);
    CHECK(!f0->noreturn);
    CHECK(f3->noreturn);                                                // brk
    CHECK(f1->noreturn);                                                // its only path calls the brk function
    auto has = [&](const nxa::Function* f, uint64_t pc) { return std::binary_search(f->pcs.begin(), f->pcs.end(), pc); };
    CHECK(has(f0, 0x1044) && !has(f0, 0x1048));                         // nothing after a call that never returns
    CHECK(!has(f1, 0x1108));
    CHECK(p.stats.undecodable_reached == 0);

    // the generated C++ for the dispatcher mentions every table target and the default path
    nxg::FnEnv env;
    env.pcs = &f0->pcs; env.tables = &f0->tables; env.indirect_tail = &f0->indirect_tail;
    env.is_entry = [&](uint64_t a) { return p.by_entry.count(a) != 0; };
    env.fetch = [&](uint64_t a, uint32_t& w) { return p.fetch(a, w); };
    env.is_noreturn = [&](uint64_t a) { auto i2 = p.by_entry.find(a); return i2 != p.by_entry.end() && p.fns[i2->second].noreturn; };
    std::string code = nxg::emit_function(env, 0x1000);
    CHECK(code.find("switch (c.x[9])") != std::string::npos);
    for (uint64_t t : targets) { char b[64]; std::snprintf(b, sizeof b, "case 0x%llxull: goto L_%llx;", (unsigned long long)t, (unsigned long long)t); CHECK(code.find(b) != std::string::npos); }
    CHECK(code.find("f_1100(c);") != std::string::npos);
}

int main() {
    test_decode();
    test_ops();
    test_analysis();
    if (!fails) std::printf("a64_test: ok\n");
    return fails ? 1 : 0;
}
