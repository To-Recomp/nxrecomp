// Maxwell shader translation, end to end: hand-assembled SASS (encodings from the public Maxwell ISA tables) goes through nvnProgramSetShaders,
// is translated to GLSL and rendered; expected pixels are computed by hand. Skips (exit 77) without an OpenGL 4.5 context.
#include "nvn_harness.hpp"
#include "shader/translate.hpp"
#include <cstdlib>
#include <functional>
#include <map>
#ifdef _WIN32
#define NULL_DEVICE "NUL"
#else
#define NULL_DEVICE "/dev/null"
#endif

using namespace nvt;

namespace {

// ---- a tiny Maxwell assembler -------------------------------------------------------------------------------------------------------------------
constexpr uint64_t PT = 7ull << 16;
uint64_t mov32i(int rd, uint32_t imm) { return 0x0100000000000000ull | (uint64_t(imm) << 20) | (0xFull << 12) | PT | uint64_t(rd); }
uint64_t movc(int rd, int bank, int word) { return 0x4C98000000000000ull | (0xFull << 39) | (uint64_t(bank) << 34) | (uint64_t(word) << 20) | PT | uint64_t(rd); }
uint64_t ald(int rd, int addr) { return 0xEFD8000000000000ull | (0xFFull << 39) | (uint64_t(addr) << 20) | (0xFFull << 8) | PT | uint64_t(rd); }
uint64_t ast(int addr, int rs) { return 0xEFF0000000000000ull | (0xFFull << 39) | (uint64_t(addr) << 20) | (0xFFull << 8) | PT | uint64_t(rs); }
uint64_t ipa(int rd, int addr, int op, int rb) { return 0xE000000000000000ull | (uint64_t(op) << 54) | (0xFFull << 39) | (uint64_t(addr) << 28) | (uint64_t(rb) << 20) | PT | (0xFFull << 8) | uint64_t(rd); }
uint64_t mufu(int rd, int ra, int op) { return 0x5080000000000000ull | (uint64_t(op) << 20) | (uint64_t(ra) << 8) | PT | uint64_t(rd); }
uint64_t fmul_r(int rd, int ra, int rb) { return 0x5C68000000000000ull | (uint64_t(rb) << 20) | (uint64_t(ra) << 8) | PT | uint64_t(rd); }
uint64_t texb(int rd, int ra, int rb, int mask) { return 0xDEB8000000000000ull | (uint64_t(2) << 28) | (uint64_t(mask) << 31) | (uint64_t(rb) << 20) | PT | (uint64_t(ra) << 8) | uint64_t(rd); }
uint64_t exit_() { return 0xE30000000007000Full; }
const uint64_t NOPSCHED = 0x001FC00FE2000000ull;     // scheduling word: not interpreted

// Lays the instructions out as the hardware stream: one scheduling word before every three instructions.
std::vector<uint64_t> stream(const std::vector<uint64_t>& insns) {
    std::vector<uint64_t> out;
    for (size_t i = 0; i < insns.size(); i++) { if (i % 3 == 0) out.push_back(NOPSCHED); out.push_back(insns[i]); }
    while (out.size() % 4) out.push_back(0);
    return out;
}

// ---- more encoders (Maxwell ISA tables) and a tiny label-resolving assembler ------------------------------------------------------------------------------
uint64_t pr(int p, bool inv = false) { return (uint64_t(p) << 16) | (uint64_t(inv) << 19); }                    // guard predicate of an instruction
uint64_t Rd_(int r) { return uint64_t(r); }
uint64_t Ra_(int r) { return uint64_t(r) << 8; }
uint64_t Rb_(int r) { return uint64_t(r) << 20; }
uint64_t Rc_(int r) { return uint64_t(r) << 39; }
uint64_t imm20(int v) { return (uint64_t(v) & 0x7FFFF) << 20 | (uint64_t(v < 0) << 56); }                   // 20-bit signed immediate of the I forms
uint64_t cb34(int bank, int word) { return (uint64_t(bank) << 34) | (uint64_t(word) << 20); }
constexpr int RZ_ = 255;

uint64_t iadd(int rd, int ra, int rb, bool na = false, bool nb = false, uint64_t g = PT) { return 0x5C10000000000000ull | (uint64_t(na) << 49) | (uint64_t(nb) << 48) | Rd_(rd) | Ra_(ra) | Rb_(rb) | g; }
uint64_t iadd32i(int rd, int ra, uint32_t imm) { return 0x1C00000000000000ull | (uint64_t(imm) << 20) | PT | Ra_(ra) | Rd_(rd); }
uint64_t iadd3(int rd, int ra, int rb, int rc, uint64_t flags = 0) { return 0x5CC0000000000000ull | flags | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t iscadd(int rd, int ra, int rb, int sh) { return 0x5C18000000000000ull | (uint64_t(sh) << 39) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t shl_i(int rd, int ra, int n) { return 0x3848000000000000ull | imm20(n) | Rd_(rd) | Ra_(ra) | PT; }
uint64_t shr_r(int rd, int ra, int rb, bool sgn) { return 0x5C28000000000000ull | (uint64_t(sgn) << 48) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t shf_lr(int rd, int ra, int rb, int rc, uint64_t flags) { return 0x5BF8000000000000ull | flags | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t lop_i(int rd, int ra, uint32_t imm, int op) { return 0x3840000000000000ull | (uint64_t(op) << 41) | imm20(int(imm)) | (7ull << 48) | Rd_(rd) | Ra_(ra) | PT; }
uint64_t lop32i(int rd, int ra, uint32_t imm, int op) { return 0x0400000000000000ull | (uint64_t(op) << 53) | (uint64_t(imm) << 20) | Rd_(rd) | Ra_(ra) | PT; }
uint64_t lop3_r(int rd, int ra, int rb, int rc, int lut) { return 0x5BE0000000000000ull | (7ull << 48) | (uint64_t(lut) << 28) | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t xmad_r(int rd, int ra, int rb, int rc, uint64_t flags) { return 0x5B00000000000000ull | flags | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
constexpr uint64_t XM_H1A = 1ull << 53, XM_H1B = 1ull << 35, XM_PSL = 1ull << 36, XM_MRG = 1ull << 37, XM_CBCC = 4ull << 50, XM_CHI = 2ull << 50;
uint64_t bfe_r(int rd, int ra, int rb, bool sgn) { return 0x5C00000000000000ull | (uint64_t(sgn) << 48) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t bfi_r(int rd, int ra, int rb, int rc) { return 0x5BF0000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t popc_r(int rd, int rb) { return 0x5C08000000000000ull | Rd_(rd) | Rb_(rb) | PT; }
uint64_t flo_r(int rd, int rb, bool sgn) { return 0x5C30000000000000ull | (uint64_t(sgn) << 48) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t prmt_r(int rd, int ra, int rb, int rc, int mode) { return 0x5BC0000000000000ull | (uint64_t(mode) << 48) | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t imnmx_r(int rd, int ra, int rb, int p, bool sgn) { return 0x5C20000000000000ull | (uint64_t(sgn) << 48) | (uint64_t(p) << 39) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t lea_r(int rd, int ra, int rb, int sh) { return 0x5BD0000000000000ull | (7ull << 48) | (uint64_t(sh) << 39) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t leahi_r(int rd, int ra, int rb, int rc, int sh) { return 0x5BD8000000000000ull | (7ull << 48) | (uint64_t(sh) << 28) | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
enum Cmp { F = 0, LT, EQ, LE, GT, NE, GE, T };
uint64_t isetp_r(int pd, int ra, int rb, Cmp c, bool sgn, uint64_t g = PT) { return 0x5B60000000000000ull | (uint64_t(c) << 49) | (uint64_t(sgn) << 48) | (7ull << 39) | (uint64_t(pd) << 3) | (7ull) | Ra_(ra) | Rb_(rb) | g; }
uint64_t isetp_i(int pd, int ra, int imm, Cmp c, bool sgn) { return 0x3660000000000000ull | (uint64_t(c) << 49) | (uint64_t(sgn) << 48) | (7ull << 39) | (uint64_t(pd) << 3) | 7ull | Ra_(ra) | imm20(imm) | PT; }
uint64_t iset_r(int rd, int ra, int rb, Cmp c, bool sgn, bool bf) { return 0x5B50000000000000ull | (uint64_t(c) << 49) | (uint64_t(sgn) << 48) | (uint64_t(bf) << 44) | (7ull << 39) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t icmp_r(int rd, int ra, int rb, int rc, Cmp c, bool sgn) { return 0x5B40000000000000ull | (uint64_t(c) << 49) | (uint64_t(sgn) << 48) | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t imad_r(int rd, int ra, int rb, int rc, bool sgn = false, bool hi = false) { return 0x5A00000000000000ull | (uint64_t(hi) << 54) | (uint64_t(sgn) << 53) | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t i2f_r(int rd, int rb, int ssz, bool sgn) { return 0x5CB8000000000000ull | (uint64_t(sgn) << 13) | (uint64_t(ssz) << 10) | (2ull << 8) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t f2i_r(int rd, int rb, int dsz, bool sgn, int rm) { return 0x5CB0000000000000ull | (uint64_t(rm) << 39) | (uint64_t(sgn) << 12) | (2ull << 10) | (uint64_t(dsz) << 8) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t i2i_r(int rd, int rb, int dsz, bool dsgn, int ssz, bool ssgn, bool sat_) { return 0x5CE0000000000000ull | (uint64_t(sat_) << 50) | (uint64_t(ssgn) << 13) | (uint64_t(dsgn) << 12) | (uint64_t(ssz) << 10) | (uint64_t(dsz) << 8) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t f2f_r(int rd, int rb, int dsz, int ssz, uint64_t flags = 0) { return 0x5CA8000000000000ull | flags | (uint64_t(ssz) << 10) | (uint64_t(dsz) << 8) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t fadd_r(int rd, int ra, int rb) { return 0x5C58000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t fadd32i(int rd, int ra, float f) { uint32_t u; std::memcpy(&u, &f, 4); return 0x0800000000000000ull | (uint64_t(u) << 20) | Rd_(rd) | Ra_(ra) | PT; }
uint64_t fmul32i(int rd, int ra, float f) { uint32_t u; std::memcpy(&u, &f, 4); return 0x1E00000000000000ull | (uint64_t(u) << 20) | Rd_(rd) | Ra_(ra) | PT; }
uint64_t fset_r(int rd, int ra, int rb, int cmp4, bool bf) { return 0x5800000000000000ull | (uint64_t(cmp4) << 48) | (uint64_t(bf) << 52) | (7ull << 39) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t fsetp_i(int pd, int ra, float f, int cmp4) { uint32_t u; std::memcpy(&u, &f, 4); return 0x36B0000000000000ull | (uint64_t(cmp4) << 48) | (7ull << 39) | (uint64_t(pd) << 3) | 7ull | Ra_(ra) | imm20(int(u >> 12)) | PT; }
uint64_t hadd2_r(int rd, int ra, int rb) { return 0x5D10000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t hmul2_r(int rd, int ra, int rb) { return 0x5D08000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t hfma2_r(int rd, int ra, int rb, int rc) { return 0x5D00000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | Rc_(rc) | PT; }
uint64_t ldl(int rd, int ra, int off, int type = 4) { return 0xEF40000000000000ull | (uint64_t(type) << 48) | ((uint64_t(off) & 0xFFFFFF) << 20) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t stl(int ra, int off, int rd, int type = 4) { return 0xEF50000000000000ull | (uint64_t(type) << 48) | ((uint64_t(off) & 0xFFFFFF) << 20) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t ldc(int rd, int ra, int bank, int off, int type = 4) { return 0xEF90000000000000ull | (uint64_t(type) << 48) | (uint64_t(bank) << 36) | (uint64_t(off & 0xFFFF) << 20) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t s2r(int rd, int sr) { return 0xF0C8000000000000ull | (uint64_t(sr) << 20) | Rd_(rd) | PT; }
uint64_t sel_r(int rd, int ra, int rb, int p, bool inv = false) { return 0x5CA0000000000000ull | (uint64_t(p) << 39) | (uint64_t(inv) << 42) | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t mov_r(int rd, int rb) { return 0x5C98000000000000ull | (0xFull << 39) | Rd_(rd) | Rb_(rb) | PT; }
uint64_t movc_w(int rd, int bank, int word) { return movc(rd, bank, word); }
uint64_t lop_or_c(int rd, int ra, int bank, int word) { return 0x4C40000000000000ull | (1ull << 41) | (7ull << 48) | cb34(bank, word) | Ra_(ra) | Rd_(rd) | PT; }
// control flow: the target is resolved by Asm
uint64_t bra_(uint64_t g = PT) { return 0xE24000000000000Full | g; }
uint64_t sync_(uint64_t g = PT) { return 0xF0F800000000000Full | g; }
uint64_t brk_(uint64_t g = PT) { return 0xE34000000000000Full | g; }
uint64_t cont_(uint64_t g = PT) { return 0xE35000000000000Full | g; }
uint64_t exitp(uint64_t g) { return 0xE30000000000000Full | g; }
uint64_t ssy_() { return 0xE290000000000000ull; }
uint64_t pbk_() { return 0xE2A0000000000000ull; }
uint64_t pcnt_() { return 0xE2B0000000000000ull; }
uint64_t kil_(uint64_t g) { return 0xE33000000000000Full | g; }
// textures. dim3 = (cube/3D/2D/1D << 1) | array
constexpr int D1 = 0, D2 = 2, D3 = 4, DCUBE = 6, ARR = 1;
uint64_t tex_b(int rd, int ra, int rb, int mask, int dim3, int lod, bool aoffi = false, bool dc = false) {
    return 0xDEB8000000000000ull | (uint64_t(dim3) << 28) | (uint64_t(mask) << 31) | (uint64_t(lod) << 37) | (uint64_t(aoffi) << 36) | (uint64_t(dc) << 50) | PT | Rd_(rd) | Ra_(ra) | Rb_(rb);
}
uint64_t tld_b(int rd, int ra, int rb, int mask, int dim3, bool ms, bool lod, bool aoffi = false) {
    return 0xDD38000000000000ull | (uint64_t(dim3) << 28) | (uint64_t(mask) << 31) | (uint64_t(ms) << 50) | (uint64_t(lod) << 55) | (uint64_t(aoffi) << 35) | PT | Rd_(rd) | Ra_(ra) | Rb_(rb);
}
uint64_t tld4_b(int rd, int ra, int rb, int mask, int dim3, int comp, bool aoffi = false, bool dc = false) {
    return 0xDEF8000000000000ull | (uint64_t(dim3) << 28) | (uint64_t(mask) << 31) | (uint64_t(comp) << 38) | (uint64_t(aoffi) << 36) | (uint64_t(dc) << 50) | PT | Rd_(rd) | Ra_(ra) | Rb_(rb);
}
uint64_t txq_b(int rd, int ra, int mask) { return 0xDF50000000000000ull | (uint64_t(1) << 22) | (uint64_t(mask) << 31) | PT | Rd_(rd) | Ra_(ra); }
uint64_t txq_i(int rd, int ra, int mask, int word) { return 0xDF48000000000000ull | (uint64_t(1) << 22) | (uint64_t(mask) << 31) | (uint64_t(word) << 36) | PT | Rd_(rd) | Ra_(ra); }
uint64_t tex_i(int rd, int ra, int rb, int mask, int dim3, int word) {                                    // non-bindless TEX: handle in c[2][word]
    return 0xC038000000000000ull | (uint64_t(dim3) << 28) | (uint64_t(mask) << 31) | (uint64_t(word) << 36) | PT | Rd_(rd) | Ra_(ra) | Rb_(rb);
}


// ---- encoders for the second round of instructions ----
uint64_t hform(uint64_t base, int rd, int ra, uint64_t b) { return base | Rd_(rd) | Ra_(ra) | b | PT; }
uint64_t hadd2_i(int rd, int ra, int lo9, int hi9, uint64_t flags = 0) { return hform(0x7A00000000000000ull, rd, ra, (uint64_t(lo9) << 20) | (uint64_t(hi9) << 30) | flags); }
uint64_t hmul2_i(int rd, int ra, int lo9, int hi9) { return hform(0x7800000000000000ull, rd, ra, (uint64_t(lo9) << 20) | (uint64_t(hi9) << 30)); }
uint64_t hfma2_i(int rd, int ra, int lo9, int hi9, int rc) { return hform(0x7000000000000000ull, rd, ra, (uint64_t(lo9) << 20) | (uint64_t(hi9) << 30) | Rc_(rc)); }
uint64_t hadd2_c(int rd, int ra, int bank, int word, uint64_t flags = 0) { return hform(0x7A80000000000000ull, rd, ra, cb34(bank, word) | flags); }
uint64_t hfma2_c(int rd, int ra, int bank, int word, int rc) { return hform(0x7080000000000000ull, rd, ra, cb34(bank, word) | Rc_(rc)); }
uint64_t hfma2_rc(int rd, int ra, int rb39, int bank, int word) { return hform(0x6080000000000000ull, rd, ra, cb34(bank, word) | Rc_(rb39)); }
uint64_t hadd2_32i(int rd, int ra, uint32_t imm) { return hform(0x2C00000000000000ull, rd, ra, (uint64_t(imm & 0xFFFF) << 20) | (uint64_t(imm >> 16) << 36)); }
uint64_t hmul2_32i(int rd, int ra, uint32_t imm) { return hform(0x2A00000000000000ull, rd, ra, (uint64_t(imm & 0xFFFF) << 20) | (uint64_t(imm >> 16) << 36)); }
uint64_t hfma2_32i(int rd, int ra, uint32_t imm) { return hform(0x2800000000000000ull, rd, ra, (uint64_t(imm & 0xFFFF) << 20) | (uint64_t(imm >> 16) << 36)); }
uint64_t hset2_r(int rd, int ra, int rb, int cmp4, bool bf) { return hform(0x5D18000000000000ull, rd, ra, Rb_(rb) | (uint64_t(cmp4) << 35) | (uint64_t(bf) << 49) | (7ull << 39)); }
uint64_t hsetp2_r(int pd, int ra, int rb, int cmp4, bool hand) { return 0x5D20000000000000ull | Ra_(ra) | Rb_(rb) | (uint64_t(cmp4) << 35) | (uint64_t(hand) << 49) | (7ull << 39) | (uint64_t(pd) << 3) | 7ull | PT; }
uint64_t dop(uint64_t base, int rd, int ra, int rb) { return base | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t lds(int rd, int ra, int off, int type = 4) { return 0xEF48000000000000ull | (uint64_t(type) << 48) | ((uint64_t(off) & 0xFFFFFF) << 20) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t sts(int ra, int off, int rd, int type = 4) { return 0xEF58000000000000ull | (uint64_t(type) << 48) | ((uint64_t(off) & 0xFFFFFF) << 20) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t atoms(int rd, int ra, int rb, int op, int off = 0) { return 0xEC00000000000000ull | (uint64_t(op) << 52) | (uint64_t(off >> 2) << 30) | Rb_(rb) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t bar_sync() { return 0xF0A8000000000000ull | (0x80ull << 32) | (7ull << 39) | PT; }
uint64_t suld_b(int rd, int ra, int rh, int target, int mask) { return 0xEB00000000000000ull | (uint64_t(target) << 32) | (uint64_t(mask) << 20) | Rc_(rh) | Ra_(ra) | Rd_(rd) | PT; }
uint64_t vote(int mode, int rd, int pd, int pa) { return 0x50D8000000000000ull | (uint64_t(mode) << 48) | (uint64_t(pd) << 45) | (uint64_t(pa) << 39) | Rd_(rd) | PT; }
uint64_t shfl(int mode, int rd, int ra, int rb_or_imm, bool bimm, int rc_or_imm, bool cimm, int pd = 7) {
    return 0xEF10000000000000ull | (uint64_t(mode) << 30) | (uint64_t((bimm ? 1 : 0) | (cimm ? 2 : 0)) << 28) | (uint64_t(rb_or_imm) << 20) | (cimm ? uint64_t(rc_or_imm) << 34 : Rc_(rc_or_imm)) | (uint64_t(pd) << 48) | Ra_(ra) | Rd_(rd) | PT;
}
uint64_t p2r(int rd, int ra, int rb) { return 0x5CE8000000000000ull | Rd_(rd) | Ra_(ra) | Rb_(rb) | PT; }
uint64_t r2p(int ra, int rb) { return 0x5CF0000000000000ull | Ra_(ra) | Rb_(rb) | PT; }
uint64_t votevtg_() { return 0x50E0000000000000ull | PT; }
uint64_t exit_cc(int cc) { return 0xE300000000000000ull | PT | uint64_t(cc); }

inline int pcof(int k) { return 8 * (k + 1 + k / 3); }          // byte offset of instruction k in the stream (a scheduling word precedes every three)
struct Asm {
    struct Item { uint64_t w; std::string target; };
    std::vector<Item> items; std::map<std::string, int> labels;
    Asm& op(uint64_t w) { items.push_back({w, ""}); return *this; }
    Asm& br(uint64_t w, const char* target) { items.push_back({w, target}); return *this; }
    Asm& label(const char* l) { labels[l] = int(items.size()); return *this; }
    std::vector<uint64_t> done() const {
        std::vector<uint64_t> out;
        for (size_t i = 0; i < items.size(); i++) {
            uint64_t w = items[i].w;
            if (!items[i].target.empty()) { int rel = pcof(labels.at(items[i].target)) - (pcof(int(i)) + 8); w |= (uint64_t(rel) & 0xFFFFFF) << 20; }
            out.push_back(w);
        }
        return out;
    }
};

struct Shader { uint64_t data, control; };
// Guest-memory image of a shader: control section (magic, constant-data offset, SPH offset) + GPU code (prefix, 0x50-byte SPH, SASS, constants).
Shader build(Guest& g, uint32_t type, uint32_t stage, const std::vector<uint64_t>& insns, uint32_t omap_targets = 0, uint32_t imap0 = 0, std::vector<float> consts = {}) {
    uint64_t data = g.alloc(0x2000, 0x100), ctl = g.alloc(0x1000, 0x100);
    std::memset(g.h(data), 0, 0x2000); std::memset(g.h(ctl), 0, 0x1000);
    uint32_t* c = g.P<uint32_t>(ctl);
    c[0] = 0x98761234u; c[0x700 / 4] = 0x1000; c[0x708 / 4] = 0x30;
    uint32_t* sph = g.P<uint32_t>(data + 0x30);
    sph[0] = type | (3u << 5) | (stage << 10);
    sph[6] = imap0; sph[18] = omap_targets;
    std::vector<uint64_t> code = stream(insns);
    std::memcpy(g.h(data + 0x80), code.data(), code.size() * 8);
    for (size_t i = 0; i < consts.size(); i++) g.P<float>(data + 0x1000)[i] = consts[i];
    return {data, ctl};
}

void test_translate_errors(Guest& g) {
    // an opcode outside the implemented subset is reported by name together with a hash of the shader
    Shader s = build(g, 1, 1, {0x5098000000070000ull /* CSET */, exit_()});
    StageGlsl out; std::string err;
    CHECK(!translate_maxwell(g.c.mem, {s.data, s.control}, out, err));
    CHECK(err.find("Cset") != std::string::npos);
    CHECK(err.find("shader hash") != std::string::npos);
    // a control section without the GLSLC magic is rejected
    Shader bad = build(g, 1, 1, {exit_()});
    *g.P<uint32_t>(bad.control) = 0;
    CHECK(!translate_maxwell(g.c.mem, {bad.data, bad.control}, out, err));
    CHECK(err.find("magic") != std::string::npos);
}

// ---- translator-only tests (no GPU): the generated GLSL is inspected and, when glslangValidator is installed, validated ----------------------------------------
struct TShader { std::vector<uint8_t> mem; ShaderSource src; };
// stage: SPH stage number (1 vertex, 5 fragment); compute = no SPH, code from the start of the blob, local size (2, 3, 4)
TShader tbuild(const std::vector<uint64_t>& insns, uint32_t stage = 5, uint32_t omap = 0xF, bool compute = false) {
    TShader t; t.mem.assign(0x4000, 0);
    uint64_t data = 0x100, ctl = 0x2200;
    uint32_t* c = reinterpret_cast<uint32_t*>(&t.mem[ctl]);
    c[0] = 0x98761234u; c[0x700 / 4] = 0x1000; c[0x708 / 4] = compute ? 0 : 0x30;
    std::vector<uint64_t> code = stream(insns);
    if (compute) { c[0x748 / 4] = 2; c[0x74c / 4] = 3; c[0x750 / 4] = 4; std::memcpy(&t.mem[data], code.data(), code.size() * 8); }
    else {
        uint32_t* sph = reinterpret_cast<uint32_t*>(&t.mem[data + 0x30]);
        sph[0] = (stage == 5 ? 2u : 1u) | (3u << 5) | (stage << 10);
        sph[18] = omap;
        std::memcpy(&t.mem[data + 0x80], code.data(), code.size() * 8);
    }
    float k[4] = {0.5f, 2.0f, 0, 0}; std::memcpy(&t.mem[data + 0x1000], k, sizeof k);
    t.src = {data, ctl};
    return t;
}
struct Tr { bool ok; std::string glsl, err; StageGlsl out; };
Tr tr(const std::vector<uint64_t>& insns, uint32_t stage = 5, bool compute = false) {
    TShader t = tbuild(insns, stage, 0xF, compute);
    Tr r; r.ok = translate_maxwell(t.mem.data(), t.src, r.out, r.err); r.glsl = r.out.source;
    if (!r.ok) std::fprintf(stderr, "translate error: %s\n", r.err.c_str());
    return r;
}
bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
bool glslang_present() {
    static int p = -1;
    if (p < 0) p = std::system("glslangValidator --version > " NULL_DEVICE " 2>&1") == 0;
    return p;
}
// validates `glsl` as a stage of `ext` (vert/frag/comp); returns true when glslangValidator is not installed
bool glsl_valid(const std::string& glsl, const char* ext, const char* what) {
    if (!glslang_present()) return true;
    std::string path = std::string("nvn_shader_test_tmp.") + ext;
    if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(glsl.data(), 1, glsl.size(), f); std::fclose(f); }
    std::string cmd = "glslangValidator " + path + " > nvn_shader_test_tmp.log 2>&1";
    int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::fprintf(stderr, "glslangValidator rejected the GLSL of '%s':\n", what);
        if (FILE* f = std::fopen("nvn_shader_test_tmp.log", "rb")) { char b[512]; size_t n; while ((n = std::fread(b, 1, sizeof b, f)) > 0) std::fwrite(b, 1, n, stderr); std::fclose(f); }
        std::fprintf(stderr, "%s\n", glsl.c_str());
    }
    std::remove(path.c_str()); std::remove("nvn_shader_test_tmp.log");
    return rc == 0;
}
#define CHECK_GLSL(r, ext, what) do { CHECK((r).ok); if ((r).ok) CHECK(glsl_valid((r).glsl, ext, what)); } while (0)

Asm prelude_fs() { Asm a; a.op(mov32i(0, 0)).op(mov32i(1, 0)).op(mov32i(2, 0)).op(mov32i(3, 0x3f800000)); return a; }

void test_control_flow() {
    // if / else with SSY ... SYNC reconvergence
    {
        Asm a = prelude_fs();
        a.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).br(ssy_(), "join").br(bra_(pr(0)), "then")
         .op(mov32i(0, 0x3f000000)).op(sync_()).label("then").op(mov32i(0, 0x3f800000)).op(sync_()).label("join").op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "if/else");
        CHECK(has(r.glsl, "switch (pc)")); CHECK(has(r.glsl, "uint pc = 0x8u;")); CHECK(has(r.glsl, "continue;")); CHECK(!has(r.glsl, "skip"));
    }
    // loop: PBK ... BRK, backward BRA
    {
        Asm a = prelude_fs();
        a.br(pbk_(), "end").label("loop").op(fadd32i(0, 0, 0.25f)).op(iadd32i(1, 1, 1)).op(isetp_i(0, 1, 4, GE, false)).op(brk_(pr(0))).br(bra_(), "loop").label("end").op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "PBK/BRK loop");
        CHECK(has(r.glsl, "switch (pc)")); CHECK(has(r.glsl, "if (P0) { pc = 0x"));
    }
    // PCNT / CONT: a loop with `continue`
    {
        Asm a = prelude_fs();
        a.br(pbk_(), "end").label("head").br(pcnt_(), "cont").op(iadd32i(1, 1, 1)).op(isetp_i(0, 1, 4, GE, false)).op(brk_(pr(0)))
         .op(isetp_i(1, 1, 2, EQ, false)).op(cont_(pr(1))).op(fadd32i(0, 0, 0.25f)).label("cont").br(bra_(), "head").label("end").op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "PCNT/CONT loop");
    }
    // predicated EXIT and KIL keep straight-line code (no state machine)
    {
        Asm a = prelude_fs();
        a.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).op(kil_(pr(0))).op(exitp(pr(0, true))).op(mov32i(0, 0x3f800000)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "predicated exit");
        CHECK(!has(r.glsl, "switch (pc)")); CHECK(has(r.glsl, "if (P0) discard;")); CHECK(has(r.glsl, "if (!P0) {"));
    }
    // nested divergence: an inner SSY region inside the then-arm of an outer one
    {
        Asm a = prelude_fs();
        a.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).op(isetp_i(1, 5, 2, GT, false)).br(ssy_(), "outer")
         .br(bra_(pr(0)), "other").br(ssy_(), "inner").br(bra_(pr(1)), "inner_else").op(mov32i(0, 0x3f000000)).op(sync_()).label("inner_else").op(mov32i(0, 0x3e800000)).op(sync_())
         .label("inner").op(mov32i(1, 0x3f000000)).op(sync_()).label("other").op(mov32i(2, 0x3f000000)).op(sync_()).label("outer").op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "nested SSY");
    }
    // BRK out of an SSY region: the SSY token above the PBK token is abandoned
    {
        Asm a = prelude_fs();
        a.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).op(isetp_i(1, 5, 7, GE, false)).br(pbk_(), "end")
         .label("loop").br(ssy_(), "join").br(bra_(pr(0)), "other").op(iadd32i(6, 6, 1)).op(brk_(pr(1))).op(sync_())
         .label("other").op(iadd32i(7, 7, 1)).op(sync_()).label("join").br(bra_(), "loop").label("end").op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "BRK out of SSY");
    }
    // unsupported control flow is reported by name
    {
        Asm a = prelude_fs(); a.op(0xE250000000000000ull | PT | 0xF).op(exit_());                      // BRX without a recognisable jump table
        Tr r = tr(a.done()); CHECK(!r.ok); CHECK(has(r.err, "BRX")); CHECK(has(r.err, "jump table"));
        Asm b = prelude_fs(); b.op(sync_()).op(exit_());
        Tr rb = tr(b.done()); CHECK(!rb.ok); CHECK(has(rb.err, "without a matching SSY token"));
        Asm c = prelude_fs(); c.op(0xE260000000070000ull | 0xF).op(exit_());                          // CAL
        Tr rc = tr(c.done()); CHECK(!rc.ok); CHECK(has(rc.err, "Cal"));
    }
}

// BRX through a table in the shader's own constants: IMNMX / SHL / LDC c[1][..] / BRX, as compilers emit a switch
void test_jump_table() {
    auto imnmx_i = [](int rd, int ra, int n) { return 0x3820000000000000ull | imm20(n) | (7ull << 39) | Rd_(rd) | Ra_(ra) | PT; };
    auto brx = [](int ra, int imm) { return 0xE250000000000000ull | (uint64_t(imm) & 0xFFFFFF) << 20 | Ra_(ra) | PT | 0xF; };
    Asm a = prelude_fs();
    a.op(movc(5, 3, 0)).op(imnmx_i(5, 5, 2)).op(shl_i(5, 5, 2)).op(ldc(6, 5, 1, 16)).op(brx(6, -(pcof(8) + 8)))
     .op(mov32i(0, 0x3f000000)).op(exit_()).op(mov32i(0, 0x3e800000)).op(exit_()).op(mov32i(0, 0x3e000000)).op(exit_());
    TShader t = tbuild(a.done());
    uint32_t table[3] = {uint32_t(pcof(9)), 0x80 /* a scheduling word: the instruction behind it */, uint32_t(pcof(13))};
    std::memcpy(&t.mem[0x100 + 0x1000 + 16], table, sizeof table);
    Tr r; r.ok = translate_maxwell(t.mem.data(), t.src, r.out, r.err); r.glsl = r.out.source;
    if (!r.ok) std::fprintf(stderr, "translate error: %s\n", r.err.c_str());
    CHECK_GLSL(r, "frag", "jump table");
    CHECK(has(r.glsl, "switch (pc)"));
    for (uint32_t k : {pcof(9), pcof(12), pcof(13)}) { char b[48]; std::snprintf(b, sizeof b, "case 0x%xu:", k); CHECK(has(r.glsl, b)); }
    CHECK(has(r.glsl, "if (bt_ == 0x80u) { pc = 0x88u; continue; }"));                  // the register holds the raw table word
    CHECK(has(r.glsl, "uint[3]("));
    // an entry that is not an instruction address is rejected
    table[1] = 0x2; std::memcpy(&t.mem[0x100 + 0x1000 + 16], table, sizeof table);
    Tr bad; bad.ok = translate_maxwell(t.mem.data(), t.src, bad.out, bad.err);
    CHECK(!bad.ok); CHECK(has(bad.err, "not an instruction address"));
}

void test_integer_ops() {
    Asm a = prelude_fs();
    a.op(mov32i(4, 5)).op(mov32i(5, 7)).op(mov32i(6, 0x80000001u))
     .op(iadd(8, 4, 5)).op(iadd(9, 4, 5, false, true)).op(iadd32i(10, 4, 100)).op(iadd3(11, 4, 5, 6)).op(iscadd(12, 4, 5, 2))
     .op(shl_i(13, 4, 3)).op(shr_r(14, 4, 5, false)).op(shr_r(15, 6, 5, true)).op(shf_lr(16, 6, 4, 6, (1ull << 50) | (1ull << 48)))
     .op(lop_i(17, 4, 0xff, 0)).op(lop32i(18, 4, 0xf0f0, 2)).op(lop3_r(19, 4, 5, 6, 0x96)).op(lop3_r(20, 4, 5, 6, 0xe8)).op(lop3_r(21, 4, 5, 6, 0xc0))
     .op(xmad_r(22, 4, 5, RZ_, 0)).op(xmad_r(23, 4, 5, RZ_, XM_MRG | XM_H1B)).op(xmad_r(24, 4, 23, 22, XM_H1A | XM_H1B | XM_PSL | XM_CBCC))
     .op(bfe_r(25, 6, 5, true)).op(bfi_r(26, 4, 5, 6)).op(popc_r(27, 6)).op(flo_r(28, 6, false)).op(prmt_r(29, 4, 5, 6, 0))
     .op(imnmx_r(30, 4, 5, 0, true)).op(lea_r(31, 4, 5, 3)).op(leahi_r(32, 4, 5, 6, 5)).op(imad_r(33, 4, 5, 6)).op(imad_r(34, 4, 5, 6, true, true))
     .op(isetp_r(0, 4, 5, LT, true)).op(sel_r(35, 4, 5, 0)).op(iset_r(36, 4, 5, GE, false, true)).op(icmp_r(37, 4, 5, 6, LT, true))
     .op(exit_());
    Tr r = tr(a.done());
    CHECK_GLSL(r, "frag", "integer ALU");
    CHECK(has(r.glsl, "R8 = (R4 + R5);"));
    CHECK(has(r.glsl, "R9 = (R4 + (~R5) + 1u);"));                              // subtraction: a + ~b + 1
    CHECK(has(r.glsl, "R12 = ((R4 << 2u) + R5);"));                              // ISCADD
    CHECK(has(r.glsl, "R13 = (R4 << 3u);"));                                     // SHL by an immediate
    CHECK(has(r.glsl, "R17 = (R4 & 0x000000ffu);"));
    CHECK(has(r.glsl, "R19 = (R4 ^ R5 ^ R6);"));                                 // LOP3 0x96
    CHECK(has(r.glsl, "R21 = (R4 & R5);"));                                      // LOP3 0xc0 simplifies to a two-input AND
    CHECK(has(r.glsl, "shl64(")); CHECK(has(r.glsl, "bfe_s(")); CHECK(has(r.glsl, "bfi_(")); CHECK(has(r.glsl, "bitCount(R6)")); CHECK(has(r.glsl, "flo_(R6"));
    CHECK(has(r.glsl, "prmt_(R4, R5, R6)")); CHECK(has(r.glsl, "min(int(R4), int(R5))")); CHECK(has(r.glsl, "imulExtended("));
    CHECK(has(r.glsl, "P0 = (c_ && true)")); CHECK(has(r.glsl, "(P0 ? R4 : R5)"));
    // carry chains: 64-bit addition IADD.CC + IADD.X
    Asm b = prelude_fs();
    b.op(mov32i(4, 0xffffffffu)).op(mov32i(5, 1)).op(iadd(6, 4, 5) | (1ull << 47)).op(iadd(7, RZ_, RZ_) | (1ull << 43)).op(exit_());
    Tr rb = tr(b.done());
    CHECK_GLSL(rb, "frag", "carry chain");
    CHECK(has(rb.glsl, "uaddCarry(")); CHECK(has(rb.glsl, "CC_C"));
    // an unknown opcode of the integer family is still reported by name and hash
    Tr rd = tr({0x5098000000070000ull /* CSET */, exit_()});
    CHECK(!rd.ok); CHECK(has(rd.err, "Cset")); CHECK(has(rd.err, "shader hash"));
}

void test_conversions() {
    Asm a = prelude_fs();
    a.op(mov32i(4, 0x40490fdb)).op(mov32i(5, 0xfffffffeu))
     .op(i2f_r(6, 5, 2, true)).op(i2f_r(7, 5, 2, false)).op(i2f_r(8, 5, 1, false))
     .op(f2i_r(9, 4, 2, true, 3)).op(f2i_r(10, 4, 2, false, 3)).op(f2i_r(11, 4, 0, false, 0))
     .op(i2i_r(12, 5, 1, false, 2, false, true)).op(i2i_r(13, 5, 2, false, 2, true, true)).op(i2i_r(14, 5, 0, true, 2, true, false))
     .op(f2f_r(15, 4, 1, 2)).op(f2f_r(16, 15, 2, 1)).op(f2f_r(17, 4, 2, 2, (1ull << 42) | (3ull << 39)))
     .op(hadd2_r(18, 15, 15)).op(hmul2_r(19, 15, 15)).op(hfma2_r(20, 15, 15, 15))
     .op(exit_());
    Tr r = tr(a.done());
    CHECK_GLSL(r, "frag", "conversions");
    CHECK(has(r.glsl, "R6 = floatBitsToUint(float(int(R5)));")); CHECK(has(r.glsl, "R7 = floatBitsToUint(float(R5));"));
    CHECK(has(r.glsl, "R9 = uint(f2i_s(trunc(")); CHECK(has(r.glsl, "R10 = f2i_u(trunc(")); CHECK(has(r.glsl, "min(f2i_u(")); 
    CHECK(has(r.glsl, "packHalf2x16(vec2(")); CHECK(has(r.glsl, "unpackHalf2x16(R15)")); CHECK(has(r.glsl, "floatBitsToUint(trunc("));
    CHECK(has(r.glsl, "uint(clamp(int(min(R5, 0x7fffffffu)), 0, 65535))") || has(r.glsl, "uint(clamp(")); CHECK(has(r.glsl, "vec2 h_ = "));
}

void test_textures() {
    auto handle = [](Asm& a, int rh, int tex) { a.op(movc(rh, 2, 8 + 2 * tex)).op(mov32i(rh + 1, 0)); };
    // one program per sampler kind; every one must validate and declare the matching sampler type
    struct Case { const char* name; uint64_t insn; const char* sampler; const char* call; bool setup_offset; };
    std::vector<Case> cases = {
        {"1D", tex_b(0, 8, 4, 0xF, D1, 0), "sampler1D", "texture(tex0, uintBitsToFloat(R8))", false},
        {"2D array", tex_b(0, 8, 4, 0xF, D2 | ARR, 0), "sampler2DArray", "vec3(uintBitsToFloat(R9), uintBitsToFloat(R10), float(int(R8 & 0xffffu)))", false},
        {"3D lod level", tex_b(0, 8, 4, 0xF, D3, 3), "sampler3D", "textureLod(tex0, vec3(", false},
        {"cube", tex_b(0, 8, 4, 0xF, DCUBE, 0), "samplerCube", "texture(tex0, vec3(", false},
        {"2D bias", tex_b(0, 8, 4, 0xF, D2, 2), "sampler2D", "texture(tex0, vec2(uintBitsToFloat(R8), uintBitsToFloat(R9)), uintBitsToFloat(R5))", false},
        {"2D lod zero", tex_b(0, 8, 4, 0x3, D2, 1), "sampler2D", "textureLod(tex0, vec2(uintBitsToFloat(R8), uintBitsToFloat(R9)), 0.0)", false},
        {"2D offset", tex_b(0, 8, 4, 0xF, D2, 0, true), "sampler2D", "textureOffset(tex0, vec2(uintBitsToFloat(R8), uintBitsToFloat(R9)), ivec2(1, -2))", true},
        {"2D shadow", tex_b(0, 8, 4, 0x1, D2, 0, false, true), "sampler2DShadow", "texture(tex0, vec3(uintBitsToFloat(R8), uintBitsToFloat(R9), uintBitsToFloat(R5)))", false},
        {"2D array shadow", tex_b(0, 8, 4, 0x1, D2 | ARR, 0, false, true), "sampler2DArrayShadow", "vec4(", false},
        {"cube shadow", tex_b(0, 8, 4, 0x1, DCUBE, 0, false, true), "samplerCubeShadow", "vec4(", false},
        {"texel fetch", tld_b(0, 8, 4, 0xF, D2, false, true), "sampler2D", "texelFetch(tex0, ivec2(int(R8), int(R9)), int(R5))", false},
        {"texel fetch 3D", tld_b(0, 8, 4, 0xF, D3, false, false), "sampler3D", "texelFetch(tex0, ivec3(int(R8), int(R9), int(R10)), 0)", false},
        {"multisample fetch", tld_b(0, 8, 4, 0xF, D2, true, false), "sampler2DMS", "texelFetch(tex0, ivec2(int(R8), int(R9)), int(R5))", false},
        {"gather", tld4_b(0, 8, 4, 0xF, D2, 2), "sampler2D", "textureGather(tex0, vec2(uintBitsToFloat(R8), uintBitsToFloat(R9)), 2)", false},
        {"gather shadow", tld4_b(0, 8, 4, 0xF, D2, 0, false, true), "sampler2DShadow", "textureGather(tex0, vec2(uintBitsToFloat(R8), uintBitsToFloat(R9)), uintBitsToFloat(R5))", false},
        {"gather offset", tld4_b(0, 8, 4, 0xF, D2, 1, true), "sampler2D", "textureGatherOffset(", true},
        {"immediate handle", tex_i(0, 8, 9, 0xF, D2, 14), "sampler2D", "texture(tex0, vec2(", false},
    };
    for (const Case& c : cases) {
        Asm a = prelude_fs();
        a.op(mov32i(8, 0x3f000000)).op(mov32i(9, 0x3e800000)).op(mov32i(10, 0x3f000000));
        handle(a, 4, 3);
        if (c.setup_offset) a.op(mov32i(5, 0xe1));          // offsets (x, y) = (1, -2): nibbles 0x1 and 0xe
        else a.op(mov32i(5, 0x3f000000));
        a.op(c.insn).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", c.name);
        std::string decl = std::string("uniform ") + c.sampler + " tex0;";
        if (!has(r.glsl, decl.c_str())) { std::fprintf(stderr, "%s: missing '%s'\n", c.name, decl.c_str()); g_failures++; }
        if (!has(r.glsl, c.call)) { std::fprintf(stderr, "%s: missing '%s'\n", c.name, c.call); g_failures++; }
        CHECK(r.out.textures.size() == 1);
    }
    // TXQ: with a bindless handle in Ra (lod in Ra + 1) and with an immediate handle word; the sampler type follows the other uses of the handle
    {
        Asm a = prelude_fs();
        a.op(movc(4, 2, 14)).op(mov32i(5, 0)).op(txq_b(12, 4, 0xF)).op(txq_i(16, RZ_, 0x3, 14)).op(mov32i(8, 0)).op(mov32i(9, 0)).op(mov32i(10, 0)).op(mov32i(11, 0)).op(tex_b(0, 8, 4, 0xF, D3, 0)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "TXQ");
        CHECK(has(r.glsl, "textureSize(tex0, int(R5))")); CHECK(has(r.glsl, "textureQueryLevels(tex0)")); CHECK(has(r.glsl, "uniform sampler3D tex0;")); CHECK(!has(r.glsl, "tex1"));
        CHECK(r.out.textures.size() == 1);
    }
    // a separate texture / sampler pair: the handle is Rt | Rs (c[2] words 0x5a and 0x15a)
    {
        Asm a = prelude_fs();
        a.op(movc(4, 2, 0x5a)).op(mov32i(5, 0)).op(lop_or_c(4, 4, 2, 0x15a + 2)).op(mov32i(8, 0)).op(mov32i(9, 0)).op(tex_b(0, 8, 4, 0xF, D2, 0)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "separate texture and sampler");
        CHECK(r.out.textures.size() == 1 && r.out.textures[0].index == 0 && r.out.textures[0].sampler_index == 1);
    }
    // handles that survive a MOV copy and a branch merge are tracked; a handle of unknown origin is reported
    {
        Asm a = prelude_fs();
        a.op(movc(4, 2, 14)).op(mov32i(5, 0)).op(mov_r(6, 4)).op(mov_r(7, 5)).op(movc(9, 3, 0)).op(isetp_r(0, 9, RZ_, NE, false)).br(bra_(pr(0)), "go")
         .op(mov32i(8, 0)).label("go").op(mov32i(10, 0)).op(tex_b(0, 10, 6, 0xF, D2, 1)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "handle through copies and a join");
        Asm b = prelude_fs();
        b.op(movc(4, 3, 0)).op(mov32i(8, 0)).op(tex_b(0, 8, 4, 0xF, D2, 0)).op(exit_());
        Tr rb = tr(b.done());
        CHECK(!rb.ok); CHECK(has(rb.err, "does not come from the c[2] texture-handle table"));
        Asm c = prelude_fs();
        c.op(movc(4, 2, 14)).op(movc(9, 3, 0)).op(isetp_r(0, 9, RZ_, NE, false)).br(bra_(pr(0)), "go").op(movc(4, 2, 16)).label("go").op(mov32i(8, 0)).op(tex_b(0, 8, 4, 0xF, D2, 0)).op(exit_());
        Tr rc = tr(c.done());
        CHECK(!rc.ok);                                                         // two different handles reach the fetch
    }
}

void test_memory_and_compute() {
    // local memory (spills) and indexed constant-buffer reads
    {
        Asm a = prelude_fs();
        a.op(mov32i(4, 0x3f000000)).op(stl(RZ_, 8, 4)).op(mov32i(4, 0)).op(ldl(0, RZ_, 8)).op(mov32i(6, 16)).op(ldc(1, 6, 3, 4)).op(stl(6, 0, 1)).op(ldl(2, 6, 0)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "local memory and LDC");
        CHECK(has(r.glsl, "lmem[2] = R4;")); CHECK(has(r.glsl, "R0 = lmem[2];")); CHECK(has(r.glsl, "uint lmem[1024];")); CHECK(has(r.glsl, "cb0.v[(ca_ + 0u) >> 4u]"));
        CHECK(r.out.ubo_vec4[0] == 4096);
    }
    // compute: workgroup ids, an image store and a size query of the same image
    {
        Asm a;
        uint64_t sust = 0xEB20000000000000ull | (10ull << 32) | (0xFull << 20) | Rc_(7) | Ra_(4) | Rd_(0) | PT;
        a.op(movc(7, 2, 8 + 2 * 32)).op(mov32i(1, 0)).op(txq_i(8, RZ_, 7, 8 + 2 * 32)).op(s2r(4, 0x21)).op(s2r(5, 0x26)).op(s2r(6, 0x27)).op(mov32i(0, 0x3f800000)).op(mov32i(2, 0)).op(mov32i(3, 0x3f800000)).op(sust).op(exit_());
        Tr r = tr(a.done(), 5, true);
        CHECK_GLSL(r, "comp", "compute");
        CHECK(has(r.glsl, "layout(local_size_x = 2, local_size_y = 3, local_size_z = 4) in;")); CHECK(has(r.glsl, "gl_LocalInvocationID.x")); CHECK(has(r.glsl, "gl_WorkGroupID.y"));
        CHECK(has(r.glsl, "imageStore(img0, ivec3(")); CHECK(has(r.glsl, "imageSize(img0)")); CHECK(has(r.glsl, "image3D img0"));
        CHECK(r.out.stage == NVN_SHADER_STAGE_COMPUTE);
    }
    // special registers outside compute are rejected
    {
        Tr r = tr({s2r(4, 0x21), exit_()}); CHECK(!r.ok); CHECK(has(r.err, "compute special register"));
        Tr q = tr({s2r(4, 0), exit_()}); CHECK_GLSL(q, "frag", "lane id"); CHECK(has(q.glsl, "R4 = quad_lane();"));
    }
}


void test_second_round() {
    // special registers GLSLC emits: W-scale factors are 1.0; EXIT.FCSM_TR and VOTE.VTG are skipped
    {
        Asm a = prelude_fs();
        a.op(s2r(4, 0x1e)).op(s2r(5, 0x1f)).op(votevtg_()).op(exit_cc(0x1c)).op(mov32i(0, 0x3f800000)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "wscale / fcsm exit");
        CHECK(has(r.glsl, "R4 = floatBitsToUint(1.0);")); CHECK(!has(r.glsl, "switch (pc)"));
        Tr bad = tr({s2r(4, 0x28), exit_()}); CHECK(!bad.ok); CHECK(has(bad.err, "SR_NTID")); CHECK(has(bad.err, "instruction "));
    }
    // fp16 immediate, constant and 32-bit-immediate forms; HSET2 / HSETP2
    {
        Asm a = prelude_fs();
        a.op(mov32i(4, 0x3c003c00)).op(hadd2_i(5, 4, 0x0e0, 0x0e0)).op(hmul2_i(6, 4, 0x0f0, 0x0e0)).op(hfma2_i(7, 4, 0x0f0, 0x0f0, 4))
         .op(hadd2_c(8, 4, 3, 1)).op(hfma2_c(9, 4, 3, 1, 5)).op(hfma2_rc(10, 4, 5, 3, 1)).op(hadd2_32i(11, 4, 0x3c004000)).op(hmul2_32i(12, 4, 0x40003c00)).op(hfma2_32i(13, 4, 0x3c003c00))
         .op(hset2_r(14, 4, 5, 2, true)).op(hsetp2_r(0, 4, 5, 1, true)).op(hadd2_i(15, 4, 0x0e0, 0x0e0, 3ull << 49)).op(fmul_r(13, 4, 5) | (6ull << 41)).op(fmul_r(12, 4, 5) | (3ull << 41)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "fp16 forms");
        CHECK(has(r.glsl, "unpackHalf2x16(0x38003800u)"));          // 9-bit immediates 0x0e0 -> binary16 0x3800 = 0.5, both halves
        CHECK(has(r.glsl, "unpackHalf2x16(0x3c004000u)"));          // 32I immediate: low half 0x4000, high half 0x3c00
        CHECK(has(r.glsl, "vec2(uintBitsToFloat(cb0.v[0][1]))"));   // a constant-buffer operand of a half instruction is an f32 (the game stores 0.2126 as 0x3e59c000 there)
         CHECK(has(r.glsl, "fma(")); CHECK(has(r.glsl, "c0_ && c1_"));
        CHECK(has(r.glsl, "(packHalf2x16(vec2(h_.y, 0.0)) << 16)"));  // MRG_H1: lane 1 of the result into the high half, the low half stays
        CHECK(has(r.glsl, "(uintBitsToFloat(R4) * 2.0) * uintBitsToFloat(R5)"));      // FMUL scale 6 is M2 (the field runs None, D2, D4, D8, M8, M4, M2)
        CHECK(has(r.glsl, "(uintBitsToFloat(R4) * 0.125) * uintBitsToFloat(R5)"));
    }
    // double precision
    {
        Asm a = prelude_fs();
        a.op(mov32i(4, 0)).op(mov32i(5, 0x3ff00000)).op(mov32i(6, 0)).op(mov32i(7, 0x40000000))
         .op(dop(0x5C70000000000000ull, 8, 4, 6)).op(dop(0x5C80000000000000ull, 10, 4, 6)).op(0x5B70000000000000ull | Rd_(12) | Ra_(4) | Rb_(6) | Rc_(8) | PT)
         .op(dop(0x5C50000000000000ull, 14, 4, 6)).op(0x5B80000000000000ull | (uint64_t(LT) * 2 << 48) | (7ull << 39) | (0ull << 3) | 7ull | Ra_(4) | Rb_(6) | PT)
         .op(f2f_r(16, 4, 2, 3)).op(f2f_r(18, 16, 3, 2)).op(f2i_r(20, 4, 2, true, 3) | (3ull << 10)).op(i2f_r(22, 20, 2, true) | (3ull << 8))
         .op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "double precision");
        CHECK(has(r.glsl, "packDouble2x32(uvec2(R4, R5)) + ")); CHECK(has(r.glsl, "fma(packDouble2x32")); CHECK(has(r.glsl, "f2i_sd(")); CHECK(has(r.glsl, "double(uintBitsToFloat("));
    }
    // generic shuffles, votes, lane masks (subgroup extensions), predicate packing
    {
        Asm a = prelude_fs();
        a.op(mov32i(4, 7)).op(shfl(3, 5, 4, 8, true, 0x1f, true, 0)).op(shfl(2, 6, 4, 1, false, 4, false)).op(vote(1, 7, 1, 0)).op(s2r(8, 0x38)).op(p2r(9, RZ_, 4)).op(r2p(9, 4)).op(exit_());
        Tr r = tr(a.done(), 1);          // vertex shader: no quad emulation
        CHECK_GLSL(r, "vert", "subgroup");
        CHECK(has(r.glsl, "subgroupShuffle(")); CHECK(has(r.glsl, "subgroupBallot(v_).x")); CHECK(has(r.glsl, "subgroupAny(v_)")); CHECK(has(r.glsl, "gl_SubgroupEqMask.x"));
        CHECK(has(r.glsl, "#extension GL_KHR_shader_subgroup_shuffle : require"));
    }
    // sub-word local memory accesses
    {
        Asm a = prelude_fs();
        a.op(mov32i(4, 0x1234)).op(mov32i(6, 5)).op(stl(6, 0, 4, 2)).op(ldl(7, 6, 0, 1)).op(exit_());
        Tr r = tr(a.done());
        CHECK_GLSL(r, "frag", "sub-word local memory");
        CHECK(has(r.glsl, "lmem[mi_] = (lmem[mi_] & ~mm_)")); CHECK(has(r.glsl, "sext_(((lmem[mi_] >> ms_) & 0xffu), 8u)"));
    }
    // compute: shared memory, atomics, barrier, formatted image load and store
    {
        Asm a;
        uint64_t sust = 0xEB20000000000000ull | (6ull << 32) | (0xFull << 20) | Rc_(7) | Ra_(4) | Rd_(0) | PT;
        a.op(movc(7, 2, 8 + 2 * 33)).op(s2r(4, 0x21)).op(s2r(5, 0x22)).op(mov32i(1, 1)).op(sts(RZ_, 16, 1)).op(bar_sync()).op(lds(2, RZ_, 16)).op(lds(3, 4, 0, 1)).op(sts(4, 8, 3, 2))
         .op(atoms(6, 4, 1, 0)).op(atoms(6, 4, 1, 8)).op(suld_b(0, 4, 7, 6, 0xF)).op(sust).op(exit_());
        Tr r = tr(a.done(), 5, true);
        CHECK_GLSL(r, "comp", "compute shared memory");
        CHECK(has(r.glsl, "shared uint smem[8192];")); CHECK(has(r.glsl, "barrier();")); CHECK(has(r.glsl, "atomicAdd(smem[ai_]")); CHECK(has(r.glsl, "imageLoad(img0, ivec2("));
        CHECK(has(r.glsl, "uniform image2D img0;")); CHECK(has(r.glsl, "GL_EXT_shader_image_load_formatted"));
        Tr bad = tr({lds(1, RZ_, 0), exit_()}); CHECK(!bad.ok); CHECK(has(bad.err, "compute shader"));
    }
    // memory the translator cannot model is rejected with the reason
    {
        Tr r = tr({0xEED0000000070000ull /* LDG */, exit_()}); CHECK(!r.ok); CHECK(has(r.err, "Ldg")); CHECK(has(r.err, "GL buffer"));
        Tr q = tr({0xD800000000070000ull /* TEXS */, exit_()}); CHECK(!q.ok); CHECK(has(q.err, "short-form texture"));
    }
}

void run_translator_tests() {
    test_second_round();
    test_control_flow(); test_jump_table();
    test_integer_ops();
    test_conversions();
    test_textures();
    test_memory_and_compute();
}

} // namespace

int main() {
    run_translator_tests();                                                         // needs no GPU
    std::string why;
    if (!gpu_available(why)) { std::printf("SKIP (GPU part): no OpenGL 4.5 context (%s)\n", why.c_str()); return g_failures ? 1 : 0; }
    Guest g(nullptr);
    test_translate_errors(g);
    Rig r(g);
    constexpr int W = 32, H = 32;
    uint64_t rt = r.texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_RGBA8);

    // vertex shader: position (attribute 0: a[0x80], a[0x84]), colour (attribute 1: a[0x90..0x9c]) -> o_0, uv (attribute 2: a[0xa0], a[0xa4]) -> o_1
    Shader vs = build(g, 1, 1, {
        ald(0, 0x80), ald(1, 0x84), ald(2, 0x90), ald(3, 0x94), ald(4, 0x98), ald(5, 0x9c), ald(8, 0xa0), ald(9, 0xa4),
        mov32i(6, 0), mov32i(7, 0x3f800000),
        ast(0x70, 0), ast(0x74, 1), ast(0x78, 6), ast(0x7c, 7),
        ast(0x80, 2), ast(0x84, 3), ast(0x88, 4), ast(0x8c, 5),
        ast(0x90, 8), ast(0x94, 9),
        exit_()});
    // fragment shader A: perspective-correct colour (IPA of attribute 0 scaled by 1/w, the way the compiler emits it)
    Shader fs_col = build(g, 2, 5, {
        ipa(8, 0x7c, 0, 255), mufu(8, 8, 4),
        ipa(0, 0x80, 1, 8), ipa(1, 0x84, 1, 8), ipa(2, 0x88, 1, 8), ipa(3, 0x8c, 1, 8),
        exit_()}, 0xF, 0xAA);
    // fragment shader B: texture sample through the c[2] handle table (binding 3 -> word 8 + 2 * 3), coordinates from attribute 1
    Shader fs_tex = build(g, 2, 5, {
        movc(10, 2, 14),
        ipa(8, 0x7c, 0, 255), mufu(8, 8, 4),
        ipa(4, 0x90, 1, 8), ipa(5, 0x94, 1, 8),
        texb(0, 4, 10, 0xF),
        exit_()}, 0xF, 0xAA00);
    // fragment shader C: constant-buffer colour (c[3] = uniform buffer 0 of the stage) scaled by a shader constant c[1][0] = 0.5
    Shader fs_cb = build(g, 2, 5, {
        movc(8, 1, 0),
        movc(0, 3, 0), movc(1, 3, 1), movc(2, 3, 2), movc(3, 3, 3),
        fmul_r(0, 0, 8), fmul_r(1, 1, 8), fmul_r(2, 2, 8),
        exit_()}, 0xF, 0, {0.5f});

    uint64_t pvs = r.program(vs.data, vs.control), pcol = r.program(fs_col.data, fs_col.control), ptex = r.program(fs_tex.data, fs_tex.control), pcb = r.program(fs_cb.data, fs_cb.control);

    // vertex data: position, colour, uv. One triangle covering the viewport, all vertices (0.2, 0.4, 0.6, 1.0)
    struct V { float x, y, r, g, b, a, u, v; };
    V tri[3] = {{-1, -1, .2f, .4f, .6f, 1, 0, 0}, {3, -1, .2f, .4f, .6f, 1, 2, 0}, {-1, 3, .2f, .4f, .6f, 1, 0, 2}};
    uint64_t vb = r.buffer(tri, sizeof tri);
    uint64_t attrs = g.alloc(12), stream = g.alloc(8), ds = g.alloc(8);
    g.call("nvnVertexAttribStateSetDefaults", {attrs});     g.call("nvnVertexAttribStateSetFormat", {attrs, NVN_FORMAT_RG32F, 0});
    g.call("nvnVertexAttribStateSetDefaults", {attrs + 4}); g.call("nvnVertexAttribStateSetFormat", {attrs + 4, NVN_FORMAT_RGBA32F, 8});
    g.call("nvnVertexAttribStateSetDefaults", {attrs + 8}); g.call("nvnVertexAttribStateSetFormat", {attrs + 8, NVN_FORMAT_RG32F, 24});
    for (int i = 0; i < 3; i++) g.call("nvnVertexAttribStateSetStreamIndex", {attrs + 4u * uint64_t(i), 0});
    g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, sizeof(V)});
    g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 0});

    auto draw = [&](uint64_t pfs, const std::function<void()>& extra) {
        uint64_t clr = g.alloc(16); float z[4] = {0, 0, 0, 1}; std::memcpy(g.h(clr), z, 16);
        g.call("nvnCommandBufferBeginRecording", {r.cb});
        r.set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {r.cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {r.cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {r.cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {r.cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {r.cb, 3, attrs}); g.call("nvnCommandBufferBindVertexStreamState", {r.cb, 1, stream});
        g.call("nvnCommandBufferBindVertexBuffer", {r.cb, 0, r.addr(vb), sizeof tri});
        g.call("nvnCommandBufferBindProgram", {r.cb, pvs, 1}); g.call("nvnCommandBufferBindProgram", {r.cb, pfs, 2});
        extra();
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        r.submit(g.call("nvnCommandBufferEndRecording", {r.cb}));
        return r.read(rt, W, H);
    };

    // A: interpolated colour 0.2 / 0.4 / 0.6 / 1.0 -> 51 / 102 / 153 / 255
    auto img = draw(pcol, [] {});
    CHECK(near4(px(img, W, 3, 3), {51, 102, 153, 255})); CHECK(near4(px(img, W, 28, 20), {51, 102, 153, 255}));

    // C: uniform colour (1.0, 0.8, 0.4, 1.0) * 0.5 on rgb -> 128 (127.5), 102, 51, alpha 255
    float color[4] = {1.0f, 0.8f, 0.4f, 1.0f};
    uint64_t ub = r.buffer(color, 16);
    img = draw(pcb, [&] { g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ub), 16}); });
    CHECK(near4(px(img, W, 10, 10), {128, 102, 51, 255}));

    // fixed-function alpha test (colour state GREATER, reference 0.5): alpha 1.0 passes, alpha 0.4 is discarded and leaves the black clear colour
    {
        uint64_t cs = g.alloc(4), cs0 = g.alloc(4);
        g.call("nvnColorStateSetDefaults", {cs}); g.call("nvnColorStateSetAlphaTest", {cs, NVN_ALPHA_FUNC_GREATER}); g.call("nvnColorStateSetDefaults", {cs0});
        auto alpha_draw = [&](float a) {
            float col[4] = {1.0f, 0.8f, 0.4f, a}; std::memcpy(g.h(r.pmem + (r.addr(ub) - r.pmem)), col, 16);
            return draw(pcb, [&] {
                g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ub), 16});
                g.call("nvnCommandBufferBindColorState", {r.cb, cs}); g.call("nvnCommandBufferSetAlphaRef", {r.cb}, {0.5f});
            });
        };
        auto passed = alpha_draw(1.0f);
        CHECK(near4(px(passed, W, 10, 10), {128, 102, 51, 255}));
        auto rejected = alpha_draw(0.4f);
        CHECK(near4(px(rejected, W, 10, 10), {0, 0, 0, 255}));
        draw(pcb, [&] { g.call("nvnCommandBufferBindColorState", {r.cb, cs0}); });                     // back to the default state
    }

    // B: texture 2x2 through the handle table; uv = (0..2): REPEAT wrap, nearest -> the quadrant colours repeat every uv unit
    uint64_t tex = r.texture(NVN_TEXTURE_TARGET_2D, 2, 2, 1, NVN_FORMAT_RGBA8);
    uint8_t texels[16] = {255, 0, 0, 255,  0, 255, 0, 255,  0, 0, 255, 255,  255, 255, 255, 255};
    uint64_t td = g.alloc(16), reg = g.alloc(24); std::memcpy(g.h(td), texels, 16);
    int32_t rg[6] = {0, 0, 0, 2, 2, 1}; std::memcpy(g.h(reg), rg, 24);
    g.call("nvnTextureWriteTexels", {tex, 0, reg, td});
    uint64_t sbld = g.alloc(kSizeSamplerBuilder), samp = g.alloc(kSizeSampler);
    g.call("nvnSamplerBuilderSetDevice", {sbld, r.dev}); g.call("nvnSamplerBuilderSetDefaults", {sbld});
    g.call("nvnSamplerBuilderSetMinMagFilter", {sbld, NVN_MIN_FILTER_NEAREST, NVN_MAG_FILTER_NEAREST});
    CHECK_EQ(g.call("nvnSamplerInitialize", {samp, sbld}), 1ull);
    uint64_t tpool = g.alloc(kSizeTexturePool), spool = g.alloc(kSizeSamplerPool);
    CHECK_EQ(g.call("nvnTexturePoolInitialize", {tpool, r.pool, r.pool_alloc(0x1000), 64}), 1ull);
    CHECK_EQ(g.call("nvnSamplerPoolInitialize", {spool, r.pool, r.pool_alloc(0x1000), 8}), 1ull);
    g.call("nvnTexturePoolRegisterTexture", {tpool, 7, tex, 0}); g.call("nvnSamplerPoolRegisterSampler", {spool, 2, samp});
    uint64_t handle = g.call("nvnDeviceGetTextureHandle", {r.dev, 7, 2});
    img = draw(ptex, [&] {
        g.call("nvnCommandBufferSetTexturePool", {r.cb, tpool}); g.call("nvnCommandBufferSetSamplerPool", {r.cb, spool});
        g.call("nvnCommandBufferBindTexture", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 3, handle});
    });
    // pixel (x, y) of a 32x32 target covers uv ~ ((x + .5) * 2/32 ... ) over the oversized triangle: u = 2 * (x+.5)/32 * ... : the triangle spans uv 0..2 over clip -1..3, i.e. u = (ndc.x + 1) / 2
    // ndc.x = (x + 0.5) / 16 - 1  ->  u = (x + 0.5) / 32.  With the upper-left origin, v grows with the row index like u grows with the column: v = (31.5 - y)/32?  (NDC y = +1 is row 0)
    // so u = (x+.5)/32, v = (31 - y + .5)/32 is *not* used here: attribute v = (ndc.y + 1) / 2 and ndc.y = 1 - (y + .5) / 16 -> v = 1 - (y + .5) / 32.
    // texel = (u < .5 ? 0 : 1, v < .5 ? 0 : 1): column < 16 -> left, row >= 16 -> v < .5 -> row 0 of the texture
    CHECK(near4(px(img, W, 4, 28), {255, 0, 0, 255}));        // u < .5, v < .5 -> texel (0,0) red
    CHECK(near4(px(img, W, 28, 28), {0, 255, 0, 255}));       // u > .5, v < .5 -> texel (1,0) green
    CHECK(near4(px(img, W, 4, 4), {0, 0, 255, 255}));         // u < .5, v > .5 -> texel (0,1) blue
    CHECK(near4(px(img, W, 28, 4), {255, 255, 255, 255}));    // texel (1,1) white

    // texel fetch and size query through the same handle table: texel (1, 0) is green; width 2, height 2 -> (0.5, 0.25)
    {
        auto run_tex = [&](const std::vector<uint64_t>& code) {
            Shader fs = build(g, 2, 5, code, 0xF, 0);
            return draw(r.program(fs.data, fs.control), [&] {
                g.call("nvnCommandBufferSetTexturePool", {r.cb, tpool}); g.call("nvnCommandBufferSetSamplerPool", {r.cb, spool});
                g.call("nvnCommandBufferBindTexture", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 3, handle});
            });
        };
        Asm f;
        f.op(movc(10, 2, 14)).op(mov32i(11, 0)).op(mov32i(4, 1)).op(mov32i(5, 0)).op(tld_b(0, 4, 10, 0xF, D2, false, false)).op(exit_());
        CHECK(near4(px(run_tex(f.done()), W, 8, 8), {0, 255, 0, 255}));
        Asm q;
        q.op(movc(10, 2, 14)).op(mov32i(11, 0)).op(txq_b(4, 10, 3)).op(i2f_r(0, 4, 2, false)).op(i2f_r(1, 5, 2, false)).op(fmul32i(0, 0, 0.25f)).op(fmul32i(1, 1, 0.125f))
         .op(mov32i(2, 0)).op(mov32i(3, 0x3f800000)).op(exit_());
        CHECK(near4(px(run_tex(q.done()), W, 8, 8), {128, 64, 0, 255}));
    }

    // ---- general control flow and integer ALU, executed: results computed by hand -------------------------------------------------------------------
    {
        auto run = [&](const std::vector<uint64_t>& code, uint32_t uniform0) {
            Shader fs = build(g, 2, 5, code, 0xF, 0);
            uint32_t words[4] = {uniform0, 0, 0, 0};
            uint64_t ubuf = r.buffer(words, 16);
            return draw(r.program(fs.data, fs.control), [&] { g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ubuf), 16}); });
        };
        // if / else (SSY, @P BRA, SYNC): uniform != 0 takes the "then" arm (R0 = 1.0), 0 the "else" arm (R0 = 0.5)
        Asm a = prelude_fs();
        a.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).br(ssy_(), "join").br(bra_(pr(0)), "then")
         .op(mov32i(0, 0x3f000000)).op(sync_()).label("then").op(mov32i(0, 0x3f800000)).op(sync_()).label("join").op(exit_());
        CHECK(near4(px(run(a.done(), 1), W, 8, 8), {255, 0, 0, 255}));
        CHECK(near4(px(run(a.done(), 0), W, 8, 8), {128, 0, 0, 255}));
        // loop with a break: four iterations of R0 += 0.25
        Asm b = prelude_fs();
        b.br(pbk_(), "end").label("loop").op(fadd32i(0, 0, 0.25f)).op(iadd32i(1, 1, 1)).op(isetp_i(0, 1, 4, GE, false)).op(brk_(pr(0))).br(bra_(), "loop").label("end")
         .op(mov32i(1, 0)).op(exit_());
        CHECK(near4(px(run(b.done(), 0), W, 8, 8), {255, 0, 0, 255}));
        // loop with continue: iteration 2 skips the add, iteration 4 breaks before it: 0.25 + 0.25
        Asm c = prelude_fs();
        c.br(pbk_(), "end").label("head").br(pcnt_(), "cont").op(iadd32i(1, 1, 1)).op(isetp_i(0, 1, 4, GE, false)).op(brk_(pr(0)))
         .op(isetp_i(1, 1, 2, EQ, false)).op(cont_(pr(1))).op(fadd32i(0, 0, 0.25f)).label("cont").br(bra_(), "head").label("end").op(mov32i(1, 0)).op(exit_());
        CHECK(near4(px(run(c.done(), 0), W, 8, 8), {128, 0, 0, 255}));
        // predicated exit: uniform != 0 leaves with the early colour, otherwise the later write wins
        Asm d = prelude_fs();
        d.op(movc(5, 3, 0)).op(isetp_r(0, 5, RZ_, NE, false)).op(mov32i(0, 0x3f000000)).op(exitp(pr(0))).op(mov32i(0, 0x3f800000)).op(exit_());
        CHECK(near4(px(run(d.done(), 1), W, 8, 8), {128, 0, 0, 255}));
        CHECK(near4(px(run(d.done(), 0), W, 8, 8), {255, 0, 0, 255}));
        // integer chain: 32-bit multiply from XMAD, LOP3, BFE, funnel shift, popcount, spill through local memory; each result / 255 -> one channel
        uint32_t va = 0x12345, vb = 0x6789, lo = (va * vb) & 0xff;
        Asm e;
        e.op(mov32i(4, va)).op(mov32i(5, vb))
         .op(xmad_r(6, 4, 5, RZ_, 0)).op(xmad_r(7, 4, 5, RZ_, XM_MRG | XM_H1B)).op(xmad_r(6, 4, 7, 6, XM_H1A | XM_H1B | XM_PSL | XM_CBCC)).op(lop_i(17, 6, 0xff, 0))
         .op(mov32i(8, 0xff)).op(mov32i(9, 0x0f)).op(mov32i(10, 0x03)).op(lop3_r(11, 8, 9, 10, 0x96)).op(mov32i(13, 0x404)).op(bfe_r(12, 11, 13, false))
         .op(mov32i(14, 0x80000001u)).op(mov32i(16, 1)).op(shf_lr(15, 14, 16, 14, (1ull << 50) | (1ull << 48)))
         .op(mov32i(18, 0xf0f0f0f0u)).op(popc_r(19, 18))
         .op(stl(RZ_, 8, 12)).op(mov32i(12, 0)).op(ldl(12, RZ_, 8))
         .op(i2f_r(0, 17, 2, false)).op(i2f_r(1, 12, 2, false)).op(i2f_r(2, 15, 2, false)).op(i2f_r(21, 19, 2, false)).op(mov32i(3, 0x3f800000))
         .op(fmul32i(0, 0, 1.0f / 255)).op(fmul32i(1, 1, 1.0f / 255)).op(fmul32i(2, 2, 1.0f / 255)).op(fmul32i(21, 21, 1.0f / 255))
         .op(fadd_r(3, 3, 21)).op(exit_());                                          // alpha = 1 + popcount/255, clamped by the RT format to 1
        CHECK(near4(px(run(e.done(), 0), W, 8, 8), {int(lo), 15, 3, 255}));
        // PRMT forward / backward 4-byte extract and edge clamps (PTX definitions), selected byte 3 of each result
        Asm f;
        f.op(mov32i(4, 0x04030201)).op(mov32i(5, 0x08070605)).op(mov32i(6, 1)).op(mov32i(7, 2)).op(mov32i(3, 0))
         .op(prmt_r(8, 4, 6, 5, 1)).op(prmt_r(9, 4, 6, 5, 2)).op(prmt_r(10, 4, 7, 5, 4)).op(prmt_r(11, 4, 7, 5, 5))
         .op(mov32i(12, 24)).op(shr_r(0, 8, 12, false)).op(shr_r(1, 9, 12, false)).op(shr_r(2, 10, 12, false)).op(shr_r(3, 11, 12, false))
         .op(i2f_r(0, 0, 2, false)).op(i2f_r(1, 1, 2, false)).op(i2f_r(2, 2, 2, false)).op(i2f_r(3, 3, 2, false))
         .op(fmul32i(0, 0, 1.0f / 255)).op(fmul32i(1, 1, 1.0f / 255)).op(fmul32i(2, 2, 1.0f / 255)).op(fmul32i(3, 3, 1.0f / 255)).op(exit_());
        CHECK(near4(px(run(f.done(), 0), W, 8, 8), {5, 7, 4, 3}));
    }

    // a handle naming an unregistered descriptor must not crash the draw
    uint64_t missing = g.call("nvnDeviceGetTextureHandle", {r.dev, 9, 2});     // descriptor 9 was never registered
    img = draw(ptex, [&] { g.call("nvnCommandBufferBindTexture", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 3, missing}); });
    CHECK(near4(px(img, W, 4, 4), {0, 0, 0, 255}));        // an incomplete texture samples as (0,0,0,1)
    return g_failures ? 1 : (std::puts("ok"), 0);
}
