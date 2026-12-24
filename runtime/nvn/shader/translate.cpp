// Maxwell SASS -> GLSL 4.5. The subset implemented is the one Unity/GLSLC shaders use: attribute loads/stores, interpolation, float and integer ALU, fp16 pairs,
// conversions, predicates, bindless-handle texture fetches (TEX, TLD, TLD4, TXQ, shadow compares, arrays, cube, 3D, multisample, offsets), derivatives, local memory
// and general control flow (branches, loops, SSY/SYNC reconvergence, PBK/BRK, PCNT/CONT, predicated EXIT/KIL). Anything else aborts naming the opcode form and a hash of
// the shader. See docs/NVN.md.
//
// Pipeline: decode every reachable instruction -> basic blocks -> resolve the SSY/PBK/PCNT stacks statically (SYNC/BRK/CONT become plain jumps) -> dataflow of the values the
// translator must know at translation time (texture handles built from the c[2] table, small constants) -> emit GLSL: straight-line code when nothing jumps, otherwise a
// `uint pc` state machine (`while (true) { switch (pc) { case ...: } }`).
#include "translate.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <string_view>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "../nvn_enums.hpp"

namespace nxrt::nvn {
namespace {

inline int pop64(uint64_t v) { int n = 0; while (v) { v &= v - 1; n++; } return n; }
struct OpRow { uint64_t mask, val; const char* name; const char* form; };
const std::vector<OpRow>& op_table() {
    static const std::vector<OpRow> t = [] {
        std::vector<OpRow> v;
#define X(m, val, n, f) v.push_back({m, val, n, f});
#include "opcodes.inc"
        NVN_SASS_OPCODES(X)
#undef X
        std::stable_sort(v.begin(), v.end(), [](const OpRow& a, const OpRow& b) { return pop64(a.mask) > pop64(b.mask); });
        return v;
    }();
    return t;
}

struct Fail { std::string msg; };
#if defined(__GNUC__)
#define NVN_TR_PRINTF __attribute__((format(printf, 1, 2)))
#define NVN_TR_PRINTF_M __attribute__((format(printf, 1, 2)))
#else
#define NVN_TR_PRINTF
#define NVN_TR_PRINTF_M
#endif
[[noreturn]] void fail(const char* fmt, ...) NVN_TR_PRINTF;

inline uint32_t bits(uint64_t w, int lo, int n) { return uint32_t((w >> lo) & ((1ull << n) - 1)); }
inline bool bit(uint64_t w, int b) { return (w >> b) & 1; }
inline int32_t sbits(uint64_t w, int lo, int n) { return int32_t(bits(w, lo, n) << (32 - n)) >> (32 - n); }

constexpr int RZ = 255;
constexpr uint32_t kCtlMagic = 0x98761234u;
constexpr int kStageVertex = 1, kStageFragment = 5, kStageCompute = 0x40;          // SPH stage numbers; compute has no SPH, the number is internal

struct Sph {
    uint32_t type = 0, stage = 0;
    uint8_t imap[32] = {};
    uint32_t omap_targets = 0; bool omap_sample_mask = false, omap_depth = false;
};

// What the translator knows about a register's content at translation time: a texture handle assembled from the c[2] table, or a constant.
struct Sym {
    int tex = -1, samp = -1; bool cst = false; uint32_t val = 0;
    bool operator==(const Sym& o) const { return tex == o.tex && samp == o.samp && cst == o.cst && (!cst || val == o.val); }
};
struct State { Sym r[256]; };
struct Insn { uint32_t pc = 0; uint64_t w = 0; const OpRow* op = nullptr; };
struct Block { uint32_t pc = 0; std::vector<Insn> ins; };
// One hardware stack of typed tokens: 'S' (SSY), 'B' (PBK), 'C' (PCNT), each with its target address
struct Stacks {
    std::vector<std::pair<char, uint32_t>> t;
    bool operator==(const Stacks& o) const { return t == o.t; }
};
struct TexKind {
    int dim = 1; bool array = false, shadow = false, ms = false;                    // dim: 0 = 1D, 1 = 2D, 2 = 3D, 3 = cube
    bool operator==(const TexKind& o) const { return dim == o.dim && array == o.array && shadow == o.shadow && ms == o.ms; }
};

constexpr uint32_t kEntry = 8;                                                              // the first word of the stream is a scheduling word
inline uint32_t next_pc(uint32_t pc) { uint32_t n = pc + 8; if ((n >> 3) % 4 == 0) n += 8; return n; }   // every fourth word of the stream is a scheduling word

inline uint32_t prev_pc(uint32_t pc) { uint32_t p = pc - 8; if ((p >> 3) % 4 == 0) p -= 8; return p; }

const OpRow* decode(uint64_t w) {
    for (const OpRow& r : op_table()) if ((w & r.mask) == r.val) return &r;
    return nullptr;
}
inline bool is_uncond(uint64_t w) { return bits(w, 16, 3) == 7 && !bit(w, 19); }
inline bool is_dead(uint64_t w) { return bits(w, 16, 3) == 7 && bit(w, 19); }                // @!PT
// EXIT.<csm cc>: the CSM/FCSM conditions (cc 0x18..0x1d) belong to fixed-function culling hardware state; they are modelled as never true, so the exit is skipped
inline bool is_exit_nop(uint64_t w) { uint32_t cc = bits(w, 0, 5); return cc >= 0x18 && cc <= 0x1d; }
// A target that lands on a scheduling word (the address right behind the last instruction of a group, e.g. a branch with offset 0) means the instruction behind it.
inline uint32_t skip_sched(uint32_t t) { return !(t & 7) && (t >> 3) % 4 == 0 ? t + 8 : t; }
inline uint32_t branch_target(const Insn& i) { return skip_sched(uint32_t(int64_t(i.pc) + 8 + sbits(i.w, 20, 24))); }

// A c[2] word that is (part of) a texture handle: texture table (words 8..0xff, 2 per binding) or sampler table (words 0x108..0x1ff)
inline bool c2_handle_part(uint32_t bank, uint32_t word, Sym& out) {
    out = Sym{};
    if (bank != 2 || (word & 1)) return false;
    if (word >= 8 && word < 0x100) { out.tex = int((word - 8) / 2); return true; }
    if (word >= 0x108 && word < 0x200) { out.samp = int((word - 0x108) / 2); return true; }
    return false;
}
// handle = texture part | sampler part, in either order
inline bool sym_combine(const Sym& a, const Sym& b, Sym& o) {
    bool pa = (a.tex >= 0 || a.samp >= 0) && !a.cst, pb = (b.tex >= 0 || b.samp >= 0) && !b.cst;
    if (!pa || !pb || (a.tex >= 0 && b.tex >= 0) || (a.samp >= 0 && b.samp >= 0)) return false;
    o = Sym{}; o.tex = a.tex >= 0 ? a.tex : b.tex; o.samp = a.samp >= 0 ? a.samp : b.samp;
    return true;
}

class Translator {
public:
    Translator(const uint8_t* mem, const ShaderSource& s, StageGlsl& out) : mem_(mem), src_(s), out_(out) {}
    void run();
    // Debug aid (NXRT_NVN_SHADER_DUMP=<dir>): the bytes the translator read, as <hash>.data (GPU code) and <hash>.ctl (control section), for tools/nx-shader.
    void dump(const char* dir) const {
        if (!loaded_ || !const_off_) return;
        std::string h = hash_text();
        char n[512]; std::snprintf(n, sizeof n, "%s/%s.data", dir, h.c_str());
        if (FILE* f = std::fopen(n, "wb")) { std::fwrite(mem_ + src_.data, 1, size_t(std::max<uint64_t>(read_end_, const_off_ + 0x400)), f); std::fclose(f); }
        std::snprintf(n, sizeof n, "%s/%s.ctl", dir, h.c_str());
        if (FILE* f = std::fopen(n, "wb")) { std::fwrite(mem_ + src_.control, 1, 0x878, f); std::fclose(f); }
    }
    // FNV-1a over the code words from 0 to the last decoded instruction (for a straight-line shader: up to and including the final EXIT).
    std::string hash_text() const {
        uint64_t h = 1469598103934665603ull;
        if (loaded_) for (uint32_t pc = 0; pc <= max_pc_; pc += 8) { uint64_t w = rd<uint64_t>(code_at_ + pc); for (int i = 0; i < 8; i++) { h ^= uint8_t(w >> (8 * i)); h *= 1099511628211ull; } }
        else h = 0;
        char b[32]; std::snprintf(b, sizeof b, "%016" PRIx64, h); return b;
    }

private:
    const uint8_t* mem_; ShaderSource src_; StageGlsl& out_;
    bool loaded_ = false;
    Sph sph_;
    uint32_t const_off_ = 0, code_at_ = 0, max_pc_ = 0;
    std::map<uint32_t, std::vector<uint32_t>> brx_;              // BRX address -> distinct targets of its jump table
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> brx_cases_;   // BRX address -> (address the register holds, block it reaches), distinct by register value
    void find_jump_table(const Insn& brx);
    std::map<uint32_t, std::pair<uint32_t, std::vector<uint32_t>>> ldc_tab_;   // LDC address -> (first table word, the words)
    uint64_t read_end_ = 0;
    uint32_t local_size_[3] = {1, 1, 1};
    // program
    std::map<uint32_t, Insn> code_;
    std::map<uint32_t, Block> blocks_;
    std::map<uint32_t, uint32_t> jump_;                        // pc of a SYNC/BRK/CONT -> the address it jumps to
    std::map<uint32_t, std::vector<uint32_t>> succ_;           // block -> successor blocks
    std::set<uint32_t> jump_targets_;                          // blocks entered by a jump (not only by falling through)
    std::map<uint32_t, State> entry_;
    State sym_;
    bool dry_ = false;
    // output
    std::string body_;
    std::set<int> regs_, preds_;
    std::set<int> ins_, outs_, vs_ins_;        // generic attribute indices
    uint32_t ubo_words_[14] = {};
    bool uses_fragw_ = false, alpha_test_ = false, uses_layer_ = false, uses_cc_ = false;
    std::map<std::string, const char*> helpers_;
    uint32_t lmem_words_ = 0;
    struct TexEnt { int idx, samp; TexKind kind; bool weak, used; };
    std::vector<TexEnt> texs_;
    struct ImgEnt { int idx; bool used; int use; };      // use: 1 = loaded, 2 = stored
    std::vector<ImgEnt> imgs_;
    std::map<int, const char*> img_types_;
    int indent_ = 1;

    template <class T> T rd(uint64_t off) const { T v; std::memcpy(&v, mem_ + src_.data + off, sizeof v); return v; }
    template <class T> T rc(uint64_t off) const { T v; std::memcpy(&v, mem_ + src_.control + off, sizeof v); return v; }

    void line(const std::string& s) { if (!dry_) body_ += std::string(size_t(indent_) * 2, ' ') + s + "\n"; }
    static std::string fmt(const char* f, ...) NVN_TR_PRINTF_M;
    void need(const char* name);
    void ext(const char* name) { exts_.insert(name); }
    std::set<std::string> exts_;

    std::string R(int r) { if (r == RZ) return "0u"; regs_.insert(r); return "R" + std::to_string(r); }
    std::string Fl(int r) { if (r == RZ) return "0.0"; return "uintBitsToFloat(" + R(r) + ")"; }
    std::string P(int p, bool inv = false) { std::string s = p == 7 ? "true" : (preds_.insert(p), "P" + std::to_string(p)); return inv ? "!" + s : s; }
    std::string guard(uint64_t w) {
        int p = int(bits(w, 16, 3)); bool inv = bit(w, 19);
        if (p == 7 && inv) return "if (false) ";
        if (p == 7) return "";
        return "if (" + P(p, inv) + ") ";
    }
    // "if (g) {" / "{" opening a scoped block that the caller closes with line("}")
    std::string open(uint64_t w) { std::string g = guard(w); return g + "{"; }
    void kill(int r) { if (r != RZ) sym_.r[r] = Sym{}; }
    void set_u(uint64_t w, int rd_, const std::string& e) { if (rd_ == RZ) return; kill(rd_); line(guard(w) + R(rd_) + " = " + e + ";"); }
    void set_f(uint64_t w, int rd_, const std::string& e) { set_u(w, rd_, "floatBitsToUint(" + e + ")"); }
    void set_p(uint64_t w, int pd, const std::string& e) { if (pd == 7) return; line(guard(w) + P(pd) + " = " + e + ";"); }
    static std::string flit(uint32_t b) { char s[48]; std::snprintf(s, sizeof s, "uintBitsToFloat(0x%08xu)", b); return s; }
    static std::string ulit(uint32_t b) { char s[24]; std::snprintf(s, sizeof s, "0x%08xu", b); return s; }

    std::string cbuf(uint32_t bank, uint32_t word) {
        if (bank == 1) { uint32_t v = 0; std::memcpy(&v, mem_ + src_.data + const_off_ + word * 4ull, 4); return ulit(v); }
        if (bank < 3) fail("access to driver constant bank %u (word 0x%x) outside the texture-handle pattern", bank, word);
        uint32_t i = bank - 3;
        if (i >= 14) fail("constant buffer bank %u: NVN has only 14 uniform buffer bindings per stage", bank);
        ubo_words_[i] = std::max(ubo_words_[i], word + 1);
        return fmt("cb%u.v[%u][%u]", i, word >> 2, word & 3);
    }
    std::string absneg(std::string e, bool a, bool n) { if (a) e = "abs(" + e + ")"; if (n) e = "(-" + e + ")"; return e; }
    std::string sat(std::string e, bool s) { return s ? "clamp(" + e + ", 0.0, 1.0)" : e; }
    int imm20(uint64_t w) { return int(bits(w, 20, 19) | (bits(w, 56, 1) << 19)); }

    // second source operand of the R/C/I forms as float / uint
    std::string srcb_f(uint64_t w, char kind) {
        switch (kind) {
        case 'R': return Fl(int(bits(w, 20, 8)));
        case 'C': return "uintBitsToFloat(" + cbuf(bits(w, 34, 5), bits(w, 20, 14)) + ")";
        default: return flit(uint32_t(imm20(w)) << 12);
        }
    }
    std::string srcb_u(uint64_t w, char kind) {
        switch (kind) {
        case 'R': return R(int(bits(w, 20, 8)));
        case 'C': return cbuf(bits(w, 34, 5), bits(w, 20, 14));
        default: { int v = imm20(w); v = (v << 12) >> 12; return ulit(uint32_t(v)); }
        }
    }
    // operands B and C of the three-source integer forms: R (Rb, Rc), C (c[], Rc), I (imm, Rc), c = "Rc" form (Rc in the B slot, c[] as third)
    void src_bc(uint64_t w, char kind, std::string& B, std::string& C) {
        int r39 = int(bits(w, 39, 8));
        if (kind == 'c') { B = R(r39); C = cbuf(bits(w, 34, 5), bits(w, 20, 14)); }
        else { B = srcb_u(w, kind); C = R(r39); }
    }
    bool known(int r, uint32_t& v) { if (r == RZ) { v = 0; return true; } if (sym_.r[r].cst) { v = sym_.r[r].val; return true; } return false; }
    std::string attr_in(uint32_t addr, bool ipa);

