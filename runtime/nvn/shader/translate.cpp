// Maxwell SASS -> GLSL 4.5. The subset implemented is the one the shipped shader corpus uses (straight-line vertex and fragment shaders: attribute
// loads/stores, interpolation, float ALU, MUFU, predicates, bindless-handle texture fetches, derivatives); anything else aborts naming the
// opcode form and a hash of the shader. See docs/NVN.md.
#include "translate.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <string_view>
#include <cstdio>
#include <cstring>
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

constexpr int RZ = 255;
constexpr uint32_t kCtlMagic = 0x98761234u;

struct Sph {
    uint32_t type = 0, stage = 0;
    uint8_t imap[32] = {};
    uint32_t omap_targets = 0; bool omap_sample_mask = false, omap_depth = false;
};

class Translator {
public:
    Translator(const uint8_t* mem, const ShaderSource& s, StageGlsl& out) : mem_(mem), src_(s), out_(out) {}
    void run();
    std::string hash_text() const { char b[32]; std::snprintf(b, sizeof b, "%016" PRIx64, hash_); return b; }

private:
    const uint8_t* mem_; ShaderSource src_; StageGlsl& out_;
    uint64_t hash_ = 0;
    Sph sph_;
    uint32_t const_off_ = 0;
    std::string body_;
    std::set<int> regs_, preds_, used_regions_;
    std::set<int> ins_, outs_, vs_ins_;        // generic attribute indices
    std::set<int> used_in_comps_;
    uint32_t ubo_words_[14] = {};
    bool uses_quad_ = false, uses_fragw_ = false, alpha_test_ = false, uses_layer_ = false;
    struct Sym { int tex = -1, samp = -1; };
    Sym sym_[256];
    struct Tex { int idx, samp; };
    std::vector<Tex> texs_;
    int indent_ = 1;

    template <class T> T rd(uint64_t off) const { T v; std::memcpy(&v, mem_ + src_.data + off, sizeof v); return v; }
    template <class T> T rc(uint64_t off) const { T v; std::memcpy(&v, mem_ + src_.control + off, sizeof v); return v; }

    void line(const std::string& s) { body_ += std::string(size_t(indent_) * 2, ' ') + s + "\n"; }
    static std::string fmt(const char* f, ...) NVN_TR_PRINTF_M;

    std::string R(int r) { if (r == RZ) return "0u"; regs_.insert(r); return "R" + std::to_string(r); }
    std::string Fl(int r) { if (r == RZ) return "0.0"; return "uintBitsToFloat(" + R(r) + ")"; }
    std::string P(int p, bool inv = false) { std::string s = p == 7 ? "true" : (preds_.insert(p), "P" + std::to_string(p)); return inv ? "!" + s : s; }
    // Divergence is emulated for forward-only SSY/SYNC regions: a thread that executes SYNC is "skipping" until the reconvergence address.
    struct Region { uint32_t target; int id; };
    std::vector<Region> regions_;
    int next_region_ = 0;
    std::string guard(uint64_t w) {
        int p = int(bits(w, 16, 3)); bool inv = bit(w, 19);
        std::string c;
        for (const Region& r : regions_) c += (c.empty() ? "" : " && ") + std::string("!skip") + std::to_string(r.id);
        if (p == 7 && inv) return "if (false) ";
        if (p != 7) c += (c.empty() ? "" : " && ") + P(p, inv);
        return c.empty() ? "" : "if (" + c + ") ";
    }
    void set_u(uint64_t w, int rd_, const std::string& e) { if (rd_ == RZ) return; sym_[rd_] = {}; line(guard(w) + R(rd_) + " = " + e + ";"); }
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
    std::string attr_in(uint32_t addr, bool ipa);
    void insn(uint64_t w, uint32_t pc);
    void emit_tex(uint64_t w);
    void emit_exit_outputs();
    std::string assemble();
};

std::string Translator::fmt(const char* f, ...) {
    char b[512]; va_list ap; va_start(ap, f); std::vsnprintf(b, sizeof b, f, ap); va_end(ap); return b;
}

void fail(const char* f, ...) {
    char b[512]; va_list ap; va_start(ap, f); std::vsnprintf(b, sizeof b, f, ap); va_end(ap);
    throw Fail{b};
}

const OpRow* decode(uint64_t w) {
    for (const OpRow& r : op_table()) if ((w & r.mask) == r.val) return &r;
    return nullptr;
}