    // ---- program structure
    void discover();
    void resolve_stacks();
    void analyse_values();
    void emit_program();
    void insn(const Insn& in);
    void run_insn(const Insn& in) { try { insn(in); } catch (Fail& f) { f.msg += fmt(" (instruction %016" PRIx64 " at 0x%x)", in.w, in.pc); throw; } }
    void emit_exit_outputs();
    void emit_tex(uint64_t w, std::string_view name, bool bindless);
    void emit_txq(uint64_t w, bool bindless);
    void emit_su(uint64_t w, std::string_view name);
    void store_mask(int rd_, uint32_t mask);
    int tex_slot(int idx, int samp, const TexKind& k, bool weak);
    int handle_of(int reg, int& samp_out, bool& ok);
    void emit_cvt(uint64_t w, std::string_view name, char kind);
    void emit_half(uint64_t w, std::string_view name, char kind);
    void emit_hset(uint64_t w, std::string_view name, char kind);
    void emit_double(uint64_t w, std::string_view name, char kind);
    void emit_mem(uint64_t w, bool store, bool shared);
    void emit_atoms(uint64_t w, bool cas);
    uint32_t smem_words_ = 0;
    void emit_lop3(uint64_t w, char kind);
    void emit_xmad(uint64_t w, char kind);
    void emit_ldc(uint64_t w, uint32_t pc);
    std::string assemble();
    std::string sampler_type(const TexKind& k) const;
};

std::string Translator::fmt(const char* f, ...) {
    char b[512]; va_list ap; va_start(ap, f); std::vsnprintf(b, sizeof b, f, ap); va_end(ap); return b;
}

void fail(const char* f, ...) {
    char b[512]; va_list ap; va_start(ap, f); std::vsnprintf(b, sizeof b, f, ap); va_end(ap);
    throw Fail{b};
}

// ---- GLSL helper functions, emitted once when used ------------------------------------------------------------------------------------------
const std::map<std::string, const char*>& helper_sources() {
    static const std::map<std::string, const char*> m = {
        {"f2i_s", "int f2i_s(float x) { if (isnan(x)) return 0; if (x >= 2147483648.0) return 2147483647; if (x <= -2147483648.0) return int(0x80000000u); return int(x); }\n"},
        {"f2i_u", "uint f2i_u(float x) { if (!(x > 0.0)) return 0u; if (x >= 4294967296.0) return 0xffffffffu; return uint(x); }\n"},
        {"f2i_sd", "int f2i_sd(double x) { if (isnan(x)) return 0; if (x >= 2147483648.0lf) return 2147483647; if (x <= -2147483648.0lf) return int(0x80000000u); return int(x); }\n"},
        {"f2i_ud", "uint f2i_ud(double x) { if (!(x > 0.0lf)) return 0u; if (x >= 4294967296.0lf) return 0xffffffffu; return uint(x); }\n"},
        {"bfe_u", "uint bfe_u(uint a, uint pl) { uint pos = pl & 255u, len = (pl >> 8) & 255u; if (len == 0u || pos >= 32u) return 0u; uint v = a >> pos; return len >= 32u ? v : (v & ((1u << len) - 1u)); }\n"},
        {"bfe_s", "uint bfe_s(uint a, uint pl) { uint pos = pl & 255u, len = (pl >> 8) & 255u; if (len == 0u) return 0u; uint top = min(pos + len, 32u) - 1u; int v = int(a) << int(31u - top); return uint(v >> int(min(31u - top + pos, 31u))); }\n"},
        {"bfi_", "uint bfi_(uint ins, uint pl, uint base) { uint pos = pl & 255u, len = (pl >> 8) & 255u; if (pos >= 32u || len == 0u) return base; uint m = (len >= 32u ? 0xffffffffu : ((1u << len) - 1u)) << pos; return (base & ~m) | ((ins << pos) & m); }\n"},
        {"iadd_sat", "uint iadd_sat(uint a, uint b) { int r = int(a + b); if (((a ^ uint(r)) & (b ^ uint(r))) >> 31 != 0u) return (a >> 31) != 0u ? 0x80000000u : 0x7fffffffu; return uint(r); }\n"},
        {"shl64", "uvec2 shl64(uvec2 v, uint n) { if (n == 0u) return v; if (n < 32u) return uvec2(v.x << n, (v.y << n) | (v.x >> (32u - n))); if (n < 64u) return uvec2(0u, v.x << (n - 32u)); return uvec2(0u); }\n"},
        {"shr64", "uvec2 shr64(uvec2 v, uint n, bool sgn) { uint fill = sgn ? uint(int(v.y) >> 31) : 0u; if (n == 0u) return v; if (n < 32u) return uvec2((v.x >> n) | (v.y << (32u - n)), sgn ? uint(int(v.y) >> int(n)) : (v.y >> n)); if (n < 64u) return uvec2(sgn ? uint(int(v.y) >> int(n - 32u)) : (v.y >> (n - 32u)), fill); return uvec2(fill); }\n"},
        {"prmt_", "uint prmt_(uint a, uint sel, uint b) { uint r = 0u; for (uint i = 0u; i < 4u; i++) { uint s = (sel >> (4u * i)) & 15u; uint src = (s & 4u) != 0u ? b : a; uint by = (src >> (8u * (s & 3u))) & 255u; if ((s & 8u) != 0u) by = (by & 128u) != 0u ? 255u : 0u; r |= by << (8u * i); } return r; }\n"},
        {"prmt_m", "uint prmt_m(uint a, uint b, uint c, uint mode) { uint k = c & 3u, r = 0u; for (uint i = 0u; i < 4u; i++) { uint idx = mode == 1u ? k + i : mode == 2u ? 4u + ((k - i) & 3u) : mode == 4u ? max(i, k) : min(i, k); uint by = ((idx < 4u ? a : b) >> (8u * (idx & 3u))) & 255u; r |= by << (8u * i); } return r; }\n"},
        {"flo_", "uint flo_(uint x, bool sgn, bool shamt) { int m = sgn ? findMSB(int(x)) : findMSB(x); if (m < 0) return 0xffffffffu; return shamt ? uint(31 - m) : uint(m); }\n"},
        {"sext_", "uint sext_(uint x, uint bits_) { return uint(int(x << (32u - bits_)) >> int(32u - bits_)); }\n"},
        {"quad", "uint quad_lane() { return (uint(gl_FragCoord.x) & 1u) | ((uint(gl_FragCoord.y) & 1u) << 1); }\n"
                 "float swz_add(float x, float y, uint mask) {\n"
                 "  uint idx = (mask >> (quad_lane() * 2u)) & 3u;\n"
                 "  const float xl[4] = float[4](1.0, -1.0, 1.0, 0.0); const float yl[4] = float[4](1.0, 1.0, -1.0, 1.0);\n"
                 "  return x * xl[idx] + y * yl[idx];\n}\n"},
    };
    return m;
}
void Translator::need(const char* name) {
    helpers_[name] = helper_sources().at(name);
}

// ---- attributes ------------------------------------------------------------------------------------------------------------------------------
std::string Translator::attr_in(uint32_t addr, bool ipa) {
    bool fs = sph_.stage == kStageFragment;
    if (addr >= 0x80 && addr < 0x280) {
        int n = int((addr - 0x80) >> 4), c = int((addr >> 2) & 3);
        ins_.insert(n);
        std::string e = fmt(fs ? "i_%d[%d]" : "a_%d[%d]", n, c);
        if (ipa) {
            // Perspective-correct varyings: the hardware hands out attribute/w; GL hands out the corrected value, so scale by 1/w (gl_FragCoord.w)
            uint32_t t = 0;
            for (int k = 0; k < 4; k++) { uint32_t m = (sph_.imap[n] >> (2 * k)) & 3; if (m) { t = m; break; } }
            if (t == 2 || t == 0) { uses_fragw_ = true; e = "(" + e + " * gl_FragCoord.w)"; }
        }
        return e;
    }
    if (fs && ipa) {
        switch (addr) {
        case 0x70: return "gl_FragCoord.x"; case 0x74: return "gl_FragCoord.y"; case 0x78: return "gl_FragCoord.z"; case 0x7c: return "gl_FragCoord.w";
        default: break;
        }
    }
    fail("%s attribute address 0x%x is not supported", ipa ? "interpolated" : "input", addr);
}

// ---- textures ----------------------------------------------------------------------------------------------------------------------------
std::string Translator::sampler_type(const TexKind& k) const {
    static const char* d[4] = {"1D", "2D", "3D", "Cube"};
    std::string s = "sampler";
    s += d[k.dim];
    if (k.ms) s += "MS";
    if (k.array) s += "Array";
    if (k.shadow) s += "Shadow";
    return s;
}
// Finds (or creates) the sampler for handle (idx, samp) with the given kind. A TXQ does not know the sampler type: it joins whatever the shader samples the handle as ("weak"), default 2D.
int Translator::tex_slot(int idx, int samp, const TexKind& k, bool weak) {
    if (weak) {
        for (size_t i = 0; i < texs_.size(); i++) if (texs_[i].idx == idx && texs_[i].samp == samp && !texs_[i].weak) { if (!dry_) texs_[i].used = true; return int(i); }
        for (size_t i = 0; i < texs_.size(); i++) if (texs_[i].idx == idx && texs_[i].samp == samp) { if (!dry_) texs_[i].used = true; return int(i); }
        texs_.push_back({idx, samp, k, true, !dry_});
        return int(texs_.size()) - 1;
    }
    for (size_t i = 0; i < texs_.size(); i++) if (texs_[i].idx == idx && texs_[i].samp == samp && texs_[i].kind == k) { texs_[i].weak = false; if (!dry_) texs_[i].used = true; return int(i); }
    texs_.push_back({idx, samp, k, false, !dry_});
    return int(texs_.size()) - 1;
}
// The handle register must hold a c[2] texture-table word (optionally or-ed with a sampler-table word); returns the texture binding, samp_out the sampler binding (-1: combined)
int Translator::handle_of(int reg, int& samp_out, bool& ok) {
    ok = reg != RZ && sym_.r[reg].tex >= 0;
    if (!ok) { samp_out = -1; return -1; }
    samp_out = sym_.r[reg].samp;
    return sym_.r[reg].tex;
}

static const char* sr_name(uint32_t sr) {          // special-register names of the Maxwell ISA (envytools gm107)
    switch (sr) {
    case 0x00: return "SR_LANEID"; case 0x01: return "SR_CLOCK"; case 0x02: return "SR_VIRTCFG"; case 0x03: return "SR_VIRTID";
    case 0x10: return "SR_PRIM_TYPE"; case 0x11: return "SR_INVOCATION_ID"; case 0x12: return "SR_Y_DIRECTION"; case 0x13: return "SR_THREAD_KILL";
    case 0x14: return "SR_SHADER_TYPE"; case 0x18: case 0x19: case 0x1a: case 0x1b: return "SR_MACHINE_ID"; case 0x1c: return "SR_AFFINITY"; case 0x1d: return "SR_INVOCATION_INFO";
    case 0x1e: return "SR_WSCALEFACTOR_XY"; case 0x1f: return "SR_WSCALEFACTOR_Z"; case 0x20: return "SR_TID"; case 0x21: return "SR_TID.X"; case 0x22: return "SR_TID.Y"; case 0x23: return "SR_TID.Z";
    case 0x24: return "SR_CTA_PARAM"; case 0x25: return "SR_CTAID.X"; case 0x26: return "SR_CTAID.Y"; case 0x27: return "SR_CTAID.Z"; case 0x28: return "SR_NTID";
    case 0x29: return "SR_CIRQUEUEINCRMINUSONE"; case 0x2a: return "SR_NLATC"; case 0x30: return "SR_SWINLO"; case 0x31: return "SR_SWINSZ"; case 0x32: return "SR_SMEMSZ";
    case 0x33: return "SR_SMEMBANKS"; case 0x34: return "SR_LWINLO"; case 0x35: return "SR_LWINSZ"; case 0x36: return "SR_LMEMLOSZ"; case 0x37: return "SR_LMEMHIOFF";
    case 0x38: return "SR_EQMASK"; case 0x39: return "SR_LTMASK"; case 0x3a: return "SR_LEMASK"; case 0x3b: return "SR_GTMASK"; case 0x3c: return "SR_GEMASK"; case 0x3d: return "SR_REGALLOC";
    case 0x50: return "SR_CLOCKLO"; case 0x51: return "SR_CLOCKHI"; case 0x52: return "SR_GLOBALTIMERLO"; case 0x53: return "SR_GLOBALTIMERHI";
    default: return "SR_?";
    }
}

static const char* kComp[4] = {"x", "y", "z", "w"};
inline int regn(int base, int i) { return base == RZ ? RZ : base + i; }

// Writes the vec4 `t_` to the destination registers selected by the component mask (consecutive registers, one per set mask bit).
void Translator::store_mask(int rd_, uint32_t mask) {
    int dst = rd_;
    for (int c = 0; c < 4; c++) if ((mask >> c) & 1) {
        if (dst != RZ) { kill(dst); line("  " + R(dst) + " = floatBitsToUint(t_." + kComp[c] + ");"); }
        if (dst != RZ) dst++;
    }
}

// TEX / TLD / TLD4, bindless (".B", handle in a register) or with the handle taken from c[2][imm13]. Register layout (Maxwell): Ra = [array layer,] coordinates;
// Rb = [bindless handle,] [sample index (TLD multisample),] [lod / bias,] [packed offsets,] [depth reference].
void Translator::emit_tex(uint64_t w, std::string_view name, bool bindless) {
    std::string_view base = bindless ? name.substr(0, name.size() - 1) : name;
    bool is_tex = base == "Tex", is_tld = base == "Tld", is_tld4 = base == "Tld4";
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8)), rb = int(bits(w, 20, 8));
    uint32_t dimf = bits(w, 28, 3), mask = bits(w, 31, 4);
    TexKind kind; kind.array = dimf & 1; kind.dim = int((dimf >> 1) & 3);
    bool dc = false, aoffi = false, ptp = false, ms = false, lod_given = false;
    uint32_t lodm = 0, comp = 0;
    if (is_tex) {
        lodm = bindless ? bits(w, 37, 3) : bits(w, 55, 3); aoffi = bit(w, bindless ? 36 : 54); dc = bit(w, 50);
        lod_given = lodm == 2 || lodm == 3 || lodm == 6 || lodm == 7;
    } else if (is_tld) {
        ms = bit(w, 50); lod_given = bit(w, 55); aoffi = bit(w, 35);
        if (bit(w, 54)) fail("TLD with LOD clamp");
    } else if (is_tld4) {
        dc = bit(w, 50); comp = bindless ? bits(w, 38, 2) : bits(w, 56, 2);
        aoffi = bit(w, bindless ? 36 : 54); ptp = bit(w, bindless ? 37 : 55);
    }
    if (ptp) fail("TLD4 with per-texel offsets (PTP)");
    kind.shadow = dc; kind.ms = ms;
    if (is_tld && kind.dim == 3) fail("TLD on a cube map");
    if (ms && kind.dim != 1) fail("multisample fetch on a non-2D texture");
    int idx, samp = -1; bool ok = true;
    int nx;                                                   // first register of the Rb group after the handle
    if (bindless) { idx = handle_of(rb, samp, ok); nx = regn(rb, 1); }
    else {
        uint32_t word = bits(w, 36, 13);
        if (word < 8 || word >= 0x100 || ((word - 8) & 1)) fail("texture instruction with c[2] word 0x%x: not in the texture-handle table", word);
        idx = int((word - 8) / 2); nx = rb;
    }
    if (!ok) { if (dry_) return; fail("%s handle register R%d does not come from the c[2] texture-handle table", std::string(name).c_str(), rb); }
    int k = tex_slot(idx, samp, kind, false);
    std::string tn = fmt("tex%d", k);

    int ncoord = kind.dim == 0 ? 1 : kind.dim == 1 ? 2 : 3;
    int cr = ra;
    std::string layer;
    if (kind.array) { layer = R(cr); layer = "int(" + layer + " & 0xffffu)"; cr = regn(cr, 1); }
    std::string cf[3], ci[3];
    for (int i = 0; i < ncoord; i++) { cf[i] = Fl(regn(cr, i)); ci[i] = "int(" + R(regn(cr, i)) + ")"; }

    auto vec = [&](const char* pre, std::vector<std::string> v) {
        if (v.size() == 1) return v[0];
        std::string s = std::string(pre) + std::to_string(v.size()) + "(";
        for (size_t i = 0; i < v.size(); i++) s += (i ? ", " : "") + v[i];
        return s + ")";
    };
    // registers behind the handle, in hardware order
    std::string sample_i, lod_s, dref;
    int nreg = nx;
    if (is_tld && ms) { sample_i = "int(" + R(nreg) + ")"; nreg = regn(nreg, 1); }
    if (lod_given) { lod_s = Fl(nreg); if (is_tld) lod_s = "int(" + R(nreg) + ")"; nreg = regn(nreg, 1); }
    std::string off;
    if (aoffi) {
        uint32_t v;
        if (!known(nreg, v)) { if (dry_) return; fail("texture offset register R%d is not a translation-time constant", nreg); }
        nreg = regn(nreg, 1);
        int no = kind.dim == 0 ? 1 : kind.dim == 1 ? 2 : 3;
        std::vector<std::string> o;
        for (int i = 0; i < no; i++) { int x = int((v >> (4 * i)) & 15); if (x >= 8) x -= 16; o.push_back(std::to_string(x)); }
        off = vec("ivec", o);
        if (kind.dim == 3) fail("texture offset on a cube map");
    }
    if (dc) { dref = Fl(nreg); nreg = regn(nreg, 1); }

    std::string call;
    if (is_tex || is_tld4) {
        std::vector<std::string> p;
        for (int i = 0; i < ncoord; i++) p.push_back(cf[i]);
        std::string extra;
        if (is_tex && dc) {
            if (kind.dim == 0 && !kind.array) { p.push_back("0.0"); p.push_back(dref); }
            else if (kind.dim == 3 && kind.array) { p.push_back("float(" + layer + ")"); extra = ", " + dref; }
            else { if (kind.array) p.push_back("float(" + layer + ")"); p.push_back(dref); }
        } else if (kind.array) p.push_back("float(" + layer + ")");
        std::string P = vec("vec", p);
        if (is_tex) {
            bool lod_shadow_bad = dc && (kind.dim == 3 || (kind.array && kind.dim == 1));
            if (lodm == 0) call = off.empty() ? "texture(" + tn + ", " + P + extra + ")" : "textureOffset(" + tn + ", " + P + ", " + off + ")";
            else if (lodm == 1 || lodm == 3 || lodm == 7) {
                if (lod_shadow_bad) fail("explicit-LOD sampling of %s is not available in GLSL", sampler_type(kind).c_str());
                std::string l = lodm == 1 ? "0.0" : lod_s;
                call = off.empty() ? "textureLod(" + tn + ", " + P + extra + ", " + l + ")" : "textureLodOffset(" + tn + ", " + P + ", " + l + ", " + off + ")";
            } else {
                if (lod_shadow_bad) fail("biased sampling of %s is not available in GLSL", sampler_type(kind).c_str());
                call = off.empty() ? "texture(" + tn + ", " + P + extra + ", " + lod_s + ")" : "textureOffset(" + tn + ", " + P + ", " + off + ", " + lod_s + ")";
            }
        } else {
            std::string cs = dc ? ", " + dref : ", " + std::to_string(comp);
            // gather on shadow samplers takes the reference instead of the component
            std::vector<std::string> pg; for (int i = 0; i < ncoord; i++) pg.push_back(cf[i]);
            if (kind.array) pg.push_back("float(" + layer + ")");
            std::string PG = vec("vec", pg);
            call = off.empty() ? "textureGather(" + tn + ", " + PG + cs + ")" : "textureGatherOffset(" + tn + ", " + PG + ", " + off + cs + ")";
        }
        call = "vec4(" + call + ")";
    } else {   // TLD: texelFetch
        std::vector<std::string> p;
        for (int i = 0; i < ncoord; i++) p.push_back(ci[i]);
        if (kind.array) p.push_back(layer);
        std::string P = vec("ivec", p);
        std::string l = ms ? sample_i : (lod_given ? lod_s : "0");
        if (off.empty()) call = "texelFetch(" + tn + ", " + P + ", " + l + ")";
        else {
            if (ms) fail("offset on a multisample fetch");
            call = "texelFetchOffset(" + tn + ", " + P + ", " + l + ", " + off + ")";
        }
    }
    line(open(w) + " vec4 t_ = " + call + ";");
    store_mask(rd_, mask);
    line("}");
}

// TXQ / TXQ.B: texture dimensions. Bindless form: Ra = handle, Ra+1 = mip level; immediate form: handle in c[2][imm13], Ra = mip level.
void Translator::emit_txq(uint64_t w, bool bindless) {
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8));
    uint32_t mode = bits(w, 22, 6), mask = bits(w, 31, 4);
    if (mode != 1) fail("TXQ query mode %u (only dimensions are implemented)", mode);
    int idx, samp = -1; bool ok = true; std::string lod;
    if (bindless) { idx = handle_of(ra, samp, ok); lod = "int(" + R(regn(ra, 1)) + ")"; }
    else {
        uint32_t word = bits(w, 36, 13);
        if (word < 8 || word >= 0x100 || ((word - 8) & 1)) fail("TXQ with c[2] word 0x%x: not in the texture-handle table", word);
        idx = int((word - 8) / 2); lod = "int(" + R(ra) + ")";
    }
    if (!ok) { if (dry_) return; fail("TXQ handle register R%d does not come from the c[2] texture-handle table", ra); }
    // a handle the shader also stores to as an image is queried as an image
    for (size_t i = 0; i < imgs_.size(); i++) if (imgs_[i].idx == idx && img_types_.count(int(i))) {
        const char* t = img_types_.at(int(i));
        int n = std::string_view(t) == "image1D" ? 1 : (std::string_view(t) == "image2D" || std::string_view(t) == "image1DArray") ? 2 : 3;
        if (!dry_) imgs_[i].used = true;
        std::string comp[4] = {"1", "1", "1", "1"};
        for (int c = 0; c < n; c++) comp[c] = n == 1 ? "sz_" : std::string("sz_.") + kComp[c];
        line(open(w) + " " + (n == 1 ? "int" : "ivec" + std::to_string(n)) + " sz_ = imageSize(img" + std::to_string(i) + ");");
        int dst = rd_;
        for (int c = 0; c < 4; c++) if ((mask >> c) & 1) { if (dst != RZ) { kill(dst); line("  " + R(dst) + " = uint(" + comp[c] + ");"); dst++; } }
        line("}");
        return;
    }
    int k = tex_slot(idx, samp, TexKind{}, true);
    const TexKind& kd = texs_[size_t(k)].kind;
    std::string tn = fmt("tex%d", k), sz;
    int n = (kd.dim == 0 ? 1 : kd.dim == 1 ? 2 : kd.dim == 2 ? 3 : 2) + (kd.array ? 1 : 0);
    if (kd.dim == 3 && kd.array) n = 3;
    sz = kd.ms ? "textureSize(" + tn + ")" : "textureSize(" + tn + ", " + lod + ")";
    std::string comp[4] = {"1", "1", "1", kd.ms ? "1" : "textureQueryLevels(" + tn + ")"};
    for (int i = 0; i < n; i++) comp[i] = n == 1 ? "sz_" : std::string("sz_.") + kComp[i];
    line(open(w) + " " + (n == 1 ? "int" : "ivec" + std::to_string(n)) + " sz_ = " + sz + ";");
    int dst = rd_;
    for (int c = 0; c < 4; c++) if ((mask >> c) & 1) {
        if (dst != RZ) { kill(dst); line("  " + R(dst) + " = uint(" + comp[c] + ");"); dst++; }
    }
    line("}");
}

// SUST.P / SULD.P: formatted image store / load, bindless (handle register) or with the handle in c[2][imm13]. The raw (.D) forms and surface atomics are not implemented.
void Translator::emit_su(uint64_t w, std::string_view name) {
    bool store = name == "SustB" || name == "Sust", load = name == "SuldB" || name == "Suld";
    if (!store && !load) fail("surface instruction %s (raw / atomic access) is not implemented", std::string(name).c_str());
    bool bindless = name.back() == 'B';
    uint32_t target = bits(w, 32, 4);
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8));
    int idx = -1, samp = -1; bool ok = true;
    if (bindless) idx = handle_of(int(bits(w, 39, 8)), samp, ok);
    else { uint32_t word = bits(w, 36, 13); if (word < 8 || word >= 0x100 || ((word - 8) & 1)) fail("%s with c[2] word 0x%x", std::string(name).c_str(), word); idx = int((word - 8) / 2); }
    if (!ok) { if (dry_) return; fail("%s handle register R%d does not come from the c[2] table", std::string(name).c_str(), int(bits(w, 39, 8))); }
    int k = -1;
    for (size_t i = 0; i < imgs_.size(); i++) if (imgs_[i].idx == idx) k = int(i);
    if (k < 0) { imgs_.push_back({idx, false, 0}); k = int(imgs_.size()) - 1; }
    if (!dry_) { imgs_[size_t(k)].used = true; imgs_[size_t(k)].use |= store ? 2 : 1; }
    const char* type; int nc;
    switch (target) {
    case 0: type = "image1D"; nc = 1; break;
    case 4: type = "image1DArray"; nc = 2; break;
    case 6: type = "image2D"; nc = 2; break;
    case 8: type = "image2DArray"; nc = 3; break;
    case 10: type = "image3D"; nc = 3; break;
    default: fail("%s target %u", std::string(name).c_str(), target);
    }
    img_types_[k] = type;
    std::string P;
    for (int i = 0; i < nc; i++) P += (i ? ", " : "") + std::string("int(") + R(regn(ra, i)) + ")";
    P = nc == 1 ? P : "ivec" + std::to_string(nc) + "(" + P + ")";
    if (store) {
        std::string v = "vec4(" + Fl(regn(rd_, 0)) + ", " + Fl(regn(rd_, 1)) + ", " + Fl(regn(rd_, 2)) + ", " + Fl(regn(rd_, 3)) + ")";
        line(guard(w) + "imageStore(img" + std::to_string(k) + ", " + P + ", " + v + ");");
    } else {
        ext("GL_EXT_shader_image_load_formatted");
        line(open(w) + " vec4 t_ = imageLoad(img" + std::to_string(k) + ", " + P + ");");
        store_mask(rd_, bits(w, 20, 4));
        line("}");
    }
}

// F2F / F2I / I2F / I2I
void Translator::emit_cvt(uint64_t w, std::string_view name, char kind) {
    int d = int(bits(w, 0, 8));
    uint32_t dsz = bits(w, 8, 2), ssz = bits(w, 10, 2);
    std::string srcw, srcf;                                    // source register / constant as uint and float
    switch (kind) {
    case 'R': srcw = R(int(bits(w, 20, 8))); break;
    case 'C': srcw = cbuf(bits(w, 34, 5), bits(w, 20, 14)); break;
    default:  srcw = (name == "I2f" || name == "I2i") ? ulit(uint32_t((imm20(w) << 12) >> 12)) : ulit(uint32_t(imm20(w)) << 12); break;
    }
    bool neg = bit(w, 45), abs_ = bit(w, 49);
    uint32_t rm = bits(w, 39, 2);
    auto pre_round = [&](const std::string& f, bool ri) {
        if (ri) { const char* fn[4] = {"roundEven", "floor", "ceil", "trunc"}; return std::string(fn[rm]) + "(" + f + ")"; }
        return f;
    };
    auto as_float = [&]() {      // the source as a float32 expression, honouring the source format
        std::string f;
        if (ssz == 2) f = "uintBitsToFloat(" + srcw + ")";
        else if (ssz == 1) f = "unpackHalf2x16(" + srcw + ")[" + (bit(w, 41) ? "1" : "0") + "]";
        else fail("%s from a 64-bit float source", std::string(name).c_str());
        return absneg(f, abs_, neg);
    };
    if ((name == "F2f" || name == "F2i" || name == "I2f") && (ssz == 3 || dsz == 3) && !(name == "F2i" && dsz == 3) && !(name == "I2f" && ssz == 3)) {
        // double precision source / destination (register pairs)
        int rb = int(bits(w, 20, 8));
        auto dsrc = [&]() -> std::string {
            if (kind == 'R') return rb == RZ ? std::string("0.0lf") : "packDouble2x32(uvec2(" + R(rb) + ", " + R(rb + 1) + "))";
            if (kind == 'C') { uint32_t bank = bits(w, 34, 5), word = bits(w, 20, 14); return "packDouble2x32(uvec2(" + cbuf(bank, word) + ", " + cbuf(bank, word + 1) + "))"; }
            return "packDouble2x32(uvec2(0u, " + ulit(uint32_t(imm20(w)) << 12) + "))";
        };
        auto putd = [&](const std::string& e) {
            if (d == RZ) return;
            kill(d); kill(d + 1);
            line(open(w) + " uvec2 t_ = unpackDouble2x32(" + e + ");");
            line("  " + R(d) + " = t_.x; " + R(d + 1) + " = t_.y;");
            line("}");
        };
        auto rnd = [&](const std::string& e, bool ri) { if (!ri) return e; const char* fn[4] = {"roundEven", "floor", "ceil", "trunc"}; return std::string(fn[rm]) + "(" + e + ")"; };
        if (name == "F2f") {
            std::string src = ssz == 3 ? dsrc() : ssz == 2 ? "double(uintBitsToFloat(" + srcw + "))" : "double(unpackHalf2x16(" + srcw + ")[" + (bit(w, 41) ? "1" : "0") + "])";
            src = rnd(absneg(src, abs_, neg), bit(w, 42));
            if (dsz == 3) putd(src);
            else if (dsz == 2) set_f(w, d, sat("float(" + src + ")", bit(w, 50)));
            else set_u(w, d, "packHalf2x16(vec2(float(" + src + "), 0.0))");
        } else if (name == "F2i") {
            std::string f = rnd(absneg(dsrc(), abs_, neg), true);
            bool sgn = bit(w, 12);
            std::string e;
            if (sgn) { need("f2i_sd"); const char* lo[3] = {"-128", "-32768", ""}; const char* hi[3] = {"127", "32767", ""};
                       e = dsz == 2 ? "uint(f2i_sd(" + f + "))" : "uint(clamp(f2i_sd(" + f + "), " + lo[dsz] + ", " + hi[dsz] + "))"; }
            else { need("f2i_ud"); const char* hi[3] = {"255u", "65535u", ""}; e = dsz == 2 ? "f2i_ud(" + f + ")" : "min(f2i_ud(" + f + "), " + hi[dsz] + ")"; }
            set_u(w, d, e);
        } else {   // I2F to f64
            bool sgn = bit(w, 13);
            std::string v = srcw;
            if (ssz < 2) { uint32_t sel = bits(w, 41, 2); v = ssz == 0 ? "((" + srcw + " >> " + std::to_string(8 * sel) + "u) & 0xffu)" : "((" + srcw + " >> " + std::to_string(16 * (sel & 1)) + "u) & 0xffffu)"; if (sgn) { need("sext_"); v = "sext_(" + v + ", " + std::to_string(8u << ssz) + "u)"; } }
            std::string f = sgn ? "double(int(" + v + "))" : "double(" + v + ")";
            if (sgn && abs_) f = "abs(" + f + ")";
            if (neg) f = "(-" + f + ")";
            putd(f);
        }
        return;
    }
    if (name == "F2f") {
        if (dsz != 2 && dsz != 1) fail("F2F to a 64-bit float");
        std::string f = as_float();
        bool ri = bit(w, 42);
        f = pre_round(f, ri);
        f = sat(f, bit(w, 50));
        if (dsz == 2) set_f(w, d, f);
        else set_u(w, d, "packHalf2x16(vec2(" + f + ", 0.0))");
    } else if (name == "F2i") {
        if (dsz == 3) fail("F2I to a 64-bit integer");
        std::string f = pre_round(as_float(), true);
        bool sgn = bit(w, 12);
        std::string e;
        if (sgn) { need("f2i_s"); const char* lo[3] = {"-128", "-32768", ""}; const char* hi[3] = {"127", "32767", ""};
                   e = dsz == 2 ? "uint(f2i_s(" + f + "))" : "uint(clamp(f2i_s(" + f + "), " + lo[dsz] + ", " + hi[dsz] + "))"; }
        else { need("f2i_u"); const char* hi[3] = {"255u", "65535u", ""}; e = dsz == 2 ? "f2i_u(" + f + ")" : "min(f2i_u(" + f + "), " + hi[dsz] + ")"; }
        set_u(w, d, e);
    } else if (name == "I2f") {
        if (ssz == 3) fail("I2F from a 64-bit integer");
        bool sgn = bit(w, 13);
        uint32_t sel = bits(w, 41, 2);
        std::string v;
        if (ssz == 0) v = "((" + srcw + " >> " + std::to_string(8 * sel) + "u) & 0xffu)";
        else if (ssz == 1) v = "((" + srcw + " >> " + std::to_string(16 * (sel & 1)) + "u) & 0xffffu)";
        else v = srcw;
        if (sgn && ssz < 2) { need("sext_"); v = "sext_(" + v + ", " + std::to_string(8u << ssz) + "u)"; }
        std::string f;
        if (sgn) { std::string iv = "int(" + v + ")"; if (abs_) iv = "abs(" + iv + ")"; f = "float(" + iv + ")"; }
        else f = "float(" + v + ")";
        if (neg) f = "(-" + f + ")";
        if (dsz == 2) set_f(w, d, f);
        else if (dsz == 1) set_u(w, d, "packHalf2x16(vec2(" + f + ", 0.0))");
        else fail("I2F to a 64-bit float");
    } else {   // I2i
        if (ssz == 3 || dsz == 3) fail("I2I with 64-bit operands");
        bool ssgn = bit(w, 13), dsgn = bit(w, 12);
        uint32_t sel = bits(w, 41, 2);
        std::string v;
        if (ssz == 0) v = "((" + srcw + " >> " + std::to_string(8 * sel) + "u) & 0xffu)";
        else if (ssz == 1) v = "((" + srcw + " >> " + std::to_string(16 * (sel & 1)) + "u) & 0xffffu)";
        else v = srcw;
        if (ssgn && ssz < 2) { need("sext_"); v = "sext_(" + v + ", " + std::to_string(8u << ssz) + "u)"; }
        // value as a (signed or unsigned) number; |x| and -x on the integer, then saturate to the destination range
        std::string e = v;
        if (abs_ || neg) {
            std::string iv = "int(" + v + ")";
            if (!ssgn) iv = "int(" + v + ")";
            if (abs_) iv = "abs(" + iv + ")";
            if (neg) iv = "(-" + iv + ")";
            e = "uint(" + iv + ")";
        }
        if (bit(w, 50)) {
            // saturate: interpret the source as signed (ssgn) or unsigned and clamp to the destination type's range
            if (dsz == 2) { if (dsgn) e = ssgn ? e : "min(" + e + ", 0x7fffffffu)"; else e = ssgn ? "uint(max(int(" + e + "), 0))" : e; }
            else {
                std::string lo = dsgn ? (dsz == 0 ? "-128" : "-32768") : "0", hi = dsgn ? (dsz == 0 ? "127" : "32767") : (dsz == 0 ? "255" : "65535");
                std::string iv = ssgn ? "int(" + e + ")" : "int(min(" + e + ", 0x7fffffffu))";
                e = "uint(clamp(" + iv + ", " + lo + ", " + hi + "))";
            }
        }
        if (dsz < 2) {
            if (dsgn) { need("sext_"); e = "sext_(" + e + ", " + std::to_string(8u << dsz) + "u)"; }
            else e = "(" + e + " & " + (dsz == 0 ? "0xffu" : "0xffffu") + ")";
        }
        set_u(w, d, e);
    }
}

// ---- packed fp16 (HADD2 / HMUL2 / HFMA2 and the comparisons HSET2 / HSETP2), register / constant / 9-bit-immediate / 32-bit-immediate forms ------------------------------
// Operand swizzle of a 32-bit register holding two halves: 0 = (h0, h1), 1 = f32 (converted, both lanes), 2 = (h0, h0), 3 = (h1, h1)
static std::string half_vec(const std::string& word, uint32_t mode) {
    std::string u = "unpackHalf2x16(" + word + ")";
    switch (mode) {
    case 0: return u;
    case 1: return "vec2(uintBitsToFloat(" + word + "))";
    case 2: return "vec2(" + u + ".x)";
    default: return "vec2(" + u + ".y)";
    }
}
static std::string half_mod(std::string e, bool neg, bool abs_) { if (abs_) e = "abs(" + e + ")"; if (neg) e = "(-" + e + ")"; return e; }
// 9-bit immediate of the I forms: the top nine bits of a binary16 (sign separate), i.e. imm9 << 6
static uint32_t half_imm9(uint64_t w, int lo, int signbit) { return (bits(w, lo, 9) << 6) | (bit(w, signbit) ? 0x8000u : 0u); }
static std::string half_lit(uint32_t packed) { char b[40]; std::snprintf(b, sizeof b, "unpackHalf2x16(0x%08xu)", packed); return b; }

void Translator::emit_half(uint64_t w, std::string_view name, char kind) {
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    bool is_add = name == "Hadd2" || name == "Hadd232i", is_mul = name == "Hmul2" || name == "Hmul232i", is_fma = name == "Hfma2";
    bool i32 = kind == 'i';
    if (kind != 'R' && kind != 'C' && kind != 'I' && kind != 'i' && kind != 'c') fail("%s form", std::string(name).c_str());
    std::string A, B, C;
    bool sat_ = false; uint32_t dmode = 0;
    if (i32) {
        // 32I: Ra (swizzle bits 53-54, neg bit 56 of HADD2), a pair of 16-bit immediates (low half bits 20-35, high half bits 36-51)
        uint32_t amode = bits(w, 53, 2);
        A = half_mod(half_vec(R(a), amode), is_add && bit(w, 56), false);
        B = half_lit(bits(w, 20, 16) | (bits(w, 36, 16) << 16));
        if (is_fma) C = half_mod("unpackHalf2x16(" + R(d) + ")", bit(w, 52), false);
        else sat_ = bit(w, 52);
    } else if (kind == 'R') {
        uint32_t amode = bits(w, 47, 2), bmode = bits(w, 28, 2);
        bool nega = !is_mul && bit(w, 43), absa = bit(w, 44);
        std::string rb = R(int(bits(w, 20, 8)));
        A = half_mod(half_vec(R(a), amode), nega && !is_fma, absa && !is_fma);
        B = half_mod(half_vec(rb, bmode), bit(w, 31), is_fma ? false : bit(w, 30));
        if (is_fma) C = half_mod(half_vec(R(int(bits(w, 39, 8))), bits(w, 35, 2)), bit(w, 30), false);
        sat_ = bit(w, 32); dmode = bits(w, 49, 2);
    } else {
        // C / I / Rc forms: A swizzle 47-48; B = c[] (C), two 9-bit immediates (I) or R39 (Rc); HFMA2's C = R39 (C, I) or c[] (Rc), swizzle bits 53-54, neg bit 51
        uint32_t amode = bits(w, 47, 2);
        bool nega = !is_fma && bit(w, 43), absa = !is_fma && bit(w, 44);
        A = half_mod(half_vec(R(a), amode), nega, absa);
        std::string cb = (kind == 'C' || kind == 'c') ? cbuf(bits(w, 34, 5), bits(w, 20, 14)) : "0u";
        if (kind == 'I') B = half_lit(half_imm9(w, 20, 29) | (half_imm9(w, 30, 56) << 16));            // the sign bits 29 / 56 belong to the immediates
        else if (kind == 'C') B = half_mod("vec2(uintBitsToFloat(" + cb + "))", !is_mul && bit(w, 56), !is_fma && bit(w, 54));      // a constant-buffer operand of a half instruction is an f32 (e.g. 0.2126 = 0x3e59c000)
        else B = half_mod(half_vec(R(int(bits(w, 39, 8))), bits(w, 53, 2)), bit(w, 56), false);
        if (is_fma) {
            if (kind == 'c') C = half_mod("vec2(uintBitsToFloat(" + cb + "))", bit(w, 51), false);
            else C = half_mod(half_vec(R(int(bits(w, 39, 8))), bits(w, 53, 2)), bit(w, 51), false);
        }
        sat_ = bit(w, 52); dmode = bits(w, 49, 2);
    }
    std::string e = is_add ? A + " + " + B : is_mul ? A + " * " + B : "fma(" + A + ", " + B + ", " + C + ")";
    if (sat_) e = "clamp(" + e + ", 0.0, 1.0)";
    line(open(w) + " vec2 h_ = " + e + ";");
    if (d != RZ) {
        kill(d);
        if (dmode == 0) line("  " + R(d) + " = packHalf2x16(h_);");
        else if (dmode == 1) line("  " + R(d) + " = floatBitsToUint(h_.x);");
        else if (dmode == 2) line("  " + R(d) + " = (" + R(d) + " & 0xffff0000u) | (packHalf2x16(h_) & 0xffffu);");
        else line("  " + R(d) + " = (" + R(d) + " & 0xffffu) | (packHalf2x16(vec2(h_.y, 0.0)) << 16);");       // MRG_H1 keeps the low half and takes lane 1 of the result
    }
    line("}");
}