// ---- attributes ------------------------------------------------------------------------------------------------------------------------------
std::string Translator::attr_in(uint32_t addr, bool ipa) {
    bool fs = sph_.stage == 5;
    if (addr >= 0x80 && addr < 0x280) {
        int n = int((addr - 0x80) >> 4), c = int((addr >> 2) & 3);
        ins_.insert(n); used_in_comps_.insert(n * 4 + c);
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

// ---- texture fetch -----------------------------------------------------------------------------------------------------------------------
void Translator::emit_tex(uint64_t w) {
    int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8)), rb = int(bits(w, 20, 8));
    uint32_t dim = bits(w, 28, 3), mask = bits(w, 31, 4), lod = bits(w, 37, 3);
    if (dim != 2) fail("TEX dimension %u (only 2D is implemented)", dim);
    if (bit(w, 50)) fail("TEX depth compare is not implemented");
    if (bit(w, 36)) fail("TEX with offsets is not implemented");
    const Sym& h = sym_[rb];
    if (rb == RZ || h.tex < 0) fail("TEX handle register R%d does not come from the c[2] texture-handle table", rb);
    int k = -1;
    for (size_t i = 0; i < texs_.size(); i++) if (texs_[i].idx == h.tex && texs_[i].samp == h.samp) k = int(i);
    if (k < 0) { texs_.push_back({h.tex, h.samp}); k = int(texs_.size()) - 1; }
    if (k >= 16) fail("more than 16 textures in one shader stage");
    int next_b = rb + 1;
    std::string coord = "vec2(" + Fl(ra) + ", " + Fl(ra == RZ ? RZ : ra + 1) + ")";
    std::string call;
    if (lod == 0) call = fmt("texture(tex%d, %s)", k, coord.c_str());
    else if (lod == 1) call = fmt("textureLod(tex%d, %s, 0.0)", k, coord.c_str());
    else if (lod == 3) call = fmt("textureLod(tex%d, %s, %s)", k, coord.c_str(), Fl(next_b).c_str());
    else if (lod == 2) call = fmt("texture(tex%d, %s, %s)", k, coord.c_str(), Fl(next_b).c_str());
    else fail("TEX lod mode %u is not implemented", lod);
    line(guard(w) + "{ vec4 t_ = " + call + ";");
    int dst = rd_;
    for (int c = 0; c < 4; c++) if ((mask >> c) & 1) { if (dst != RZ) { sym_[dst] = {}; line(guard(w) + R(dst) + " = floatBitsToUint(t_[" + std::to_string(c) + "]);"); } dst++; }
    line("}");
}