// HSET2 / HSETP2: per-half comparison. cmp: 4-bit float condition (as FSETP), operands as above
void Translator::emit_hset(uint64_t w, std::string_view name, char kind) {
    bool setp = name == "Hsetp2";
    if (kind != 'R' && kind != 'C' && kind != 'I') fail("%s form", std::string(name).c_str());
    uint32_t cmp, bop = bits(w, 45, 2); bool hand = false, bf, nega = bit(w, 43), absa = bit(w, 44);
    std::string A, B;
    uint32_t amode = bits(w, 47, 2);
    if (kind == 'R') {
        cmp = bits(w, 35, 4); hand = bit(w, 49); bf = bit(w, 49);
        B = half_mod(half_vec(R(int(bits(w, 20, 8))), bits(w, 28, 2)), bit(w, 31), bit(w, 30));
    } else {
        cmp = bits(w, 49, 4); hand = bit(w, 53); bf = bit(w, 53);
        if (kind == 'I') B = half_lit(half_imm9(w, 20, 29) | (half_imm9(w, 30, 56) << 16));
        else B = half_mod("vec2(uintBitsToFloat(" + cbuf(bits(w, 34, 5), bits(w, 20, 14)) + "))", bit(w, 56), bit(w, 54));
    }
    A = half_mod(half_vec(R(int(bits(w, 8, 8))), amode), nega, absa);
    line(open(w) + " vec2 a_ = " + A + ", b_ = " + B + ";");
    auto c1 = [&](const char* c) {
        std::string x = std::string("a_.") + c, y = std::string("b_.") + c;
        std::string nan = "(isnan(" + x + ") || isnan(" + y + "))", num = "(!isnan(" + x + ") && !isnan(" + y + "))";
        static const char* o[7] = {"false", "<", "==", "<=", ">", "!=", ">="};
        if (cmp == 0) return std::string("false");
        if (cmp == 15) return std::string("true");
        if (cmp == 7) return num;
        if (cmp == 8) return nan;
        if (cmp <= 6) return "(" + x + " " + o[cmp] + " " + y + " && " + num + ")";
        return "(" + x + " " + o[cmp - 8] + " " + y + " || " + nan + ")";
    };
    line("  bool c0_ = " + c1("x") + ", c1_ = " + c1("y") + ";");
    if (setp) {
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        auto bo = [&](const std::string& x) { return bop == 0 ? "(" + x + " && " + q + ")" : bop == 1 ? "(" + x + " || " + q + ")" : "(" + x + " != " + q + ")"; };
        if (bop > 2) fail("HSETP2 boolean op %u", bop);
        int p1 = int(bits(w, 3, 3)), p2 = int(bits(w, 0, 3));
        if (hand) {
            if (p1 != 7) { preds_.insert(p1); line("  P" + std::to_string(p1) + " = " + bo("(c0_ && c1_)") + ";"); }
            if (p2 != 7) { preds_.insert(p2); line("  P" + std::to_string(p2) + " = " + bo("!(c0_ && c1_)") + ";"); }
        } else {
            if (p1 != 7) { preds_.insert(p1); line("  P" + std::to_string(p1) + " = " + bo("c0_") + ";"); }
            if (p2 != 7) { preds_.insert(p2); line("  P" + std::to_string(p2) + " = " + bo("c1_") + ";"); }
        }
    } else {
        int d = int(bits(w, 0, 8));
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        if (bop > 2) fail("HSET2 boolean op %u", bop);
        auto bo = [&](const std::string& x) { return bop == 0 ? "(" + x + " && " + q + ")" : bop == 1 ? "(" + x + " || " + q + ")" : "(" + x + " != " + q + ")"; };
        if (d != RZ) {
            kill(d);
            std::string t = bf ? "0x3c00u" : "0xffffu";
            line("  " + R(d) + " = (" + bo("c0_") + " ? " + t + " : 0u) | ((" + bo("c1_") + " ? " + t + " : 0u) << 16);");
        }
    }
    line("}");
}

// ---- double precision (register pairs Rn, Rn+1) --------------------------------------------------------------------------------------------------
static std::string float_cmp(uint32_t comp, const std::string& A, const std::string& B) {
    std::string nan = "(isnan(" + A + ") || isnan(" + B + "))", num = "(!isnan(" + A + ") && !isnan(" + B + "))";
    static const char* o[7] = {"false", "<", "==", "<=", ">", "!=", ">="};
    if (comp == 0) return "false";
    if (comp == 15) return "true";
    if (comp == 7) return num;
    if (comp == 8) return nan;
    if (comp <= 6) return "(" + A + " " + o[comp] + " " + B + " && " + num + ")";
    return "(" + A + " " + o[comp - 8] + " " + B + " || " + nan + ")";
}

void Translator::emit_double(uint64_t w, std::string_view name, char kind) {
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    auto dreg = [&](int r) { return r == RZ ? std::string("0.0lf") : "packDouble2x32(uvec2(" + R(r) + ", " + R(r + 1) + "))"; };
    auto dsrc = [&](char k, int r20) -> std::string {          // second operand: register pair, constant pair or the high bits as immediate
        if (k == 'R') return dreg(r20);
        if (k == 'C') { uint32_t bank = bits(w, 34, 5), word = bits(w, 20, 14); return "packDouble2x32(uvec2(" + cbuf(bank, word) + ", " + cbuf(bank, word + 1) + "))"; }
        return "packDouble2x32(uvec2(0u, " + ulit(uint32_t(imm20(w)) << 12) + "))";
    };
    auto mod = [](std::string e, bool neg, bool abs_) { if (abs_) e = "abs(" + e + ")"; if (neg) e = "(-" + e + ")"; return e; };
    auto put = [&](const std::string& e) {
        if (d == RZ) return;
        kill(d); kill(d + 1);
        line(open(w) + " uvec2 t_ = unpackDouble2x32(" + e + ");");
        line("  " + R(d) + " = t_.x; " + R(d + 1) + " = t_.y;");
        line("}");
    };
    if (kind != 'R' && kind != 'C' && kind != 'I' && kind != 'c') fail("%s form", std::string(name).c_str());
    if (name == "Dadd") {
        put(mod(dreg(a), bit(w, 48), bit(w, 46)) + " + " + mod(dsrc(kind, int(bits(w, 20, 8))), bit(w, 45), bit(w, 49)));
    } else if (name == "Dmul") {
        put(dreg(a) + " * " + mod(dsrc(kind, int(bits(w, 20, 8))), bit(w, 48), false));
    } else if (name == "Dfma") {
        std::string B, C; int r39 = int(bits(w, 39, 8));
        if (kind == 'c') { B = dreg(r39); uint32_t bank = bits(w, 34, 5), word = bits(w, 20, 14); C = "packDouble2x32(uvec2(" + cbuf(bank, word) + ", " + cbuf(bank, word + 1) + "))"; }
        else { B = dsrc(kind, int(bits(w, 20, 8))); C = dreg(r39); }
        put("fma(" + dreg(a) + ", " + mod(B, bit(w, 48), false) + ", " + mod(C, bit(w, 49), false) + ")");
    } else if (name == "Dmnmx") {
        std::string A = mod(dreg(a), bit(w, 48), bit(w, 46)), B = mod(dsrc(kind, int(bits(w, 20, 8))), bit(w, 45), bit(w, 49));
        put("(" + P(int(bits(w, 39, 3)), bit(w, 42)) + " ? min(" + A + ", " + B + ") : max(" + A + ", " + B + "))");
    } else if (name == "Dset" || name == "Dsetp") {
        bool set = name == "Dset";
        std::string A = set ? mod(dreg(a), bit(w, 43), bit(w, 54)) : mod(dreg(a), bit(w, 43), bit(w, 7));
        std::string B = set ? mod(dsrc(kind, int(bits(w, 20, 8))), bit(w, 53), bit(w, 44)) : mod(dsrc(kind, int(bits(w, 20, 8))), bit(w, 6), bit(w, 44));
        std::string cmp = float_cmp(bits(w, 48, 4), A, B);
        uint32_t bop = bits(w, 45, 2);
        if (bop > 2) fail("%s boolean op %u", std::string(name).c_str(), bop);
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        auto bo = [&](const std::string& x) { return bop == 0 ? "(" + x + " && " + q + ")" : bop == 1 ? "(" + x + " || " + q + ")" : "(" + x + " != " + q + ")"; };
        if (set) set_u(w, d, "(" + bo(cmp) + " ? " + (bit(w, 52) ? "0x3f800000u" : "0xffffffffu") + " : 0u)");
        else {
            int p1 = int(bits(w, 3, 3)), p2 = int(bits(w, 0, 3));
            line(open(w) + " bool c_ = " + cmp + ";");
            if (p1 != 7) { preds_.insert(p1); line("  P" + std::to_string(p1) + " = " + bo("c_") + ";"); }
            if (p2 != 7) { preds_.insert(p2); line("  P" + std::to_string(p2) + " = " + bo("!c_") + ";"); }
            line("}");
        }
    }
}

// ---- LDS / STS (shared memory, compute) and LDL / STL (per-invocation spill space): one `uint` array each, 8..128-bit accesses ------------------------------
void Translator::emit_mem(uint64_t w, bool store, bool shared) {
    if (shared && sph_.stage != kStageCompute) fail("%s outside a compute shader", store ? "STS" : "LDS");
    const char* arr = shared ? "smem" : "lmem";
    uint32_t& words = shared ? smem_words_ : lmem_words_;
    const uint32_t dyn = shared ? 8192 : 1024;
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8));
    uint32_t type = bits(w, 48, 3);
    if (type > 6) fail("memory access type %u", type);
    int32_t off = sbits(w, 20, 24);
    std::string last = std::to_string(dyn - 1) + "u";
    if (type >= 4) {
        int n = type == 4 ? 1 : type == 5 ? 2 : 4;
        if (ra == RZ) {
            for (int i = 0; i < n; i++) {
                uint32_t wi = uint32_t((off + 4 * i) >> 2);
                words = std::max(words, wi + 1);
                if (store) line(guard(w) + fmt("%s[%u] = ", arr, wi) + R(regn(rd_, i)) + ";");
                else if (rd_ + i != RZ) { kill(rd_ + i); line(guard(w) + R(rd_ + i) + fmt(" = %s[%u];", arr, wi)); }
            }
            return;
        }
        words = std::max(words, dyn);
        line(open(w) + " uint ma_ = (" + R(ra) + " + " + ulit(uint32_t(off)) + ") >> 2u;");
        for (int i = 0; i < n; i++) {
            std::string at = std::string(arr) + "[min(ma_ + " + std::to_string(i) + "u, " + last + ")]";
            if (store) line("  " + at + " = " + R(regn(rd_, i)) + ";");
            else if (rd_ + i != RZ) { kill(rd_ + i); line("  " + R(rd_ + i) + " = " + at + ";"); }
        }
        line("}");
        return;
    }
    // 8 / 16-bit access: type 0 u8, 1 s8, 2 u16, 3 s16
    bool half = type >= 2, sgn = type & 1;
    words = std::max(words, ra == RZ ? uint32_t(off >> 2) + 1 : dyn);
    line(open(w) + " uint mb_ = " + (ra == RZ ? ulit(uint32_t(off)) : "(" + R(ra) + " + " + ulit(uint32_t(off)) + ")") + ";");
    line("  uint mi_ = min(mb_ >> 2u, " + last + "), ms_ = (mb_ & 3u) * 8u;");
    std::string at = std::string(arr) + "[mi_]";
    if (store) {
        line(std::string("  uint mm_ = ") + (half ? "0xffffu" : "0xffu") + " << ms_;");
        if (shared) line("  atomicAnd(" + at + ", ~mm_); atomicOr(" + at + ", (" + R(rd_) + " << ms_) & mm_);");
        else line("  " + at + " = (" + at + " & ~mm_) | ((" + R(rd_) + " << ms_) & mm_);");
    } else if (rd_ != RZ) {
        kill(rd_);
        std::string v = "((" + at + " >> ms_) & " + (half ? "0xffffu" : "0xffu") + ")";
        if (sgn) { need("sext_"); v = "sext_(" + v + ", " + (half ? "16u" : "8u") + ")"; }
        line("  " + R(rd_) + " = " + v + ";");
    }
    line("}");
}

// ATOMS / ATOMS.CAS on shared memory, 32-bit operands
void Translator::emit_atoms(uint64_t w, bool cas) {
    if (sph_.stage != kStageCompute) fail("ATOMS outside a compute shader");
    int d = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8)), rb = int(bits(w, 20, 8));
    uint32_t op = cas ? 100 : bits(w, 52, 4), type = cas ? bits(w, 52, 1) * 2 : bits(w, 28, 2);
    if (type >= 2) fail("64-bit shared-memory atomics");
    bool sgn = type == 1;
    if (sgn && (op == 1 || op == 2)) fail("signed ATOMS.MIN/MAX");
    uint32_t off = uint32_t(bits(w, 30, 22)) << 2;
    smem_words_ = 8192;
    line(open(w) + " uint ai_ = min((" + R(ra) + " + " + ulit(off) + ") >> 2u, 8191u);");
    std::string B = R(rb), old;
    if (cas) old = "atomicCompSwap(smem[ai_], " + R(rb) + ", " + R(regn(rb, 1)) + ")";
    else switch (op) {
        case 0: old = "atomicAdd(smem[ai_], " + B + ")"; break;
        case 1: old = "atomicMin(smem[ai_], " + B + ")"; break;
        case 2: old = "atomicMax(smem[ai_], " + B + ")"; break;
        case 5: old = "atomicAnd(smem[ai_], " + B + ")"; break;
        case 6: old = "atomicOr(smem[ai_], " + B + ")"; break;
        case 7: old = "atomicXor(smem[ai_], " + B + ")"; break;
        case 8: old = "atomicExchange(smem[ai_], " + B + ")"; break;
        default: fail("ATOMS operation %u (INC/DEC)", op);
    }
    if (d != RZ) { kill(d); line("  " + R(d) + " = " + old + ";"); } else line("  " + old + ";");
    line("}");
}

// LOP3: result bit = lut[(a << 2) | (b << 1) | c]
static std::string lut_expr(uint32_t lut, const std::string& A, const std::string& B, const std::string& C) {
    switch (lut & 255) {
    case 0x00: return "0u"; case 0xff: return "0xffffffffu";
    case 0xf0: return A; case 0xcc: return B; case 0xaa: return C;
    case 0x0f: return "(~" + A + ")"; case 0x33: return "(~" + B + ")"; case 0x55: return "(~" + C + ")";
    case 0xc0: return "(" + A + " & " + B + ")"; case 0xfc: return "(" + A + " | " + B + ")"; case 0x3c: return "(" + A + " ^ " + B + ")";
    case 0xa0: return "(" + A + " & " + C + ")"; case 0xfa: return "(" + A + " | " + C + ")"; case 0x5a: return "(" + A + " ^ " + C + ")";
    case 0x88: return "(" + B + " & " + C + ")"; case 0xee: return "(" + B + " | " + C + ")"; case 0x66: return "(" + B + " ^ " + C + ")";
    case 0x80: return "(" + A + " & " + B + " & " + C + ")"; case 0xfe: return "(" + A + " | " + B + " | " + C + ")"; case 0x96: return "(" + A + " ^ " + B + " ^ " + C + ")";
    case 0xca: return "((" + A + " & " + B + ") | (~" + A + " & " + C + "))";
    default: break;
    }
    std::string s;
    for (int i = 0; i < 8; i++) if ((lut >> i) & 1) {
        std::string t = "(" + std::string(i & 4 ? A : "(~" + A + ")") + " & " + (i & 2 ? B : "(~" + B + ")") + " & " + (i & 1 ? C : "(~" + C + ")") + ")";
        s += (s.empty() ? "" : " | ") + t;
    }
    return "(" + s + ")";
}

void Translator::emit_lop3(uint64_t w, char kind) {
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    uint32_t lut; std::string A = R(a), B, C; bool x; int pout = 7; uint32_t pmode = 0;
    if (kind == 'R') { lut = bits(w, 28, 8); B = R(int(bits(w, 20, 8))); C = R(int(bits(w, 39, 8))); x = bit(w, 38); pout = int(bits(w, 48, 3)); pmode = bits(w, 36, 2); }
    else if (kind == 'C') { lut = bits(w, 48, 8); B = cbuf(bits(w, 34, 5), bits(w, 20, 14)); C = R(int(bits(w, 39, 8))); x = bit(w, 56); pout = 7; }
    else { lut = bits(w, 48, 8); int v = imm20(w); v = (v << 12) >> 12; B = ulit(uint32_t(v)); C = R(int(bits(w, 39, 8))); x = false; }
    if (x) fail("LOP3 with the X flag");
    std::string e = lut_expr(lut, A, B, C);
    if (pout != 7) {
        line(open(w) + " uint l_ = " + e + ";");
        if (d != RZ) { kill(d); line("  " + R(d) + " = l_;"); }
        preds_.insert(pout);
        line("  P" + std::to_string(pout) + " = " + (pmode == 2 ? "(l_ == 0u)" : pmode == 3 ? "(l_ != 0u)" : pmode == 1 ? "true" : "false") + ";");
        line("}");
    } else set_u(w, d, e);
}

// XMAD: 16x16 multiply-add, the building block of 32-bit integer multiplication on Maxwell
void Translator::emit_xmad(uint64_t w, char kind) {
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    bool sa, sb, psl = false, mrg = false, h1a, h1b = false, x; uint32_t cmode;
    std::string B, C, Braw;
    sa = bit(w, 48); sb = bit(w, 49); h1a = bit(w, 53);
    if (kind == 'R') { Braw = R(int(bits(w, 20, 8))); C = R(int(bits(w, 39, 8))); psl = bit(w, 36); mrg = bit(w, 37); cmode = bits(w, 50, 3); x = bit(w, 38); h1b = bit(w, 35); }
    else if (kind == 'I') { Braw = ulit(bits(w, 20, 16)); C = R(int(bits(w, 39, 8))); psl = bit(w, 36); mrg = bit(w, 37); cmode = bits(w, 50, 3); x = bit(w, 38); }
    else if (kind == 'C') { Braw = cbuf(bits(w, 34, 5), bits(w, 20, 14)); C = R(int(bits(w, 39, 8))); psl = bit(w, 55); mrg = bit(w, 56); cmode = bits(w, 50, 2); x = bit(w, 54); h1b = bit(w, 52); }
    else { Braw = R(int(bits(w, 39, 8))); C = cbuf(bits(w, 34, 5), bits(w, 20, 14)); cmode = bits(w, 50, 2); x = bit(w, 54); h1b = bit(w, 52); }
    std::string A = R(a);
    auto half = [&](const std::string& v, bool h1, bool sgn) {
        if (sgn) { need("sext_"); return std::string("sext_(") + (h1 ? "(" + v + " >> 16)" : "(" + v + " & 0xffffu)") + ", 16u)"; }
        return h1 ? "(" + v + " >> 16)" : "(" + v + " & 0xffffu)";
    };
    std::string ea = half(A, h1a, sa), eb = kind == 'I' ? Braw : half(Braw, h1b, sb);
    std::string prod = "(" + ea + " * " + eb + ")";
    if (psl) prod = "(" + prod + " << 16)";
    std::string c;
    switch (cmode) {
    case 0: c = C; break;
    case 1: c = "(" + C + " & 0xffffu)"; break;
    case 2: c = "(" + C + " >> 16)"; break;
    case 3: {      // CSFU: sign-fix-up term of signed 32-bit multiplies
        std::string adj;
        if (sa) adj += "((" + A + " >> 31) << 16)";
        if (sb) adj += std::string(adj.empty() ? "" : " + ") + "((" + Braw + " >> 31) << 16)";
        c = adj.empty() ? C : "(" + C + " - (" + adj + "))";
        break;
    }
    case 4: c = "(" + C + " + (" + Braw + " << 16))"; break;
    default: fail("XMAD carry mode %u", cmode);
    }
    std::string e = "(" + prod + " + " + c + (x ? " + CC_C" : "") + ")";
    if (x) uses_cc_ = true;
    if (mrg) e = "((" + e + " & 0xffffu) | (" + Braw + " << 16))";
    set_u(w, d, e);
}

// LDC: indexed constant-buffer read (uniform buffers only)
void Translator::emit_ldc(uint64_t w, uint32_t pc) {
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8));
    uint32_t bank = bits(w, 36, 5), type = bits(w, 48, 3), mode = bits(w, 44, 2);
    if (mode != 0) fail("LDC with the indexed-segment mode %u", mode);
    int32_t off = int32_t(bits(w, 20, 16) << 16) >> 16;
    int n = type == 5 ? 2 : type == 6 ? 4 : 1;
    if (type > 6) fail("LDC type %u", type);
    if (ra == RZ) {
        for (int i = 0; i < n; i++) {
            uint32_t byte = uint32_t(off) + 4u * uint32_t(i);
            std::string word = cbuf(bank, byte >> 2);
            if (type < 4) {
                uint32_t sh = (byte & 3) * 8;
                if (type < 2) word = "((" + word + " >> " + std::to_string(sh) + "u) & 0xffu)"; else word = "((" + word + " >> " + std::to_string(sh & 16) + "u) & 0xffffu)";
                if (type & 1) { need("sext_"); word = "sext_(" + word + ", " + (type < 2 ? "8u" : "16u") + ")"; }
            }
            set_u(w, regn(rd_, i), word);
        }
        return;
    }
    if (bank == 1) {                                  // the table of a BRX (see find_jump_table): the words are known, index them with a constant array
        auto jt = ldc_tab_.find(pc);
        if (jt == ldc_tab_.end()) fail("LDC with a register offset from the shader constants outside a jump table");
        std::string arr = "uint[" + std::to_string(jt->second.second.size()) + "](";
        for (size_t k = 0; k < jt->second.second.size(); k++) arr += (k ? ", " : "") + ulit(jt->second.second[k]);
        arr += ")";
        set_u(w, rd_, arr + "[min(" + R(ra) + " >> 2u, " + std::to_string(jt->second.second.size() - 1) + "u)]");
        return;
    }
    if (bank < 3) fail("LDC with a register offset from driver constant bank %u", bank);
    uint32_t bi = bank - 3;
    if (bi >= 14) fail("constant buffer bank %u: NVN has only 14 uniform buffer bindings per stage", bank);
    ubo_words_[bi] = 4096 * 4;                 // dynamic indexing: declare the largest block we can
    line(open(w) + " uint ca_ = " + R(ra) + " + " + ulit(uint32_t(off)) + ";");
    for (int i = 0; i < n; i++) {
        if (rd_ + i == RZ) continue;
        kill(rd_ + i);
        std::string word = fmt("cb%u.v[(ca_ + %uu) >> 4u][((ca_ + %uu) >> 2u) & 3u]", bi, 4u * unsigned(i), 4u * unsigned(i));
        if (type < 4) {
            word = "((" + word + " >> ((ca_ & 3u) * 8u)) & " + (type < 2 ? "0xffu" : "0xffffu") + ")";
            if (type & 1) { need("sext_"); word = "sext_(" + word + ", " + (type < 2 ? "8u" : "16u") + ")"; }
        }
        line("  " + R(rd_ + i) + " = " + word + ";");
    }
    line("}");
}