// ---- one instruction ---------------------------------------------------------------------------------------------------------------------
void Translator::insn(uint64_t w, uint32_t pc) {
    while (!regions_.empty() && regions_.back().target == pc) { line(fmt("skip%d = false;", regions_.back().id)); regions_.pop_back(); }
    const OpRow* op = decode(w);
    if (!op) fail("undecodable instruction 0x%016" PRIx64 " at 0x%x", w, pc);
    std::string_view name = op->name, form = op->form;
    char kind = form.back() == 'i' ? 'i' : (form.size() >= 2 && form.substr(form.size() - 2) == "Rc") ? 'c' : form.back();   // R, C, I, i (32i), c (Rc)
    int d = int(bits(w, 0, 8)), a = int(bits(w, 8, 8));
    auto dest_f = [&](const std::string& e) { set_f(w, d, e); };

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
            if (bank == 2 && word >= 8 && word < 0x100) {                      // texture handle table: byte 0x20 + 8 * binding
                if (((word - 8) & 1) == 0 && d != RZ) { set_u(w, d, ulit(0)); sym_[d] = {int((word - 8) / 2), -1}; if (bits(w, 16, 3) != 7) fail("predicated texture-handle load"); return; }
            }
            set_u(w, d, cbuf(bank, word));
        } else if (kind == 'R') set_u(w, d, R(int(bits(w, 20, 8))));
        else fail("MOV form %s", op->form);
    } else if (name == "Mov32i") {
        set_u(w, d, ulit(bits(w, 20, 32)));
    } else if (name == "Mufu") {
        static const char* fn[9] = {"cos(%s)", "sin(%s)", "exp2(%s)", "log2(%s)", "(1.0 / %s)", "inversesqrt(%s)", nullptr, nullptr, "sqrt(%s)"};
        uint32_t m = bits(w, 20, 4);
        if (m > 8 || !fn[m]) fail("MUFU operation %u", m);
        std::string s = absneg(Fl(a), bit(w, 46), bit(w, 48));
        char e[160]; std::snprintf(e, sizeof e, fn[m], s.c_str());
        dest_f(sat(e, bit(w, 50)));
    } else if (name == "Rro") {
        if (kind != 'R') fail("RRO form %s", op->form);
        dest_f(absneg(Fl(int(bits(w, 20, 8))), bit(w, 49), bit(w, 45)));        // range reduction is a no-op: MUFU.SIN/COS take radians here
    } else if (name == "Fmnmx") {
        std::string A = absneg(Fl(a), bit(w, 46), bit(w, 48)), B = absneg(srcb_f(w, kind), bit(w, 49), bit(w, 45));
        dest_f("(" + P(int(bits(w, 39, 3)), bit(w, 42)) + " ? min(" + A + ", " + B + ") : max(" + A + ", " + B + "))");
    } else if (name == "Fsetp") {
        std::string A = absneg(Fl(a), bit(w, 7), bit(w, 43)), B = absneg(srcb_f(w, kind), bit(w, 44), bit(w, 6));
        uint32_t comp = bits(w, 48, 4), bop = bits(w, 45, 2);
        if (bop > 2) fail("FSETP boolean op %u", bop);
        std::string nan = "(isnan(" + A + ") || isnan(" + B + "))", num = "(!isnan(" + A + ") && !isnan(" + B + "))", cmp;
        static const char* o[7] = {"false", "<", "==", "<=", ">", "!=", ">="};
        if (comp == 0) cmp = "false";
        else if (comp == 15) cmp = "true";
        else if (comp == 7) cmp = num;
        else if (comp == 8) cmp = nan;
        else if (comp <= 6) cmp = "(" + A + " " + o[comp] + " " + B + " && " + num + ")";
        else cmp = "(" + A + " " + o[comp - 8] + " " + B + " || " + nan + ")";
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        const char* bo = bop == 0 ? "&&" : bop == 1 ? "||" : "!=";
        int p1 = int(bits(w, 3, 3)), p2 = int(bits(w, 0, 3));
        line(guard(w) + "{ bool c_ = " + cmp + ";");
        if (p1 != 7) { preds_.insert(p1); line("  P" + std::to_string(p1) + " = (c_ " + bo + " " + q + ");"); }
        if (p2 != 7) { preds_.insert(p2); line("  P" + std::to_string(p2) + " = (!c_ " + bo + " " + q + ");"); }
        line("}");
    } else if (name == "Sel") {
        std::string B = srcb_u(w, kind);
        set_u(w, d, "(" + P(int(bits(w, 39, 3)), bit(w, 42)) + " ? " + R(a) + " : " + B + ")");
    } else if (name == "Lop") {
        if (kind == 'i') fail("LOP32I is not implemented");
        if (bit(w, 43) || bit(w, 47) || bits(w, 48, 3) != 7) fail("LOP with X/CC/predicate output is not implemented");
        uint32_t lop = bits(w, 41, 2);
        std::string A = R(a), B;
        if (bit(w, 39)) A = "(~" + A + ")";
        if (a == RZ) A = bit(w, 39) ? "0xffffffffu" : "0u";
        // texture handle: Rd = Ra | c[2][sampler table word]
        if (kind == 'C' && lop == 1 && bits(w, 34, 5) == 2 && a != RZ && sym_[a].tex >= 0 && sym_[a].samp < 0 && bits(w, 20, 14) >= 0x108 && !bit(w, 39) && !bit(w, 40)) {
            uint32_t word = bits(w, 20, 14);
            if (((word - 0x108) & 1) == 0 && word < 0x200) {
                Sym s = sym_[a]; s.samp = int((word - 0x108) / 2);
                if (bits(w, 16, 3) != 7) fail("predicated texture-handle combine");
                set_u(w, d, ulit(0)); sym_[d] = s; return;
            }
        }
        B = srcb_u(w, kind);
        if (bit(w, 40)) B = "(~" + B + ")";
        static const char* ops[4] = {"&", "|", "^", ""};
        set_u(w, d, lop == 3 ? B : "(" + A + " " + ops[lop] + " " + B + ")");
    } else if (name == "F2f") {
        if (kind != 'R') fail("F2F form %s", op->form);
        if (bits(w, 8, 2) != 2 || bits(w, 10, 2) != 2) fail("F2F between formats other than F32");
        uint32_t rm = (bits(w, 42, 1) << 2) | bits(w, 39, 2);
        std::string s = absneg(Fl(int(bits(w, 20, 8))), bit(w, 49), bit(w, 45));
        const char* f = rm == 4 ? "roundEven(%s)" : rm == 5 ? "floor(%s)" : rm == 6 ? "ceil(%s)" : rm == 7 ? "trunc(%s)" : "%s";
        char e[160]; std::snprintf(e, sizeof e, f, s.c_str());
        dest_f(sat(e, bit(w, 50)));
    } else if (name == "S2r") {
        uint32_t sr = bits(w, 20, 8);
        if (sr == 18) set_f(w, d, "1.0");                                              // SR_Y_DIRECTION
        else fail("S2R of special register %u", sr);
    } else if (name == "Shfl") {
        uint32_t mode = bits(w, 30, 2);
        if (mode != 3 || !bit(w, 28)) fail("SHFL other than butterfly with an immediate lane mask");
        uint32_t m = bits(w, 20, 5);
        uses_quad_ = true;
        if (m != 1 && m != 2) fail("SHFL.BFLY lane mask %u (only quad neighbours 1 and 2 are implemented)", m);
        if (sph_.stage != 5) fail("SHFL outside a fragment shader");
        std::string v = Fl(a);
        std::string e = m == 1 ? "(" + v + " + dFdxFine(" + v + ") * (((quad_lane() & 1u) == 0u) ? 1.0 : -1.0))"
                               : "(" + v + " + dFdyFine(" + v + ") * (((quad_lane() & 2u) == 0u) ? 1.0 : -1.0))";
        set_f(w, d, e);
        int pd = int(bits(w, 48, 3)); if (pd != 7) set_p(w, pd, "true");
    } else if (name == "Fswzadd") {
        uses_quad_ = true;
        if (sph_.stage != 5) fail("FSWZADD outside a fragment shader");
        set_f(w, d, fmt("swz_add(%s, %s, %u)", Fl(a).c_str(), Fl(int(bits(w, 20, 8))).c_str(), bits(w, 28, 8)));
    } else if (name == "Ipa") {
        if (sph_.stage != 5) fail("IPA outside a fragment shader");
        if (bit(w, 38)) fail("indexed IPA");
        std::string e = attr_in(bits(w, 28, 10), true);
        uint32_t m = bits(w, 54, 2);
        if (m == 1) e = "(" + e + " * " + Fl(int(bits(w, 20, 8))) + ")";
        dest_f(sat(e, bit(w, 51)));
    } else if (name == "Ald") {
        if (sph_.stage != 1) fail("ALD outside a vertex shader");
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
        if (sph_.stage != 1) fail("AST outside a vertex shader");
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
    } else if (name == "TexB") {
        emit_tex(w);
    } else if (name == "TxqB") {   // texture query (bindless handle in c[2]): dimensions at a mip level
        int rd_ = int(bits(w, 0, 8)), ra = int(bits(w, 8, 8)), rb = int(bits(w, 20, 8));
        uint32_t mode = bits(w, 22, 6), mask = bits(w, 31, 4);
        if (mode != 1) fail("TXQ query mode %u (only dimensions are implemented)", mode);
        const Sym& h = sym_[rb];
        if (rb == RZ || h.tex < 0) fail("TXQ handle register R%d does not come from the c[2] texture-handle table", rb);
        int k = -1;
        for (size_t i = 0; i < texs_.size(); i++) if (texs_[i].idx == h.tex && texs_[i].samp == h.samp) k = int(i);
        if (k < 0) { texs_.push_back({h.tex, h.samp}); k = int(texs_.size()) - 1; }
        if (k >= 16) fail("more than 16 textures in one shader stage");
        const char* comp[4] = {"uint(sz_.x)", "uint(sz_.y)", "1u", "uint(textureQueryLevels(tex%d))"};
        line(guard(w) + fmt("{ ivec2 sz_ = textureSize(tex%d, int(", k) + R(ra) + "));");
        int dst = rd_;
        for (int c = 0; c < 4; c++) if ((mask >> c) & 1) {
            if (dst != RZ) { sym_[dst] = {}; line(guard(w) + R(dst) + " = " + (c == 3 ? fmt(comp[3], k) : std::string(comp[c])) + ";"); }
            dst++;
        }
        line("}");
    } else if (name == "Kil") {
        line(guard(w) + "discard;");
    } else if (name == "Exit") {
        if (bits(w, 0, 5) != 0xF) fail("EXIT with a condition code");
        std::string g = guard(w);
        line(g + "{"); indent_++; emit_exit_outputs(); line("return;"); indent_--; line("}");
    } else if (name == "Ssy") {
        int32_t off = int32_t(bits(w, 20, 24) << 8) >> 8;
        uint32_t target = uint32_t(int64_t(pc) + 8 + off);
        if (target <= pc) fail("backward SSY target");
        regions_.push_back({target, next_region_}); used_regions_.insert(next_region_); next_region_++;
    } else if (name == "Sync") {
        if (regions_.empty()) fail("SYNC without an enclosing SSY");
        if (bits(w, 0, 5) != 0xF) fail("SYNC with a condition code");
        int p = int(bits(w, 16, 3)); bool inv = bit(w, 19);
        std::string cond = p == 7 ? (inv ? "false" : "true") : P(p, inv);
        std::string other;
        for (size_t i = 0; i + 1 < regions_.size(); i++) other += (other.empty() ? "" : " && ") + std::string("!skip") + std::to_string(regions_[i].id);
        line(fmt("if (%s%s) skip%d = true;", other.empty() ? "" : (other + " && ").c_str(), cond.c_str(), regions_.back().id));
    } else if (name == "Psetp") {
        auto pr = [&](int lo, int invbit) { return P(int(bits(w, lo, 3)), bit(w, invbit)); };
        auto bop = [&](uint32_t op_, const std::string& x, const std::string& y) { return op_ == 0 ? "(" + x + " && " + y + ")" : op_ == 1 ? "(" + x + " || " + y + ")" : "(" + x + " != " + y + ")"; };
        uint32_t ab = bits(w, 24, 2), cc = bits(w, 45, 2);
        if (ab > 2 || cc > 2) fail("PSETP boolean op");
        std::string q = P(int(bits(w, 39, 3)), bit(w, 42));
        std::string a_ = pr(12, 15), b_ = pr(29, 32), p0 = bop(ab, a_, b_);
        int d0 = int(bits(w, 3, 3)), d1 = int(bits(w, 0, 3));
        line(guard(w) + "{ bool x_ = " + p0 + ";");
        if (d0 != 7) { preds_.insert(d0); line("  P" + std::to_string(d0) + " = " + bop(cc, "x_", q) + ";"); }
        if (d1 != 7) { preds_.insert(d1); line("  P" + std::to_string(d1) + " = " + bop(cc, "!x_", q) + ";"); }
        line("}");
    } else if (name == "Depbar" || name == "Nop") {
    } else {
        fail("opcode %s (%s) is not implemented", op->name, op->form);
    }
}