// ---- one instruction ---------------------------------------------------------------------------------------------------------------------
void Translator::insn(const Insn& in) {
    uint64_t w = in.w;
    const OpRow* op = in.op;
    std::string_view name = op->name, form = op->form;
    char kind = form.back() == 'i' ? 'i' : (form.size() >= 2 && form.substr(form.size() - 2) == "Rc") ? 'c' : form.back();   // R, C, I, i (32i), c (Rc)
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    bool pt = is_uncond(w);
    auto dest_f = [&](const std::string& e) { set_f(w, d, e); };
    auto cmpop = [&](uint32_t c, const std::string& A, const std::string& B, bool sgn) -> std::string {
        static const char* o[8] = {"", "<", "==", "<=", ">", "!=", ">=", ""};
        if (c == 0) return "false";
        if (c == 7) return "true";
        return sgn ? "(int(" + A + ") " + o[c] + " int(" + B + "))" : "(" + A + " " + o[c] + " " + B + ")";
    };
    auto bopx = [&](uint32_t b, const std::string& x, const std::string& y) {
        if (b > 2) fail("boolean combine operation %u", b);
        return b == 0 ? "(" + x + " && " + y + ")" : b == 1 ? "(" + x + " || " + y + ")" : "(" + x + " != " + y + ")";
    };
    auto setp = [&](const std::string& cmp, uint32_t bop, int qreg, bool qinv, int p1, int p2) {
        std::string q = P(qreg, qinv);
        line(open(w) + " bool c_ = " + cmp + ";");
        if (p1 != 7) { preds_.insert(p1); line("  P" + std::to_string(p1) + " = " + bopx(bop, "c_", q) + ";"); }
        if (p2 != 7) { preds_.insert(p2); line("  P" + std::to_string(p2) + " = " + bopx(bop, "!c_", q) + ";"); }
        line("}");
    };
    // the boolean-valued "SET" family: Rd = condition ? (bf ? 1.0 : 0xffffffff) : 0
    auto set_result = [&](const std::string& cond, bool bf) { set_u(w, d, "(" + cond + " ? " + (bf ? "0x3f800000u" : "0xffffffffu") + " : 0u)"); };

    if (is_dead(w) && name != "Ssy" && name != "Pbk" && name != "Pcnt") return;           // @!PT: never executes

    if (name == "Fmul" || name == "Fmul32i") {
        static const char* sc[8] = {"1.0", "0.5", "0.25", "0.125", "2.0", "4.0", "8.0", "1.0"};
        bool i32 = name == "Fmul32i";
        std::string A = Fl(a), B = i32 ? flit(bits(w, 20, 32)) : srcb_f(w, kind);
        bool neg = !i32 && bit(w, 48), sa = i32 ? bit(w, 55) : bit(w, 50);
        uint32_t sci = i32 ? 0 : bits(w, 41, 3);
        if (sci) A = "(" + A + " * " + sc[sci] + ")";
        if (neg) B = "(-" + B + ")";
        dest_f(sat(A + " * " + B, sa));
    } else if (name == "Ffma" || name == "Ffma32i") {
        std::string A = Fl(a), B, C; bool nb, nc, sa;
        if (name == "Ffma32i") { B = flit(bits(w, 20, 32)); C = Fl(d); nb = bit(w, 56); nc = bit(w, 57); sa = bit(w, 55); }
        else {
            nb = bit(w, 48); nc = bit(w, 49); sa = bit(w, 50);
            int rc_ = int(bits(w, 39, 8));
            if (kind == 'c') { B = Fl(rc_); C = "uintBitsToFloat(" + cbuf(bits(w, 34, 5), bits(w, 20, 14)) + ")"; }
            else { B = srcb_f(w, kind); C = Fl(rc_); }
        }
        if (nb) B = "(-" + B + ")";
        if (nc) C = "(-" + C + ")";
        dest_f(sat("fma(" + A + ", " + B + ", " + C + ")", sa));
    } else if (name == "Fadd" || name == "Fadd32i") {
        bool i32 = name == "Fadd32i";
        std::string A = Fl(a), B = i32 ? flit(bits(w, 20, 32)) : srcb_f(w, kind);
        bool na = i32 ? bit(w, 56) : bit(w, 48), aa = i32 ? bit(w, 54) : bit(w, 46), nb = i32 ? bit(w, 53) : bit(w, 45), ab = i32 ? bit(w, 57) : bit(w, 49);
        dest_f(sat(absneg(A, aa, na) + " + " + absneg(B, ab, nb), !i32 && bit(w, 50)));
    } else if (name == "Mov") {
        if (kind == 'C') {
            uint32_t bank = bits(w, 34, 5), word = bits(w, 20, 14);
            Sym part;
            if (d != RZ && c2_handle_part(bank, word, part)) {                 // texture handle table: byte 0x20 + 8 * binding, sampler table byte 0x420 + 8 * binding
                if (!pt) fail("predicated texture-handle load");
                set_u(w, d, ulit(0)); sym_.r[d] = part; return;
            }
            set_u(w, d, cbuf(bank, word));
        } else if (kind == 'R') {
            int b = int(bits(w, 20, 8));
            set_u(w, d, R(b));
            if (pt && d != RZ) { if (b == RZ) { sym_.r[d].cst = true; sym_.r[d].val = 0; } else sym_.r[d] = sym_.r[b]; }
        } else {
            int v = imm20(w); v = (v << 12) >> 12;
            set_u(w, d, ulit(uint32_t(v)));
            if (pt && d != RZ) { sym_.r[d].cst = true; sym_.r[d].val = uint32_t(v); }
        }
    } else if (name == "Mov32i") {
        set_u(w, d, ulit(bits(w, 20, 32)));
        if (pt && d != RZ) { sym_.r[d].cst = true; sym_.r[d].val = bits(w, 20, 32); }
    } else if (name == "Mufu") {
        static const char* fn[9] = {"cos(%s)", "sin(%s)", "exp2(%s)", "log2(%s)", "(1.0 / %s)", "inversesqrt(%s)", nullptr, nullptr, "sqrt(%s)"};
        uint32_t m = bits(w, 20, 4);
        if (m > 8 || !fn[m]) fail("MUFU operation %u", m);
        std::string s = absneg(Fl(a), bit(w, 46), bit(w, 48));
        char e[160]; std::snprintf(e, sizeof e, fn[m], s.c_str());
        dest_f(sat(e, bit(w, 50)));
    } else if (name == "Rro") {
        dest_f(absneg(srcb_f(w, kind), bit(w, 49), bit(w, 45)));        // range reduction is a no-op: MUFU.SIN/COS take radians here
    } else if (name == "Fmnmx") {
        std::string A = absneg(Fl(a), bit(w, 46), bit(w, 48)), B = absneg(srcb_f(w, kind), bit(w, 49), bit(w, 45));
        dest_f("(" + P(int(bits(w, 39, 3)), bit(w, 42)) + " ? min(" + A + ", " + B + ") : max(" + A + ", " + B + "))");
    } else if (name == "Fsetp" || name == "Fset") {
        bool set = name == "Fset";
        std::string A, B; uint32_t comp, bop;
        if (set) { A = absneg(Fl(a), bit(w, 54), bit(w, 43)); B = absneg(srcb_f(w, kind), bit(w, 44), bit(w, 53)); comp = bits(w, 48, 4); bop = bits(w, 45, 2); }
        else { A = absneg(Fl(a), bit(w, 7), bit(w, 43)); B = absneg(srcb_f(w, kind), bit(w, 44), bit(w, 6)); comp = bits(w, 48, 4); bop = bits(w, 45, 2); }
        std::string nan = "(isnan(" + A + ") || isnan(" + B + "))", num = "(!isnan(" + A + ") && !isnan(" + B + "))", cmp;
        static const char* o[7] = {"false", "<", "==", "<=", ">", "!=", ">="};
        if (comp == 0) cmp = "false";
        else if (comp == 15) cmp = "true";
        else if (comp == 7) cmp = num;
        else if (comp == 8) cmp = nan;
        else if (comp <= 6) cmp = "(" + A + " " + o[comp] + " " + B + " && " + num + ")";
        else cmp = "(" + A + " " + o[comp - 8] + " " + B + " || " + nan + ")";
        if (set) {
            std::string c = bopx(bop, cmp, P(int(bits(w, 39, 3)), bit(w, 42)));
            set_result(c, bit(w, 52));
        } else setp(cmp, bop, int(bits(w, 39, 3)), bit(w, 42), int(bits(w, 3, 3)), int(bits(w, 0, 3)));
    } else if (name == "Fcmp") {
        std::string B, C;
        std::string A = Fl(a);
        int r39 = int(bits(w, 39, 8));
        std::string Bf, Cf;
        if (kind == 'c') { Bf = Fl(r39); Cf = "uintBitsToFloat(" + cbuf(bits(w, 34, 5), bits(w, 20, 14)) + ")"; }
        else { Bf = srcb_f(w, kind); Cf = Fl(r39); }
        uint32_t comp = bits(w, 48, 4);
        static const char* o[7] = {"false", "<", "==", "<=", ">", "!=", ">="};
        std::string nan = "isnan(" + Cf + ")", cmp;
        if (comp == 0) cmp = "false"; else if (comp == 15) cmp = "true";
        else if (comp == 7) cmp = "!" + nan; else if (comp == 8) cmp = nan;
        else if (comp <= 6) cmp = "(" + Cf + " " + o[comp] + " 0.0 && !" + nan + ")";
        else cmp = "(" + Cf + " " + o[comp - 8] + " 0.0 || " + nan + ")";
        dest_f("(" + cmp + " ? " + A + " : " + Bf + ")");
    } else if (name == "Sel") {
        std::string B = srcb_u(w, kind);
        set_u(w, d, "(" + P(int(bits(w, 39, 3)), bit(w, 42)) + " ? " + R(a) + " : " + B + ")");
    } else if (name == "Lop" || name == "Lop32i") {
        bool i32 = name == "Lop32i";
        uint32_t lop = i32 ? bits(w, 53, 2) : bits(w, 41, 2);
        bool ia = i32 ? bit(w, 55) : bit(w, 39), ib = i32 ? bit(w, 56) : bit(w, 40), x = i32 ? bit(w, 57) : bit(w, 43);
        uint32_t pmode = i32 ? 0 : bits(w, 44, 2); int pout = i32 ? 7 : int(bits(w, 48, 3));
        if (x) fail("LOP with the X flag");
        std::string A = R(a), B;
        if (ia) A = a == RZ ? "0xffffffffu" : "(~" + A + ")";
        // texture handle: Rd = Ra | c[2][table word] (or Ra | Rb when both hold parts of a handle)
        if (!i32 && lop == 1 && !ia && !ib && a != RZ) {
            Sym part, o;
            bool have = false;
            if (kind == 'C') have = c2_handle_part(bits(w, 34, 5), bits(w, 20, 14), part);
            else if (kind == 'R' && bits(w, 20, 8) != RZ) { part = sym_.r[bits(w, 20, 8)]; have = true; }
            if (have && sym_combine(sym_.r[a], part, o)) {
                if (!pt) fail("predicated texture-handle combine");
                set_u(w, d, ulit(0)); sym_.r[d] = o; return;
            }
        }
        B = i32 ? ulit(bits(w, 20, 32)) : srcb_u(w, kind);
        if (ib) B = "(~" + B + ")";
        static const char* ops[4] = {"&", "|", "^", ""};
        std::string e = lop == 3 ? B : "(" + A + " " + ops[lop] + " " + B + ")";
        if (pout != 7) {
            line(open(w) + " uint l_ = " + e + ";");
            if (d != RZ) { kill(d); line("  " + R(d) + " = l_;"); }
            preds_.insert(pout);
            line("  P" + std::to_string(pout) + " = " + (pmode == 2 ? "(l_ == 0u)" : pmode == 3 ? "(l_ != 0u)" : pmode == 1 ? "true" : "false") + ";");
            line("}");
        } else {
            set_u(w, d, e);
        }
    } else if (name == "Lop3") {
        emit_lop3(w, kind);
    } else if (name == "Iadd" || name == "Iadd32i") {
        bool i32 = name == "Iadd32i";
        if (!i32 && kind == 'R' && a != RZ && bits(w, 20, 8) != RZ && !bit(w, 49) && !bit(w, 48) && !bit(w, 47) && !bit(w, 43) && !bit(w, 50)) {
            Sym o;
            if (sym_combine(sym_.r[a], sym_.r[bits(w, 20, 8)], o)) { if (!pt) fail("predicated texture-handle combine"); set_u(w, d, ulit(0)); sym_.r[d] = o; return; }
        }
        std::string A = R(a), B = i32 ? ulit(bits(w, 20, 32)) : srcb_u(w, kind);
        bool na = i32 ? bit(w, 56) : bit(w, 49), nb = i32 ? false : bit(w, 48);
        bool x = i32 ? bit(w, 53) : bit(w, 43), cc = i32 ? bit(w, 52) : bit(w, 47), sat_ = i32 ? bit(w, 54) : bit(w, 50);
        if (sat_) {
            need("iadd_sat");
            if (na) A = "(0u - " + A + ")";
            if (nb) B = "(0u - " + B + ")";
            set_u(w, d, "iadd_sat(" + A + ", " + B + ")");
        } else {
            std::string k;
            if (na) A = "(~" + A + ")";
            if (nb) B = "(~" + B + ")";
            int inc = (na ? 1 : 0) + (nb ? 1 : 0);
            if (inc) k += std::to_string(inc) + "u";
            if (x) { k += std::string(k.empty() ? "" : " + ") + "CC_C"; uses_cc_ = true; }
            if (!cc) set_u(w, d, "(" + A + " + " + B + (k.empty() ? "" : " + " + k) + ")");
            else {
                uses_cc_ = true;
                line(open(w) + " uint c1_, c2_ = 0u; uint s_ = uaddCarry(" + A + ", " + B + ", c1_);");
                if (!k.empty()) line("  s_ = uaddCarry(s_, " + k + ", c2_);");
                if (d != RZ) { kill(d); line("  " + R(d) + " = s_;"); }
                line("  CC_C = c1_ | c2_;");
                line("}");
            }
        }
    } else if (name == "Iadd3") {
        if (bit(w, 48) || bit(w, 47)) fail("IADD3 with carry chaining (X/CC)");
        std::string A = R(a), B, C;
        src_bc(w, kind, B, C);
        // half-word operand selects (bits 35-36 / 33-34 / 31-32: none, h0, h1)
        auto hsel = [&](std::string v, uint32_t s) { return s == 1 ? "(" + v + " & 0xffffu)" : s == 2 ? "(" + v + " >> 16)" : v; };
        A = hsel(A, bits(w, 35, 2)); B = hsel(B, bits(w, 33, 2)); C = hsel(C, bits(w, 31, 2));
        if (bit(w, 51)) A = "(0u - " + A + ")";
        if (bit(w, 50)) B = "(0u - " + B + ")";
        if (bit(w, 49)) C = "(0u - " + C + ")";
        std::string e = "(" + A + " + " + B + " + " + C + ")";
        uint32_t sh = bits(w, 37, 2);
        if (sh == 1) e = "(" + e + " >> 16)"; else if (sh == 2) e = "(" + e + " << 16)";
        set_u(w, d, e);
    } else if (name == "Iscadd" || name == "Iscadd32i") {
        bool i32 = name == "Iscadd32i";
        uint32_t sh = i32 ? bits(w, 53, 5) : bits(w, 39, 5);
        std::string A = R(a), B = i32 ? ulit(bits(w, 20, 32)) : srcb_u(w, kind);
        std::string sa = "(" + A + " << " + std::to_string(sh) + "u)";
        if (!i32 && bit(w, 49)) sa = "(0u - " + sa + ")";
        if (!i32 && bit(w, 48)) B = "(0u - " + B + ")";
        set_u(w, d, "(" + sa + " + " + B + ")");
    } else if (name == "Imul" || name == "Imul32i") {
        bool i32 = name == "Imul32i";
        std::string A = R(a), B = i32 ? ulit(bits(w, 20, 32)) : srcb_u(w, kind);
        bool hi = i32 ? bit(w, 53) : bit(w, 39), sgn = i32 ? bit(w, 55) : bit(w, 41);
        if (!hi) set_u(w, d, "(" + A + " * " + B + ")");
        else {
            line(open(w) + " uint hi_, lo_;");
            line(std::string("  ") + (sgn ? "int ih_, il_; imulExtended(int(" + A + "), int(" + B + "), ih_, il_); hi_ = uint(ih_);" : "umulExtended(" + A + ", " + B + ", hi_, lo_);"));
            if (d != RZ) { kill(d); line("  " + R(d) + " = hi_;"); }
            line("}");
        }
    } else if (name == "Imad" || name == "Imad32i") {
        bool i32 = name == "Imad32i";
        std::string A = R(a), B, C;
        bool hi, sgn, negc, negab;
        if (i32) { B = ulit(bits(w, 20, 32)); C = R(d); hi = bit(w, 53); sgn = bit(w, 54); negc = bit(w, 55); negab = bit(w, 56); }
        else { src_bc(w, kind, B, C); hi = bit(w, 54); sgn = bit(w, 53); negc = bit(w, 52); negab = bit(w, 51); }
        if (bit(w, i32 ? 52 : 50) && !i32) fail("IMAD.SAT");
        if (!i32 && bit(w, 49)) fail("IMAD.X");
        std::string prod;
        if (!hi) prod = "(" + A + " * " + B + ")";
        else {
            // high word: umulExtended/imulExtended into a scratch pair
            prod = "mulhi_";
            line(open(w) + " uint hi_, lo_;");
            line(std::string("  ") + (sgn ? "int ih_, il_; imulExtended(int(" + A + "), int(" + B + "), ih_, il_); hi_ = uint(ih_);" : "umulExtended(" + A + ", " + B + ", hi_, lo_);"));
            prod = "hi_";
        }
        if (negab) prod = "(0u - " + prod + ")";
        std::string e = "(" + prod + (negc ? " - " : " + ") + C + ")";
        if (hi) { if (d != RZ) { kill(d); line("  " + R(d) + " = " + e + ";"); } line("}"); }
        else set_u(w, d, e);
    } else if (name == "Xmad") {
        emit_xmad(w, kind);
    } else if (name == "Shl" || name == "Shr") {
        bool left = name == "Shl";
        std::string A = R(a), B = srcb_u(w, kind);
        bool wrap = bit(w, 39), x = left ? bit(w, 43) : bit(w, 44), sgn = !left && bit(w, 48), brev = !left && bit(w, 40);
        if (x) fail("%s with the X flag", left ? "SHL" : "SHR");
        if (brev) fail("SHR with bit reversal");
        uint32_t cnt;
        bool imm = kind == 'I' || (kind == 'R' && known(int(bits(w, 20, 8)), cnt));
        if (kind == 'I') { int v = imm20(w); cnt = uint32_t((v << 12) >> 12); }
        if (imm) {
            if (wrap) cnt &= 31;
            if (left) set_u(w, d, cnt >= 32 ? "0u" : cnt == 0 ? A : "(" + A + " << " + std::to_string(cnt) + "u)");
            else if (sgn) set_u(w, d, "uint(int(" + A + ") >> " + std::to_string(std::min(cnt, 31u)) + ")");
            else set_u(w, d, cnt >= 32 ? "0u" : cnt == 0 ? A : "(" + A + " >> " + std::to_string(cnt) + "u)");
            return;
        }
        std::string sh = wrap ? "(" + B + " & 31u)" : B;
        if (left) set_u(w, d, wrap ? "(" + A + " << " + sh + ")" : "(" + B + " >= 32u ? 0u : (" + A + " << " + B + "))");
        else if (sgn) set_u(w, d, "uint(int(" + A + ") >> int(" + (wrap ? sh : "min(" + B + ", 31u)") + "))");
        else set_u(w, d, wrap ? "(" + A + " >> " + sh + ")" : "(" + B + " >= 32u ? 0u : (" + A + " >> " + B + "))");
    } else if (name == "Shf") {
        bool left = form[3] == 'L';
        std::string lo = R(a), hi = R(int(bits(w, 39, 8))), n;
        n = kind == 'R' ? R(int(bits(w, 20, 8))) : ulit(bits(w, 20, 6));
        bool wrap = bit(w, 50), high = bit(w, 48), x = bit(w, 49); uint32_t type = bits(w, 37, 2);
        if (x) fail("SHF with the X flag");
        bool is64 = type >= 2, sgn = type == 3;
        need("shl64"); need("shr64");
        std::string cnt = wrap ? "(" + n + " & " + (is64 ? "63u" : "31u") + ")" : "min(" + n + ", " + (is64 ? "64u" : "32u") + ")";
        std::string v = "uvec2(" + lo + ", " + hi + ")";
        std::string r = left ? "shl64(" + v + ", " + cnt + ")" : "shr64(" + v + ", " + cnt + ", " + (sgn ? "true" : "false") + ")";
        set_u(w, d, r + (high ? ".y" : ".x"));
    } else if (name == "Bfe") {
        std::string pl = srcb_u(w, kind);
        bool sgn = bit(w, 48), brev = bit(w, 40);
        if (brev) fail("BFE with bit reversal");
        need(sgn ? "bfe_s" : "bfe_u");
        set_u(w, d, std::string(sgn ? "bfe_s(" : "bfe_u(") + R(a) + ", " + pl + ")");
    } else if (name == "Bfi") {
        std::string pl, base;
        if (kind == 'R' || kind == 'I' || kind == 'C') { pl = srcb_u(w, kind); base = R(int(bits(w, 39, 8))); }
        else { pl = R(int(bits(w, 39, 8))); base = cbuf(bits(w, 34, 5), bits(w, 20, 14)); }
        need("bfi_");
        set_u(w, d, "bfi_(" + R(a) + ", " + pl + ", " + base + ")");
    } else if (name == "Popc") {
        std::string B = srcb_u(w, kind);
        if (bit(w, 40)) B = "(~" + B + ")";
        set_u(w, d, "uint(bitCount(" + B + "))");
    } else if (name == "Flo") {
        std::string B = srcb_u(w, kind);
        if (bit(w, 40)) B = "(~" + B + ")";
        need("flo_");
        set_u(w, d, "flo_(" + B + ", " + (bit(w, 48) ? "true" : "false") + ", " + (bit(w, 41) ? "true" : "false") + ")");
    } else if (name == "Prmt") {
        std::string B, C;
        src_bc(w, kind, B, C);             // PRMT Rd, Ra, selector, Rc: operands (Ra = low source, selector = B, Rc = high source)
        uint32_t mode = bits(w, 48, 3);
        need("prmt_");
        if (mode == 0) set_u(w, d, "prmt_(" + R(a) + ", " + B + ", " + C + ")");
        else if (mode == 3) set_u(w, d, "(((" + R(a) + " >> ((" + B + " & 3u) * 8u)) & 0xffu) * 0x01010101u)");   // RC8
        else if (mode == 1 || mode == 2 || mode == 4 || mode == 5) { need("prmt_m"); set_u(w, d, "prmt_m(" + R(a) + ", " + C + ", " + B + ", " + std::to_string(mode) + "u)"); }   // F4E B4E ECL ECR
        else fail("PRMT mode %u (RC16)", mode);
    } else if (name == "Lea") {
        bool x = bit(w, 46);
        uint32_t sh = bits(w, 39, 5); int pout = int(bits(w, 48, 3));
        std::string A = R(a), B = srcb_u(w, kind);
        if (bit(w, 45)) A = "(0u - " + A + ")";
        std::string sa = "(" + A + " << " + std::to_string(sh) + "u)";
        if (pout == 7 && !x) set_u(w, d, "(" + sa + " + " + B + ")");
        else {
            uses_cc_ = true;
            line(open(w) + " uint c1_, c2_ = 0u; uint s_ = uaddCarry(" + sa + ", " + B + ", c1_);");
            if (x) line("  s_ = uaddCarry(s_, CC_C, c2_);");
            if (d != RZ) { kill(d); line("  " + R(d) + " = s_;"); }
            if (pout != 7) { preds_.insert(pout); line("  P" + std::to_string(pout) + " = (c1_ | c2_) != 0u;"); }
            if (bit(w, 47)) line("  CC_C = c1_ | c2_;");
            line("}");
        }
    } else if (name == "LeaHi") {
        if (bit(w, 47) || bits(w, 48, 3) != 7) fail("LEA.HI with carry output");
        bool x; uint32_t sh; std::string B, C; bool neg;
        if (kind == 'R') { x = bit(w, 38); sh = bits(w, 28, 5); B = R(int(bits(w, 20, 8))); C = R(int(bits(w, 39, 8))); neg = bit(w, 37); }
        else { x = bit(w, 57); sh = bits(w, 51, 5); B = cbuf(bits(w, 34, 5), bits(w, 20, 14)); C = R(int(bits(w, 39, 8))); neg = bit(w, 56); }
        std::string A = R(a); if (neg) A = "(0u - " + A + ")";
        std::string hi = sh == 0 ? C : "((" + C + " << " + std::to_string(sh) + "u) | (" + A + " >> " + std::to_string(32 - sh) + "u))";
        if (x) uses_cc_ = true;
        set_u(w, d, "(" + B + " + " + hi + (x ? " + CC_C" : "") + ")");
    } else if (name == "Imnmx") {
        std::string A = R(a), B = srcb_u(w, kind);
        if (bits(w, 43, 2)) fail("IMNMX with extended modes");
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        bool sgn = bit(w, 48);
        if (sgn) set_u(w, d, "uint(" + q + " ? min(int(" + A + "), int(" + B + ")) : max(int(" + A + "), int(" + B + ")))");
        else set_u(w, d, "(" + q + " ? min(" + A + ", " + B + ") : max(" + A + ", " + B + "))");
    } else if (name == "Isetp" || name == "Iset") {
        bool set = name == "Iset";
        if (bit(w, 43)) fail("%s with the X flag", set ? "ISET" : "ISETP");
        std::string cmp = cmpop(bits(w, 49, 3), R(a), srcb_u(w, kind), bit(w, 48));
        uint32_t bop = bits(w, 45, 2);
        if (set) set_result(bopx(bop, cmp, P(int(bits(w, 39, 3)), bit(w, 42))), bit(w, 44));
        else setp(cmp, bop, int(bits(w, 39, 3)), bit(w, 42), int(bits(w, 3, 3)), int(bits(w, 0, 3)));
    } else if (name == "Icmp") {
        std::string B, C; src_bc(w, kind, B, C);
        std::string cmp = cmpop(bits(w, 49, 3), C, "0u", bit(w, 48));
        set_u(w, d, "(" + cmp + " ? " + R(a) + " : " + B + ")");
    } else if (name == "F2f" || name == "F2i" || name == "I2f" || name == "I2i") {
        emit_cvt(w, name, kind);
    } else if (name == "Hadd2" || name == "Hmul2" || name == "Hfma2" || name == "Hadd232i" || name == "Hmul232i") {
        emit_half(w, name, kind);
    } else if (name == "Hset2" || name == "Hsetp2") {
        emit_hset(w, name, kind);
    } else if (name == "S2r") {
        uint32_t sr = bits(w, 20, 8);
        bool cs = sph_.stage == kStageCompute;
        auto cvx = [&](const char* v) { if (!cs) fail("S2R of compute special register %s (SR %u) outside a compute shader", sr_name(sr), sr); set_u(w, d, v); };
        auto mask = [&](const char* v) { ext("GL_KHR_shader_subgroup_ballot"); set_u(w, d, v); };
        switch (sr) {
        case 0x00:                                                                       // SR_LANEID: quad lane in fragment shaders (the emulated SHFL/FSWZADD domain), subgroup lane elsewhere
            if (sph_.stage == kStageFragment) { need("quad"); set_u(w, d, "quad_lane()"); }
            else { ext("GL_KHR_shader_subgroup_basic"); set_u(w, d, "gl_SubgroupInvocationID"); }
            break;
        case 0x12: set_f(w, d, "1.0"); break;                                            // SR_Y_DIRECTION
        case 0x13: if (sph_.stage != kStageFragment) fail("S2R SR_THREAD_KILL outside a fragment shader"); set_u(w, d, "(gl_HelperInvocation ? 1u : 0u)"); break;
        case 0x1e: case 0x1f: set_f(w, d, "1.0"); break;                                 // SR_WSCALEFACTOR_XY / _Z: viewport W scaling is never enabled, the factors are 1.0
        case 0x20: cvx("(gl_LocalInvocationID.x | (gl_LocalInvocationID.y << 16) | (gl_LocalInvocationID.z << 26))"); break;
        case 0x21: cvx("gl_LocalInvocationID.x"); break; case 0x22: cvx("gl_LocalInvocationID.y"); break; case 0x23: cvx("gl_LocalInvocationID.z"); break;
        case 0x25: cvx("gl_WorkGroupID.x"); break; case 0x26: cvx("gl_WorkGroupID.y"); break; case 0x27: cvx("gl_WorkGroupID.z"); break;
        case 0x38: mask("gl_SubgroupEqMask.x"); break; case 0x39: mask("gl_SubgroupLtMask.x"); break; case 0x3a: mask("gl_SubgroupLeMask.x"); break;
        case 0x3b: mask("gl_SubgroupGtMask.x"); break; case 0x3c: mask("gl_SubgroupGeMask.x"); break;
        default: fail("S2R of special register %s (SR %u, 0x%x)", sr_name(sr), sr, sr);
        }
    } else if (name == "Shfl") {
        uint32_t mode = bits(w, 30, 2), type = bits(w, 28, 2);
        int pd = int(bits(w, 48, 3));
        uint32_t m = bits(w, 20, 5);
        if (mode == 3 && (type & 1) && (m == 1 || m == 2) && sph_.stage == kStageFragment) {
            // butterfly with a quad neighbour in a fragment shader: derivatives
            need("quad");
            std::string v = Fl(a);
            std::string e = m == 1 ? "(" + v + " + dFdxFine(" + v + ") * (((quad_lane() & 1u) == 0u) ? 1.0 : -1.0))"
                                   : "(" + v + " + dFdyFine(" + v + ") * (((quad_lane() & 2u) == 0u) ? 1.0 : -1.0))";
            set_f(w, d, e);
            if (pd != 7) set_p(w, pd, "true");
        } else {
            // general shuffle on the 32-lane subgroup: c = clamp (bits 0-4) | segment mask (bits 8-12), see the PTX shfl definition
            ext("GL_KHR_shader_subgroup_basic"); ext("GL_KHR_shader_subgroup_shuffle");
            std::string B = (type & 1) ? ulit(m) : R(int(bits(w, 20, 8)));
            std::string Cc = (type & 2) ? ulit(bits(w, 34, 13)) : R(int(bits(w, 39, 8)));
            line(open(w) + " uint lane_ = gl_SubgroupInvocationID, sg_ = (" + Cc + " >> 8) & 31u, cl_ = " + Cc + " & 31u;");
            line("  uint max_ = (lane_ & sg_) | (cl_ & ~sg_), min_ = lane_ & sg_; uint j_; bool ok_;");
            switch (mode) {
            case 0: line("  j_ = min_ | (" + B + " & ~sg_); ok_ = j_ <= max_;"); break;
            case 1: line("  j_ = lane_ - " + B + "; ok_ = int(j_) >= int(min_);"); break;
            case 2: line("  j_ = lane_ + " + B + "; ok_ = j_ <= max_;"); break;
            default: line("  j_ = lane_ ^ " + B + "; ok_ = j_ <= max_;"); break;
            }
            if (d != RZ) { kill(d); line("  " + R(d) + " = ok_ ? subgroupShuffle(" + R(a) + ", j_ & 31u) : " + R(a) + ";"); }
            if (pd != 7) { preds_.insert(pd); line("  P" + std::to_string(pd) + " = ok_;"); }
            line("}");
        }
    } else if (name == "Vote") {
        // VOTE.{ALL,ANY,EQ} Rd, Pd, Pa: Rd = ballot of Pa over the active lanes, Pd = the vote
        ext("GL_KHR_shader_subgroup_vote"); ext("GL_KHR_shader_subgroup_ballot");
        uint32_t mode = bits(w, 48, 2); int pd = int(bits(w, 45, 3));
        if (mode > 2) fail("VOTE mode %u", mode);
        line(open(w) + " bool v_ = " + P(int(bits(w, 39, 3)), bit(w, 42)) + ";");
        if (d != RZ) { kill(d); line("  " + R(d) + " = subgroupBallot(v_).x;"); }
        if (pd != 7) { preds_.insert(pd); line(std::string("  P") + std::to_string(pd) + " = " + (mode == 0 ? "subgroupAll(v_)" : mode == 1 ? "subgroupAny(v_)" : "subgroupAllEqual(v_)") + ";"); }
        line("}");
    } else if (name == "Votevtg") {
        // VOTE.VTG: vertex/geometry-stage culling hint paired with EXIT.FCSM_*; no effect on the outputs
    } else if (name == "Fswzadd") {
        need("quad");
        if (sph_.stage != kStageFragment) fail("FSWZADD outside a fragment shader");
        set_f(w, d, fmt("swz_add(%s, %s, %u)", Fl(a).c_str(), Fl(int(bits(w, 20, 8))).c_str(), bits(w, 28, 8)));
    } else if (name == "Ipa") {
        if (sph_.stage != kStageFragment) fail("IPA outside a fragment shader");
        if (bit(w, 38)) fail("indexed IPA");
        std::string e = attr_in(bits(w, 28, 10), true);
        uint32_t m = bits(w, 54, 2);
        if (m == 1) e = "(" + e + " * " + Fl(int(bits(w, 20, 8))) + ")";
        dest_f(sat(e, bit(w, 51)));
    } else if (name == "Ald") {
        if (sph_.stage != kStageVertex) fail("ALD outside a vertex shader");
        if (bit(w, 31) || bit(w, 32) || bits(w, 20, 11) == 0) fail("ALD with P/O flags or physical addressing");
        uint32_t n = bits(w, 47, 2) + 1, addr = bits(w, 20, 11);
        for (uint32_t i = 0; i < n; i++) {
            int rdi = d + int(i); if (rdi >= RZ) break;
            uint32_t at = addr + i * 4;
            if (at == 0x2f8 || at == 0x2fc) { set_u(w, rdi, at == 0x2f8 ? "uint(gl_InstanceID)" : "uint(gl_VertexID)"); continue; }   // system values
            if (at < 0x80 || at >= 0x280) fail("vertex attribute address 0x%x", at);
            int ai = int((at - 0x80) >> 4); vs_ins_.insert(ai);
            set_u(w, rdi, fmt("floatBitsToUint(a_%d[%d])", ai, int((at >> 2) & 3)));
        }
    } else if (name == "Ast") {
        if (sph_.stage != kStageVertex) fail("AST outside a vertex shader");
        if (bit(w, 31)) fail("AST with the P flag");
        uint32_t n = bits(w, 47, 2) + 1, addr = bits(w, 20, 11); int rs = int(bits(w, 0, 8));
        if (bits(w, 8, 8) != RZ) fail("AST with an indirect address");
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = addr + i * 4; std::string v = Fl(rs + int(i));
            if (at >= 0x70 && at <= 0x7c) line(guard(w) + fmt("gl_Position[%d] = ", int((at - 0x70) >> 2)) + v + ";");
            else if (at >= 0x80 && at < 0x280) { int ai = int((at - 0x80) >> 4); outs_.insert(ai); line(guard(w) + fmt("o_%d[%d] = ", ai, int((at >> 2) & 3)) + v + ";"); }
            else if (at == 0x6c) line(guard(w) + "gl_PointSize = " + v + ";");
            else if (at == 0x64 || at == 0x68) { uses_layer_ = true; line(guard(w) + (at == 0x64 ? "gl_Layer = int(" : "gl_ViewportIndex = int(") + R(rs + int(i)) + ");"); }   // layer / viewport index (raw integer bits)
            else fail("output attribute address 0x%x", at);
        }
    } else if (name == "Tex" || name == "TexB" || name == "Tld" || name == "TldB" || name == "Tld4" || name == "Tld4B") {
        emit_tex(w, name, name.back() == 'B');
    } else if (name == "Txq" || name == "TxqB") {
        emit_txq(w, name == "TxqB");
    } else if (name == "Sust" || name == "SustB" || name == "Suld" || name == "SuldB") {
        emit_su(w, name);
    } else if (name == "Ldl") {
        emit_mem(w, false, false);
    } else if (name == "Stl") {
        emit_mem(w, true, false);
    } else if (name == "Ldc") {
        emit_ldc(w, in.pc);
    } else if (name == "Kil") {
        if (bits(w, 0, 5) != 0xF) fail("KIL with a condition code");
        line(guard(w) + "discard;");
    } else if (name == "Exit") {
        if (is_exit_nop(w)) return;
        if (bits(w, 0, 5) != 0xF) fail("EXIT with condition code 0x%x", bits(w, 0, 5));
        line(guard(w) + "{"); indent_++; emit_exit_outputs(); line("return;"); indent_--; line("}");
    } else if (name == "Bra") {
        if (bits(w, 0, 5) != 0xF) fail("BRA with a condition code");
        uint32_t t = branch_target(in);
        if (t == in.pc) { line(guard(w) + "return;"); return; }                          // `BRA self`: the hardware's end-of-shader trap
        line(guard(w) + fmt("{ pc = 0x%xu; continue; }", t));
    } else if (name == "Brx") {
        if (bits(w, 0, 5) != 0xF) fail("BRX with a condition code");
        const auto& cs = brx_cases_.at(in.pc);
        line(guard(w) + "{"); indent_++;
        line("uint bt_ = " + R(int(bits(w, 8, 8))) + " + " + ulit(uint32_t(int64_t(in.pc) + 8 + sbits(w, 20, 24))) + ";");
        for (size_t k = 0; k + 1 < cs.size(); k++) line(fmt("if (bt_ == 0x%xu) { pc = 0x%xu; continue; }", cs[k].first, cs[k].second));
        line(fmt("pc = 0x%xu; continue;", cs.back().second)); indent_--; line("}");
    } else if (name == "Sync" || name == "Brk" || name == "Cont") {
        if (bits(w, 0, 5) != 0xF) fail("%s with a condition code", std::string(name).c_str());
        line(guard(w) + fmt("{ pc = 0x%xu; continue; }", jump_.at(in.pc)));
    } else if (name == "Ssy" || name == "Pbk" || name == "Pcnt") {
        // reconvergence points are resolved statically (see resolve_stacks)
    } else if (name == "Psetp") {
        auto pr = [&](int lo, int invbit) { return P(int(bits(w, lo, 3)), bit(w, invbit)); };
        uint32_t ab = bits(w, 24, 2), cc = bits(w, 45, 2);
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        std::string a_ = pr(12, 15), b_ = pr(29, 32), p0 = bopx(ab, a_, b_);
        int d0 = int(bits(w, 3, 3)), d1 = int(bits(w, 0, 3));
        line(open(w) + " bool x_ = " + p0 + ";");
        if (d0 != 7) { preds_.insert(d0); line("  P" + std::to_string(d0) + " = " + bopx(cc, "x_", q) + ";"); }
        if (d1 != 7) { preds_.insert(d1); line("  P" + std::to_string(d1) + " = " + bopx(cc, "!x_", q) + ";"); }
        line("}");
    } else if (name == "Pset") {
        auto pr = [&](int lo, int invbit) { return P(int(bits(w, lo, 3)), bit(w, invbit)); };
        std::string c = bopx(bits(w, 45, 2), bopx(bits(w, 24, 2), pr(12, 15), pr(29, 32)), pr(39, 42));
        set_result(c, bit(w, 44));
    } else if (name == "Dadd" || name == "Dmul" || name == "Dfma" || name == "Dmnmx" || name == "Dset" || name == "Dsetp") {
        emit_double(w, name, kind);
    } else if (name == "Lds") {
        emit_mem(w, false, true);
    } else if (name == "Sts") {
        emit_mem(w, true, true);
    } else if (name == "Atoms" || name == "AtomsCas") {
        emit_atoms(w, name == "AtomsCas");
    } else if (name == "Bar") {
        if (sph_.stage != kStageCompute) fail("BAR outside a compute shader");
        uint32_t sub = bits(w, 32, 8);
        if (sub != 0x80) fail("BAR with sub-operation 0x%x (only BAR.SYNC is implemented)", sub);
        line("memoryBarrierShared();"); line("barrier();");
    } else if (name == "P2r" || name == "R2p") {
        if (bit(w, 40)) fail("%s of the condition-code register", name == "P2r" ? "P2R" : "R2P");
        uint32_t byte = bits(w, 41, 2);
        std::string B = srcb_u(w, kind), A = R(a);
        if (name == "P2r") {
            std::string pk;
            for (int i = 0; i < 7; i++) pk += std::string(i ? " | " : "") + "(" + P(i) + " ? " + std::to_string(1u << i) + "u : 0u)";
            set_u(w, d, "((" + A + " & ~" + B + ") | (((" + pk + ") << " + std::to_string(8 * byte) + "u) & " + B + "))");
        } else {
            for (int i = 0; i < 7; i++) {
                line(guard(w) + "if (((" + B + " >> " + std::to_string(i) + "u) & 1u) != 0u) " + P(i) + " = ((" + A + " >> " + std::to_string(8 * byte + uint32_t(i)) + "u) & 1u) != 0u;");
            }
        }
    } else if (name == "Cctl" || name == "Cctll" || name == "Cctlt" || name == "Bpt") {
        // cache control / breakpoint: no effect
    } else if (name == "Membar") {
        line("memoryBarrier();");
    } else if (name == "Depbar" || name == "Nop") {
    } else {
        std::string n = std::string(name);
        const char* why = "";
        if (n == "Ld" || n == "St" || n == "Ldg" || n == "Stg" || n == "Stp" || n == "Atom" || n == "AtomCas" || n == "Red")
            why = ": generic/global memory is addressed with 64-bit GPU addresses that cannot be mapped to a GL buffer (storage buffers are not supported)";
        else if (n == "Texs" || n == "TexsF16" || n == "Tlds" || n == "TldsF16" || n == "Tld4s" || n == "Tld4sF16")
            why = ": short-form texture instruction; the layout of its operand registers is not documented in any source available to the translator (GLSLC does not emit it in the corpus)";
        else if (n == "Txd" || n == "TxdB" || n == "Tmml" || n == "TmmlB" || n == "Txa")
            why = ": texture gradients / LOD queries; the operand register layout has not been verified";
        else if (n[0] == 'V' && n != "Vote" && n != "Votevtg") why = ": video instruction";
        else if (n == "Suatom" || n == "SuatomB" || n == "SuatomB2" || n == "SuatomCas" || n == "SuatomCasB" || n == "Sured" || n == "SuredB" || n == "SuldD" || n == "SuldDB" || n == "SustD" || n == "SustDB")
            why = ": raw or atomic surface access";
        else if (n == "Cset" || n == "Csetp" || n == "Cs2r" || n == "Fchk" || n == "Idp" || n == "Imadsp") why = ": not modelled (condition-code register / rarely used)";
        fail("opcode %s (%s) is not implemented%s", op->name, op->form, why);
    }
}

void Translator::emit_exit_outputs() {
    if (sph_.stage != kStageFragment) return;
    uint32_t omap = sph_.omap_targets;
    if (omap & 8) { alpha_test_ = true; line("if (!alpha_pass(" + Fl(3) + ")) discard;"); }          // fixed-function alpha test on target 0, as the hardware does after the shader
    int base = 0;
    for (int t = 0; t < 8; t++) {
        for (int c = 0; c < 4; c++) if ((omap >> (t * 4 + c)) & 1) line(fmt("fo_%d[%d] = ", t, c) + Fl(base + c) + ";");
        if ((omap >> (t * 4)) & 0xF) base += 4;
    }
    if (sph_.omap_depth) line("gl_FragDepth = " + Fl(pop64(omap) + 1) + ";");        // two registers after the last colour output
}

// ---- control flow ------------------------------------------------------------------------------------------------------------------------
// Decodes every reachable instruction and splits the code into basic blocks. Leaders: the entry, every branch / SSY / PBK / PCNT target and the instruction after a predicated
// control transfer.
void Translator::discover() {
    std::set<uint32_t> leaders{kEntry};
    std::vector<uint32_t> work{kEntry};
    auto push = [&](uint32_t t) { leaders.insert(t); work.push_back(t); };
    while (!work.empty()) {
        uint32_t pc = work.back(); work.pop_back();
        for (;;) {
            if (code_.count(pc)) break;
            if (code_at_ + pc + 8 > const_off_) fail("control flow runs past the end of the code (constants start at 0x%x) at 0x%x", const_off_, pc);
            uint64_t w = rd<uint64_t>(code_at_ + pc);
            max_pc_ = std::max(max_pc_, pc); read_end_ = std::max<uint64_t>(read_end_, code_at_ + pc + 8);
            const OpRow* op = decode(w);
            if (!op) fail("undecodable instruction 0x%016" PRIx64 " at 0x%x", w, pc);
            Insn in{pc, w, op};
            code_[pc] = in;
            std::string_view name = op->name;
            bool nopred = name == "Ssy" || name == "Pbk" || name == "Pcnt";                    // these have no predicate field
            bool dead = !nopred && is_dead(w), uncond = is_uncond(w);
            uint32_t nxt = next_pc(pc);
            bool stop = false;
            if (dead) { pc = nxt; continue; }
            if (name == "Exit") { if (is_exit_nop(w)) { pc = nxt; continue; } if (uncond) stop = true; else leaders.insert(nxt); }
            else if (name == "Bra") {
                uint32_t t = branch_target(in);
                if (bit(w, 5)) fail("BRA through a constant buffer at 0x%x", pc);
                if (t == pc) { if (uncond) stop = true; }                                           // BRA self: end-of-shader trap
                else push(t);
                if (!uncond) leaders.insert(nxt); else stop = true;
            }
            else if (name == "Ssy" || name == "Pbk" || name == "Pcnt") {
                if (bit(w, 5)) fail("%s through a constant buffer at 0x%x", std::string(name).c_str(), pc);
                push(branch_target(in));
            }
            else if (name == "Sync" || name == "Brk" || name == "Cont") { if (uncond) stop = true; else leaders.insert(nxt); }
            else if (name == "Brx") {
                find_jump_table(in);
                for (uint32_t t : brx_[pc]) push(t);
                if (uncond) stop = true; else leaders.insert(nxt);
            }
            else if (name == "Jmx" || name == "Jmp") fail("indirect/absolute branch %s at 0x%x is not implemented", std::string(name).c_str(), pc);
            else if (name == "Cal" || name == "Jcal" || name == "Ret" || name == "Pret" || name == "Longjmp" || name == "Plongjmp" || name == "Pexit")
                fail("subroutine / long-jump instruction %s at 0x%x is not implemented", std::string(name).c_str(), pc);
            if (stop) break;
            pc = nxt;
        }
    }
    // blocks
    for (uint32_t L : leaders) {
        if (!code_.count(L)) fail("branch target 0x%x is not inside the decoded code", L);
        Block b; b.pc = L;
        uint32_t pc = L;
        for (;;) {
            auto it = code_.find(pc);
            if (it == code_.end()) break;
            b.ins.push_back(it->second);
            std::string_view name = it->second.op->name; uint64_t w = it->second.w;
            bool uncond = is_uncond(w);
            if (uncond && ((name == "Exit" && !is_exit_nop(w)) || name == "Bra" || name == "Brx" || name == "Sync" || name == "Brk" || name == "Cont")) break;
            uint32_t n = next_pc(pc);
            if (leaders.count(n)) break;
            pc = n;
        }
        blocks_[L] = std::move(b);
    }
}