void Translator::emit_exit_outputs() {
    if (sph_.stage != 5) return;
    uint32_t omap = sph_.omap_targets;
    if (omap & 8) { alpha_test_ = true; line("if (!alpha_pass(" + Fl(3) + ")) discard;"); }          // fixed-function alpha test on target 0, as the hardware does after the shader
    int base = 0;
    for (int t = 0; t < 8; t++) {
        for (int c = 0; c < 4; c++) if ((omap >> (t * 4 + c)) & 1) line(fmt("fo_%d[%d] = ", t, c) + Fl(base + c) + ";");
        if ((omap >> (t * 4)) & 0xF) base += 4;
    }
    if (sph_.omap_depth) line("gl_FragDepth = " + Fl(pop64(omap) + 1) + ";");        // two registers after the last colour output
}

std::string Translator::assemble() {
    std::string s = "#version 450\n";
    if (uses_layer_) s += "#extension GL_ARB_shader_viewport_layer_array : require\n";
    bool fs = sph_.stage == 5;
    if (!fs) {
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
        s += fmt("layout(std140, binding = %d) uniform CB%d { uvec4 v[%u]; } cb%d;\n", int(sph_.stage == 5 ? 16 : 0) + i, i, v4, i);
    }
    for (size_t k = 0; k < texs_.size(); k++) s += fmt("layout(binding = %d) uniform sampler2D tex%zu;\n", int(fs ? 16 : 0) + int(k), k);
    if (alpha_test_) {
        out_.alpha_test = true;
        s += fmt("layout(std140, binding = %u) uniform NvnDriver { vec4 alpha_ref; uvec4 alpha_func; } drv;\n", kDriverUboBinding);
        s += "bool alpha_pass(float a) {\n  switch (drv.alpha_func.x) {\n    case 1u: return false;\n    case 2u: return a < drv.alpha_ref.x;\n    case 3u: return a == drv.alpha_ref.x;\n"
             "    case 4u: return a <= drv.alpha_ref.x;\n    case 5u: return a > drv.alpha_ref.x;\n    case 6u: return a != drv.alpha_ref.x;\n    case 7u: return a >= drv.alpha_ref.x;\n    default: return true;\n  }\n}\n";
    }
    for (int r : regs_) s += fmt("uint R%d;\n", r);
    for (int p : preds_) s += fmt("bool P%d;\n", p);
    for (int r : used_regions_) s += fmt("bool skip%d;\n", r);
    if (uses_quad_) {
        s += "uint quad_lane() { return (uint(gl_FragCoord.x) & 1u) | ((uint(gl_FragCoord.y) & 1u) << 1); }\n"
             "float swz_add(float x, float y, uint mask) {\n"
             "  uint idx = (mask >> (quad_lane() * 2u)) & 3u;\n"
             "  const float xl[4] = float[4](1.0, -1.0, 1.0, 0.0); const float yl[4] = float[4](1.0, 1.0, -1.0, 1.0);\n"
             "  return x * xl[idx] + y * yl[idx];\n}\n";
    }
    s += "void main() {\n";
    if (!fs) s += "  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n";
    for (int r : regs_) s += fmt("  R%d = 0u;\n", r);
    for (int p : preds_) s += fmt("  P%d = false;\n", p);
    for (int r : used_regions_) s += fmt("  skip%d = false;\n", r);
    s += body_;
    s += "}\n";
    return s;
}

void Translator::run() {
    if (rc<uint32_t>(0) != kCtlMagic) fail("control section at 0x%llx has no GLSLC magic (0x%08x)", (unsigned long long)src_.control, rc<uint32_t>(0));
    const_off_ = rc<uint32_t>(0x700);
    uint32_t sph_off = rc<uint32_t>(0x708);
    uint32_t h[20]; std::memcpy(h, mem_ + src_.data + sph_off, sizeof h);
    sph_.type = h[0] & 31; sph_.stage = (h[0] >> 10) & 15;
    if (sph_.stage == 0) sph_.stage = 1;                                       // the hardware encoding of "vertex" in older headers
    if (sph_.stage != 1 && sph_.stage != 5) fail("shader stage %u (only vertex and fragment are implemented)", sph_.stage);
    for (int i = 0; i < 32; i++) sph_.imap[i] = uint8_t(h[6 + (i >> 2)] >> ((i & 3) * 8));
    sph_.omap_targets = h[18]; sph_.omap_sample_mask = h[19] & 1; sph_.omap_depth = (h[19] >> 1) & 1;
    if (sph_.stage == 5 && sph_.omap_sample_mask) fail("fragment shader writes the sample mask");
    out_.stage = sph_.stage == 1 ? NVN_SHADER_STAGE_VERTEX : NVN_SHADER_STAGE_FRAGMENT;
    uint64_t code = src_.data + sph_off + 0x50;
    // straight-line decode up to (and including) the final unconditional EXIT
    hash_ = 1469598103934665603ull;
    bool done = false;
    for (uint32_t pc = 0; pc < 0x20000 && !done; pc += 8) {
        uint64_t w; std::memcpy(&w, mem_ + code + pc, 8);
        for (int i = 0; i < 8; i++) { hash_ ^= uint8_t(w >> (8 * i)); hash_ *= 1099511628211ull; }
        if ((pc >> 3) % 4 == 0) continue;           // scheduling control word
        insn(w, pc);
        const OpRow* op = decode(w);
        if (op && std::string_view(op->name) == "Exit" && bits(w, 16, 3) == 7 && !bit(w, 19) && regions_.empty()) done = true;
    }
    if (!done) fail("no unconditional EXIT within 128 KiB of code");
    out_.source = assemble();
    // The driver's c[2] table holds 41 combined-texture slots before the separate-texture slots (observed in every shipped shader: the first separate
    // texture is read at byte 0x20 + 8*41, the first separate sampler at 0x420 + 8*41); bindings from nvnCommandBufferBindSeparate* start there.
    constexpr int kSeparateBase = 41;
    auto sep = [](int i) { return uint32_t(i >= kSeparateBase ? i - kSeparateBase : i); };
    for (const Tex& t : texs_) out_.textures.push_back({sep(t.idx), t.samp < 0 ? 0xFFFFFFFFu : sep(t.samp)});
}

} // namespace

bool translate_maxwell(const uint8_t* mem, const ShaderSource& src, StageGlsl& out, std::string& error) {
    Translator t(mem, src, out);
    try { t.run(); return true; }
    catch (const Fail& f) { error = f.msg + " [shader hash " + t.hash_text() + "]"; return false; }
}

} // namespace nxrt::nvn