// BRX Rx, offset jumps to pc + 8 + offset + Rx. Shader compilers emit it for switch statements as   IMNMX Ri, Ri, last ; SHL Ri, Ri, 2 ; LDC Rx, c[1][Ri + table] ; BRX Rx
// where bank 1 is the shader's own constant data, so the table is known at translation time: read the candidate targets from it.
void Translator::find_jump_table(const Insn& brx) {
    auto back = [&](uint32_t from, const char* nm, int reg) -> const Insn* {
        uint32_t p = from;
        for (int n = 0; n < 48 && p >= 0x10; n++) {
            p = prev_pc(p);
            auto it = code_.find(p);
            if (it == code_.end()) return nullptr;
            const Insn& i = it->second;
            if (std::string_view(i.op->name) == nm && int(bits(i.w, 0, 8)) == reg) return &i;
        }
        return nullptr;
    };
    auto kind_of = [](const Insn& i) { size_t n = std::strlen(i.op->form); return i.op->form[n - 1]; };
    int rx = int(bits(brx.w, 8, 8));
    const Insn* ldc = back(brx.pc, "Ldc", rx);
    if (!ldc || bits(ldc->w, 36, 5) != 1 || bits(ldc->w, 48, 3) != 4 || bits(ldc->w, 44, 2) != 0 || int(bits(ldc->w, 8, 8)) == RZ)
        fail("BRX at 0x%x: the jump table is not a 32-bit load from the shader constants", brx.pc);
    int ri = int(bits(ldc->w, 8, 8));
    const Insn* shl = back(ldc->pc, "Shl", ri);
    if (!shl || kind_of(*shl) != 'I' || imm20(shl->w) != 2) fail("BRX at 0x%x: the table index is not scaled by 4", brx.pc);
    int rj = int(bits(shl->w, 8, 8));
    const Insn* mn = back(shl->pc, "Imnmx", rj);
    if (!mn || kind_of(*mn) != 'I' || bits(mn->w, 39, 3) != 7 || bit(mn->w, 42)) fail("BRX at 0x%x: the table index is not clamped with IMNMX", brx.pc);
    int last = (imm20(mn->w) << 12) >> 12;
    if (last < 0 || last > 4096) fail("BRX at 0x%x: jump table of %d entries", brx.pc, last + 1);
    uint32_t first = uint32_t(int32_t(bits(ldc->w, 20, 16) << 16) >> 16) >> 2;
    if (int32_t(bits(ldc->w, 20, 16) << 16) & 3) fail("BRX at 0x%x: unaligned jump table", brx.pc);
    std::vector<uint32_t>& out = brx_[brx.pc];
    auto& tab = ldc_tab_[ldc->pc]; tab.first = first;
    for (int k = 0; k <= last; k++) {
        uint32_t v = 0;
        std::memcpy(&v, mem_ + src_.data + const_off_ + (first + uint32_t(k)) * 4ull, 4);
        tab.second.push_back(v);
        uint32_t raw = uint32_t(int64_t(brx.pc) + 8 + sbits(brx.w, 20, 24)) + v;
        uint32_t t = skip_sched(raw);
        auto& cases = brx_cases_[brx.pc];
        if (std::none_of(cases.begin(), cases.end(), [&](const auto& c) { return c.first == raw; })) cases.push_back({raw, t});
        if ((t & 7) || (t >> 3) % 4 == 0 || t < kEntry || t >= const_off_) fail("BRX at 0x%x: jump table entry %d (0x%x) is not an instruction address", brx.pc, k, t);
        if (std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    }
}

// Walks the blocks with the hardware's token stack and turns SYNC / BRK / CONT into jumps to the recorded targets. SYNC/BRK/CONT take the nearest token of their kind and drop
// everything above it (a BRK out of an SSY region abandons the SSY token). Arriving at an address that sits on top of the stack (by fall-through or branch) pops it: that is the
// reconvergence point.
void Translator::resolve_stacks() {
    struct Item { uint32_t pc; Stacks st; bool direct; };
    std::map<uint32_t, Stacks> seen;
    std::vector<Item> work{{kEntry, {}, true}};
    while (!work.empty()) {
        Item it = std::move(work.back()); work.pop_back();
        Stacks st = it.st;
        if (!it.direct && !st.t.empty() && st.t.back().second == it.pc) st.t.pop_back();
        auto f = seen.find(it.pc);
        if (f != seen.end()) { if (!(f->second == st)) fail("address 0x%x is reached with different SSY/PBK/PCNT stacks", it.pc); continue; }
        seen[it.pc] = st;
        auto bi = blocks_.find(it.pc);
        if (bi == blocks_.end()) fail("jump into the middle of a block at 0x%x", it.pc);
        const Block& b = bi->second;
        bool open_end = true;
        std::vector<uint32_t>& sc = succ_[it.pc];
        for (const Insn& i : b.ins) {
            std::string_view name = i.op->name; uint64_t w = i.w;
            bool uncond = is_uncond(w);
            if (name != "Ssy" && name != "Pbk" && name != "Pcnt" && is_dead(w)) continue;
            if (name == "Ssy") st.t.push_back({'S', branch_target(i)});
            else if (name == "Pbk") st.t.push_back({'B', branch_target(i)});
            else if (name == "Pcnt") st.t.push_back({'C', branch_target(i)});
            else if (name == "Sync" || name == "Brk" || name == "Cont") {
                char kind = name == "Sync" ? 'S' : name == "Brk" ? 'B' : 'C';
                size_t k = st.t.size();
                while (k > 0 && st.t[k - 1].first != kind) k--;
                if (k == 0) fail("%s at 0x%x without a matching %s token on the stack", std::string(name).c_str(), i.pc, kind == 'S' ? "SSY" : kind == 'B' ? "PBK" : "PCNT");
                uint32_t t = st.t[k - 1].second;
                jump_[i.pc] = t; jump_targets_.insert(t); sc.push_back(t);
                Stacks st2 = st; st2.t.resize(k - 1);
                work.push_back({t, st2, true});
                if (uncond) { open_end = false; break; }
            }
            else if (name == "Bra") {
                uint32_t t = branch_target(i);
                if (t != i.pc) { jump_targets_.insert(t); sc.push_back(t); work.push_back({t, st, false}); }
                if (uncond) { open_end = false; break; }
            }
            else if (name == "Brx") {
                for (uint32_t t : brx_.at(i.pc)) { jump_targets_.insert(t); sc.push_back(t); work.push_back({t, st, false}); }
                if (uncond) { open_end = false; break; }
            }
            else if (name == "Exit") { if (uncond && !is_exit_nop(w)) { open_end = false; break; } }
        }
        if (open_end) {
            uint32_t n = next_pc(b.ins.back().pc);
            if (!blocks_.count(n)) fail("code falls off the end at 0x%x", b.ins.back().pc);
            sc.push_back(n); work.push_back({n, st, false});
        }
    }
    for (auto i = blocks_.begin(); i != blocks_.end();) { if (!seen.count(i->first)) i = blocks_.erase(i); else ++i; }       // reachable only through an SSY target that no SYNC reaches
}

// Dataflow of what must be known at translation time (texture handles, constants): run every block in "dry" mode (no output) to a fixed point.
void Translator::analyse_values() {
    dry_ = true;
    std::vector<uint32_t> work{kEntry};
    entry_[kEntry] = State{};
    size_t iterations = 0;
    while (!work.empty()) {
        if (++iterations > 200000) fail("value analysis does not converge");
        uint32_t pc = work.back(); work.pop_back();
        sym_ = entry_[pc];
        for (const Insn& i : blocks_.at(pc).ins) run_insn(i);
        for (uint32_t s : succ_[pc]) {
            auto f = entry_.find(s);
            if (f == entry_.end()) { entry_[s] = sym_; work.push_back(s); continue; }
            bool changed = false;
            for (int r = 0; r < 256; r++) if (!(f->second.r[r] == sym_.r[r]) && !(f->second.r[r] == Sym{})) { f->second.r[r] = Sym{}; changed = true; }
            if (changed) work.push_back(s);
        }
    }
    dry_ = false;
    body_.clear();
}

void Translator::emit_program() {
    bool sm = !jump_targets_.empty();
    if (sm) {
        line(fmt("uint pc = 0x%xu;", kEntry));
        line("while (true) {"); indent_++;
        line("switch (pc) {");
    }
    for (auto& [pc, b] : blocks_) {
        if (sm) { line(fmt("case 0x%xu:", pc)); indent_++; }
        sym_ = entry_[pc];
        for (const Insn& i : b.ins) run_insn(i);
        if (sm) indent_--;
    }
    if (sm) {
        line("default: return;");
        line("}");
        indent_--; line("}");
    }
}

std::string Translator::assemble() {
    std::string s = "#version 450\n";
    for (const std::string& e : exts_) s += "#extension " + e + " : require\n";
    if (uses_layer_) s += "#extension GL_ARB_shader_viewport_layer_array : require\n";
    bool fs = sph_.stage == kStageFragment, cs = sph_.stage == kStageCompute;
    int tex_base = cs ? 0 : fs ? 16 : 0, tex_limit = fs ? 32 : 16;  // texture units: vertex 0..15, fragment 16..47 (a fragment shader may sample 32 textures; NVN's limit); uniform buffers: 16 per stage
    int stage_unit = cs ? 0 : fs ? 16 : 0;                        // compute has no runtime counterpart yet: units from 0
    if (cs) s += fmt("layout(local_size_x = %u, local_size_y = %u, local_size_z = %u) in;\n", local_size_[0], local_size_[1], local_size_[2]);
    else if (!fs) {
        s += "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };\n";
        for (int n : vs_ins_) s += fmt("layout(location = %d) in vec4 a_%d;\n", n, n);
        for (int n : outs_) s += fmt("layout(location = %d) out vec4 o_%d;\n", n, n);
    } else {
        for (int n : ins_) {
            uint32_t t = 0;
            for (int k = 0; k < 4; k++) { uint32_t m = (sph_.imap[n] >> (2 * k)) & 3; if (m) { t = m; break; } }
            const char* q = t == 1 ? "flat " : t == 3 ? "noperspective " : "";
            s += fmt("layout(location = %d) %sin vec4 i_%d;\n", n, q, n);
        }
        for (int t = 0; t < 8; t++) if ((sph_.omap_targets >> (t * 4)) & 0xF) s += fmt("layout(location = %d) out vec4 fo_%d;\n", t, t);
    }
    for (int i = 0; i < 14; i++) if (ubo_words_[i]) {
        uint32_t v4 = (ubo_words_[i] + 3) / 4; out_.ubo_vec4[i] = v4;
        s += fmt("layout(std140, binding = %d) uniform CB%d { uvec4 v[%u]; } cb%d;\n", stage_unit + i, i, v4, i);
    }
    int unit = 0;
    for (size_t k = 0; k < texs_.size(); k++) {
        if (!texs_[k].used) continue;
        if (unit >= tex_limit) fail("more than %d textures in one shader stage", tex_limit);
        s += fmt("layout(binding = %d) uniform %s tex%zu;\n", tex_base + unit, sampler_type(texs_[k].kind).c_str(), k);
        const TexEnt& t = texs_[k];
        // The driver's c[2] table holds 41 combined-texture slots before the separate-texture slots (observed in every shipped shader: the first separate
        // texture is read at byte 0x20 + 8*41, the first separate sampler at 0x420 + 8*41); bindings from nvnCommandBufferBindSeparate* start there.
        constexpr int kSeparateBase = 41;
        auto sep = [&](int i) { return uint32_t(i >= kSeparateBase ? i - kSeparateBase : i); };
        out_.textures.push_back({sep(t.idx), t.samp < 0 ? 0xFFFFFFFFu : sep(t.samp)});
        unit++;
    }
    for (size_t k = 0; k < imgs_.size(); k++) {
        if (!imgs_[k].used) continue;
        // image bindings start at c[2] texture slot 32 (inferred from the one compute shader of the corpus)
        const char* q = imgs_[k].use == 1 ? "readonly " : imgs_[k].use == 2 ? "writeonly " : "";
        s += fmt("layout(binding = %d) uniform %s%s img%zu;\n", std::max(imgs_[k].idx - 32, 0), q, img_types_.at(int(k)), k);
    }
    if (alpha_test_) {
        out_.alpha_test = true;
        s += fmt("layout(std140, binding = %u) uniform NvnDriver { vec4 alpha_ref; uvec4 alpha_func; } drv;\n", kDriverUboBinding);
        s += "bool alpha_pass(float a) {\n  switch (drv.alpha_func.x) {\n    case 1u: return false;\n    case 2u: return a < drv.alpha_ref.x;\n    case 3u: return a == drv.alpha_ref.x;\n"
             "    case 4u: return a <= drv.alpha_ref.x;\n    case 5u: return a > drv.alpha_ref.x;\n    case 6u: return a != drv.alpha_ref.x;\n    case 7u: return a >= drv.alpha_ref.x;\n    default: return true;\n  }\n}\n";
    }
    for (int r : regs_) s += fmt("uint R%d;\n", r);
    for (int p : preds_) s += fmt("bool P%d;\n", p);
    if (uses_cc_) s += "uint CC_C;\n";
    if (lmem_words_) s += fmt("uint lmem[%u];\n", lmem_words_);
    if (smem_words_) s += fmt("shared uint smem[%u];\n", std::max<uint32_t>(smem_words_, 1));
    for (auto& h : helpers_) s += h.second;
    s += "void main() {\n";
    if (!fs && !cs) s += "  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n";
    for (int r : regs_) s += fmt("  R%d = 0u;\n", r);
    for (int p : preds_) s += fmt("  P%d = false;\n", p);
    if (uses_cc_) s += "  CC_C = 0u;\n";
    if (lmem_words_) s += fmt("  for (uint i = 0u; i < %uu; i++) lmem[i] = 0u;\n", lmem_words_);
    s += body_;
    s += "}\n";
    return s;
}

void Translator::run() {
    if (rc<uint32_t>(0) != kCtlMagic) fail("control section at 0x%llx has no GLSLC magic (0x%08x)", (unsigned long long)src_.control, rc<uint32_t>(0));
    const_off_ = rc<uint32_t>(0x700);
    uint32_t sph_off = rc<uint32_t>(0x708);
    loaded_ = true;
    if (sph_off == 0) {
        // no shader program header: a compute shader, code from the start of the blob (local size at ctl[0x748..0x750], inferred)
        sph_.stage = kStageCompute; code_at_ = 0;
        for (int i = 0; i < 3; i++) local_size_[i] = std::max<uint32_t>(rc<uint32_t>(0x748 + 4 * i), 1);
        out_.stage = NVN_SHADER_STAGE_COMPUTE;
    } else {
        uint32_t h[20]; std::memcpy(h, mem_ + src_.data + sph_off, sizeof h);
        sph_.type = h[0] & 31; sph_.stage = (h[0] >> 10) & 15;
        if (sph_.stage == 0) sph_.stage = kStageVertex;                                       // the hardware encoding of "vertex" in older headers
        if (sph_.stage != kStageVertex && sph_.stage != kStageFragment) fail("shader stage %u (only vertex, fragment and compute are implemented)", sph_.stage);
        for (int i = 0; i < 32; i++) sph_.imap[i] = uint8_t(h[6 + (i >> 2)] >> ((i & 3) * 8));
        sph_.omap_targets = h[18]; sph_.omap_sample_mask = h[19] & 1; sph_.omap_depth = (h[19] >> 1) & 1;
        if (sph_.stage == kStageFragment && sph_.omap_sample_mask) fail("fragment shader writes the sample mask");
        out_.stage = sph_.stage == kStageVertex ? NVN_SHADER_STAGE_VERTEX : NVN_SHADER_STAGE_FRAGMENT;
        code_at_ = sph_off + 0x50;
    }
    if (code_at_ >= const_off_) fail("shader constants (0x%x) start before the code (0x%x)", const_off_, code_at_);
    discover();
    resolve_stacks();
    analyse_values();
    // a TXQ that found no sampler of its own kind of use: drop its placeholder once a real use of the same handle exists
    for (size_t i = texs_.size(); i-- > 0;) {
        if (!texs_[i].weak) continue;
        for (size_t j = 0; j < texs_.size(); j++) if (j != i && !texs_[j].weak && texs_[j].idx == texs_[i].idx && texs_[j].samp == texs_[i].samp) { texs_.erase(texs_.begin() + long(i)); break; }
    }
    emit_program();
    out_.source = assemble();
}

} // namespace

bool disassemble_maxwell(const uint8_t* mem, const ShaderSource& src, std::string& out, std::string& error) {
    try {
        uint32_t magic; std::memcpy(&magic, mem + src.control, 4);
        if (magic != kCtlMagic) fail("control section has no GLSLC magic");
        uint32_t const_off, sph_off; std::memcpy(&const_off, mem + src.control + 0x700, 4); std::memcpy(&sph_off, mem + src.control + 0x708, 4);
        char b[160];
        uint32_t code_at = sph_off ? sph_off + 0x50 : 0;
        for (uint32_t pc = 0; code_at + pc + 8 <= const_off; pc += 8) {
            uint64_t w; std::memcpy(&w, mem + src.data + code_at + pc, 8);
            if ((pc >> 3) % 4 == 0) { std::snprintf(b, sizeof b, "%04x: sched %016" PRIx64 "\n", pc, w); out += b; continue; }
            const OpRow* op = decode(w);
            std::snprintf(b, sizeof b, "%04x: %016" PRIx64 "  %s\n", pc, w, op ? op->form : "???"); out += b;
        }
        return true;
    } catch (const Fail& f) { error = f.msg; return false; }
}

bool translate_maxwell(const uint8_t* mem, const ShaderSource& src, StageGlsl& out, std::string& error) {
    Translator t(mem, src, out);
    bool ok = true;
    try { t.run(); }
    catch (const Fail& f) { error = f.msg + " [shader hash " + t.hash_text() + "]"; ok = false; }
    if (const char* dir = std::getenv("NXRT_NVN_SHADER_DUMP")) t.dump(dir);
    return ok;
}

} // namespace nxrt::nvn
