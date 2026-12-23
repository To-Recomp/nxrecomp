#include "codegen.hpp"
#include "nxrt/a64.hpp"
#include "nxrt/portable.hpp"
#include <algorithm>
#include <cstdarg>
#include <cstdio>

using a64::Insn;
using a64::Op;

namespace nxg {
namespace {

std::string F(const char* fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n >= int(sizeof buf)) { std::string s(size_t(n) + 1, '\0'); va_start(ap, fmt); std::vsnprintf(s.data(), s.size(), fmt, ap); va_end(ap); s.resize(size_t(n)); return s; }
    return std::string(buf, size_t(n));
}
std::string H(uint64_t v) { return F("0x%llxull", (unsigned long long)v); }

const char* TY(bool sf) { return sf ? "uint64_t" : "uint32_t"; }

// read general register (zero register for 31 unless sp)
std::string X(unsigned n, bool sf, bool sp = false) {
    if (n == 31) {
        if (sp) return sf ? "c.sp" : "uint32_t(c.sp)";
        return sf ? "uint64_t(0)" : "uint32_t(0)";
    }
    return sf ? F("c.x[%u]", n) : F("uint32_t(c.x[%u])", n);
}
std::string W(unsigned n, bool sf, const std::string& e, bool sp = false) {
    std::string v = sf ? F("uint64_t(%s)", e.c_str()) : F("uint64_t(uint32_t(%s))", e.c_str());
    if (n == 31) return sp ? F("c.sp = %s;", v.c_str()) : F("(void)(%s);", e.c_str());
    return F("c.x[%u] = %s;", n, v.c_str());
}
std::string COND(unsigned cond) {
    static const char* t[16] = {"c.z", "!c.z", "c.c", "!c.c", "c.n", "!c.n", "c.vf", "!c.vf", "(c.c && !c.z)", "(!c.c || c.z)",
        "(c.n == c.vf)", "(c.n != c.vf)", "(!c.z && c.n == c.vf)", "(c.z || c.n != c.vf)", "true", "true"};
    return t[cond & 15];
}
const char* UT(unsigned lg) { static const char* t[] = {"uint8_t", "uint16_t", "uint32_t", "uint64_t"}; return t[lg]; }
const char* ST(unsigned lg) { static const char* t[] = {"int8_t", "int16_t", "int32_t", "int64_t"}; return t[lg]; }

// DecodeBitMasks for bitfield moves (immediate = false)
void bf_masks(unsigned sf, unsigned immr, unsigned imms, uint64_t& wmask, uint64_t& tmask) {
    unsigned N = sf;
    unsigned x = (N << 6) | ((~imms) & 0x3F);
    unsigned len = 31 - nxrt::clz32(x);
    unsigned esize = 1u << len, levels = esize - 1;
    unsigned S = imms & levels, R = immr & levels;
    unsigned diff = (S - R) & levels;
    uint64_t emask = esize == 64 ? ~0ull : ((1ull << esize) - 1);
    auto ones = [&](unsigned n) { return n >= 64 ? ~0ull : ((1ull << n) - 1); };
    uint64_t welem = ones(S + 1);
    uint64_t rot = R ? (((welem >> R) | (welem << (esize - R))) & emask) : welem;
    uint64_t telem = ones(diff + 1);
    uint64_t w = 0, t = 0;
    unsigned ds = sf ? 64 : 32;
    for (unsigned p = 0; p < ds; p += esize) { w |= rot << p; t |= telem << p; }
    wmask = w; tmask = t;
}

struct Gen {
    const FnEnv& env;
    std::string out;
    bool single = false;                 // single-instruction test function
    bool after_mov_sp = false;           // the previous instruction is `mov sp, xN`: a context restore (see Op::RET)
    std::set<uint64_t> labels;

    bool in_fn(uint64_t a) const { if (single) return false; return std::binary_search(env.pcs->begin(), env.pcs->end(), a); }

    void line(const std::string& s) { out += "    "; out += s; out += '\n'; }

    // statement(s) transferring control to `t` and leaving the function
    std::string jump(uint64_t t) {
        if (in_fn(t)) return F("goto L_%llx;", (unsigned long long)t);
        return call_stmt(t) + " return;";
    }
    std::string call_stmt(uint64_t t) {
        if (env.is_entry && env.is_entry(t)) {
            if (env.called) env.called->insert(t);
            return F("%s(c);", fn_name(t).c_str());
        }
        return F("nxrt_dispatch(c, %s);", H(t).c_str());
    }
    void need_label(uint64_t t) { if (in_fn(t)) labels.insert(t); }

    void fallthrough(uint64_t next) {
        if (in_fn(next)) return;     // emitted right after: sorted & adjacent
        line(call_stmt(next) + " return;");
    }

    void emit(const Insn& i);
    void emit_ldst(const Insn& i);
    void emit_fp(const Insn& i);
    void emit_simd(const Insn& i);
};

void Gen::emit(const Insn& i) {
    const bool sf = i.sf;
    const char* T = TY(sf);
    uint64_t next = i.pc + 4;
    switch (i.op) {
    case Op::Undef:
        line(F("nxrt_undefined(c, 0x%08xu, %s);", i.word, H(i.pc).c_str()));
        return;
    case Op::B: line(jump(uint64_t(i.imm))); return;
    case Op::BL:
        line(F("c.x[30] = %s;", H(next).c_str()));
        line(call_stmt(uint64_t(i.imm)));
        if (env.is_noreturn && env.is_noreturn(uint64_t(i.imm))) { line("return;"); return; }
        {   // inline data after the call: the callee returns to its caller's caller (it consumed lr and restored it)
            uint32_t nw;
            if (!single && env.fetch(next, nw) && a64::decode(nw, next).op == Op::Undef) { line("return;"); return; }
        }
        fallthrough(next);
        return;
    case Op::BLR: {
        line(F("{ uint64_t t = %s; c.x[30] = %s; nxrt_dispatch(c, t); }", X(i.rn, true).c_str(), H(next).c_str()));
        fallthrough(next);
        return;
    }
    case Op::BR: {
        auto it = env.tables->find(i.pc);
        if (it != env.tables->end()) {
            std::string s = F("switch (c.x[%u]) {", i.rn);
            std::set<uint64_t> seen;
            for (uint64_t t : it->second) {
                if (!seen.insert(t).second) continue;
                s += F(" case %s: %s", H(t).c_str(), jump(t).c_str());
            }
            s += F(" default: nxrt_dispatch(c, c.x[%u]); return; }", i.rn);
            line(s);
        } else if (i.rn == 30 && !single) {
            line("return;");
        } else {
            line(F("nxrt_dispatch(c, %s); return;", X(i.rn, true).c_str()));
        }
        return;
    }
    case Op::RET:
        // `mov sp, xN ; ret` is how the unwinder's register restore (libunwind jumpto, uw_install_context, longjmp) ends: x30 holds the address to continue
        // at, usually a C++ landing pad, not the caller. Go through the dispatcher (which throws nxrt::LandingPad for a non-entry address).
        if (i.rn == 30 && !single && !after_mov_sp) line("return;");
        else line(F("nxrt_dispatch(c, %s); return;", X(i.rn, true).c_str()));
        return;
    case Op::BCond:
        if (i.cond >= 14) { line(jump(uint64_t(i.imm))); return; }
        line(F("if (%s) { %s }", COND(i.cond).c_str(), jump(uint64_t(i.imm)).c_str()));
        fallthrough(next);
        return;
    case Op::CBZ:
        line(F("if (%s %s 0) { %s }", X(i.rd, sf).c_str(), i.sub ? "!=" : "==", jump(uint64_t(i.imm)).c_str()));
        fallthrough(next);
        return;
    case Op::TBZ:
        line(F("if (%s((%s >> %u) & 1)) { %s }", i.sub ? "" : "!", X(i.rd, true).c_str(), i.amt, jump(uint64_t(i.imm)).c_str()));
        fallthrough(next);
        return;
    case Op::Svc: line(F("nxrt_svc(c, %lld);", (long long)i.imm)); break;
    case Op::Brk: line(F("nxrt_brk(c, %lld);", (long long)i.imm)); return;
    case Op::Hint: if (i.sub == 1 || i.sub == 2 || i.sub == 3) line("cpu_relax();"); break;
    case Op::Barrier: line(i.sub == 2 ? "fence_isb();" : "fence_full();"); break;
    case Op::Clrex: line("c.excl_size = 0;"); break;
    case Op::Sys:
        if (i.imm == 0x1BA1) line(F("dc_zva(c, %s);", X(i.rd, true).c_str()));
        break;   // other cache maintenance: no-op on the host
    case Op::MsrImm: line(F("nxrt_undefined(c, 0x%08xu, %s);", i.word, H(i.pc).c_str())); return;
    case Op::Mrs: {
        const char* e = nullptr;
        switch (i.imm) {
        case 0xDA10: e = "nzcv_get(c)"; break;
        case 0xDA20: e = "uint64_t(c.fpcr)"; break;
        case 0xDA21: e = "uint64_t(c.fpsr)"; break;
        case 0xDE82: e = "c.tpidr_el0"; break;
        case 0xDE83: e = "c.tpidrro_el0"; break;
        case 0xDF00: e = "c.cntfrq_el0"; break;
        case 0xD801: e = "uint64_t(0x8444c004)"; break;
        case 0xD807: e = "uint64_t(4)"; break;
        }
        std::string v = e ? std::string(e) : F("nxrt_sysreg_read(c, 0x%llxu)", (unsigned long long)i.imm);
        line(W(i.rd, true, v));
        break;
    }
    case Op::Msr: {
        std::string v = X(i.rd, true);
        switch (i.imm) {
        case 0xDA10: line(F("nzcv_set(c, %s);", v.c_str())); break;
        case 0xDA20: line(F("fpcr_write(c, uint32_t(%s));", v.c_str())); break;
        case 0xDA21: line(F("c.fpsr = uint32_t(%s);", v.c_str())); break;
        case 0xDE82: line(F("c.tpidr_el0 = %s;", v.c_str())); break;
        default: line(F("nxrt_sysreg_write(c, 0x%llxu, %s);", (unsigned long long)i.imm, v.c_str()));
        }
        break;
    }
    case Op::Adr: line(W(i.rd, true, H(uint64_t(i.imm)))); break;
    case Op::AddSubImm: {
        std::string a = X(i.rn, sf, true), b = F("%s(%s)", T, H(uint64_t(i.imm)).c_str());
        std::string e;
        if (i.s) e = F("%s_flags<%s>(c, %s, %s%s)", i.sub ? "sub" : "add", T, a.c_str(), b.c_str(), i.sub ? "" : ", 0");
        else e = F("%s(%s %c %s)", T, a.c_str(), i.sub ? '-' : '+', b.c_str());
        line(W(i.rd, sf, e, i.rd_sp));
        break;
    }
    case Op::AddSubShift:
    case Op::AddSubExt: {
        std::string a = X(i.rn, sf, i.op == Op::AddSubExt), b;
        if (i.op == Op::AddSubShift) {
            b = X(i.rm, sf);
            if (i.amt || i.shtype) b = F("shift_val<%s>(%s, %u, %u)", T, b.c_str(), i.shtype, i.amt);
        } else {
            b = F("%s(extend_val(%s, %u, %u))", T, X(i.rm, true).c_str(), i.ext, i.amt);
        }
        std::string e;
        if (i.s) e = F("%s_flags<%s>(c, %s, %s%s)", i.sub ? "sub" : "add", T, a.c_str(), b.c_str(), i.sub ? "" : ", 0");
        else e = F("%s(%s %c %s)", T, a.c_str(), i.sub ? '-' : '+', b.c_str());
        line(W(i.rd, sf, e, i.op == Op::AddSubExt && i.rd_sp));
        break;
    }
    case Op::AddSubCarry: {
        std::string a = X(i.rn, sf), b = X(i.rm, sf);
        if (i.sub) b = F("%s(~%s)", T, b.c_str());
        std::string e = i.s ? F("add_flags<%s>(c, %s, %s, %s(c.c))", T, a.c_str(), b.c_str(), T)
                            : F("%s(%s + %s + c.c)", T, a.c_str(), b.c_str());
        line(W(i.rd, sf, e));
        break;
    }
    case Op::LogicImm:
    case Op::LogicShift: {
        std::string a = X(i.rn, sf), b;
        if (i.op == Op::LogicImm) b = F("%s(%s)", T, H(sf ? uint64_t(i.imm) : uint32_t(i.imm)).c_str());
        else {
            b = X(i.rm, sf);
            if (i.amt || i.shtype) b = F("shift_val<%s>(%s, %u, %u)", T, b.c_str(), i.shtype, i.amt);
            if (i.inv) b = F("%s(~%s)", T, b.c_str());
        }
        const char* o = i.sub == 0 || i.sub == 3 ? "&" : i.sub == 1 ? "|" : "^";
        if (i.sub == 3) {
            line(F("{ %s r = %s(%s & %s); logic_flags<%s>(c, r); %s }", T, T, a.c_str(), b.c_str(), T, W(i.rd, sf, "r").c_str()));
        } else {
            line(W(i.rd, sf, F("%s(%s %s %s)", T, a.c_str(), o, b.c_str()), i.op == Op::LogicImm));
        }
        break;
    }
    case Op::MovWide: {
        uint64_t v = uint64_t(i.imm) << i.amt;
        if (i.sub == 2) line(W(i.rd, sf, H(v)));
        else if (i.sub == 0) line(W(i.rd, sf, F("~%s", H(v).c_str())));
        else line(W(i.rd, sf, F("(%s & ~%s) | %s", X(i.rd, sf).c_str(), H(0xFFFFull << i.amt).c_str(), H(v).c_str())));
        break;
    }
    case Op::Bitfield: {
        uint64_t wm, tm;
        bf_masks(sf, i.amt, unsigned(i.imm), wm, tm);
        if (!sf) { wm &= 0xFFFFFFFFull; tm &= 0xFFFFFFFFull; }
        int kind = i.sub == 0 ? 0 : i.sub == 1 ? 1 : 2;
        line(W(i.rd, sf, F("bfm_op<%s>(%s, %s, %u, %s(%s), %s(%s), %u, %d)", T, X(i.rd, sf).c_str(), X(i.rn, sf).c_str(), i.amt, T, H(wm).c_str(), T, H(tm).c_str(), unsigned(i.imm), kind)));
        break;
    }
    case Op::Extr: {
        unsigned bits = sf ? 64 : 32;
        std::string e = i.amt == 0 ? X(i.rm, sf)
            : F("%s((%s >> %u) | (%s << %u))", T, X(i.rm, sf).c_str(), i.amt, X(i.rn, sf).c_str(), bits - i.amt);
        line(W(i.rd, sf, e));
        break;
    }
    case Op::ShiftVar:
        line(W(i.rd, sf, F("shift_val<%s>(%s, %u, unsigned(%s))", T, X(i.rn, sf).c_str(), i.sub, X(i.rm, sf).c_str())));
        break;
    case Op::CondSel: {
        std::string b = X(i.rm, sf);
        const char* ops[] = {"", "+ 1", "~", "-"};
        std::string alt = i.sub == 0 ? b : i.sub == 1 ? F("%s(%s + 1)", T, b.c_str()) : i.sub == 2 ? F("%s(~%s)", T, b.c_str()) : F("%s(0 - %s)", T, b.c_str());
        (void)ops;
        line(W(i.rd, sf, F("(%s) ? %s : %s", COND(i.cond).c_str(), X(i.rn, sf).c_str(), alt.c_str())));
        break;
    }
    case Op::CondCmp: {
        std::string a = X(i.rn, sf), b = i.imm_form ? F("%s(%u)", T, i.amt) : X(i.rm, sf);
        std::string cmp = i.sub ? F("(void)sub_flags<%s>(c, %s, %s);", T, a.c_str(), b.c_str()) : F("(void)add_flags<%s>(c, %s, %s, 0);", T, a.c_str(), b.c_str());
        line(F("if (%s) { %s } else nzcv_set(c, %lluull);", COND(i.cond).c_str(), cmp.c_str(), (unsigned long long)i.imm << 28));
        break;
    }
    case Op::Dp1: {
        std::string a = X(i.rn, sf), e;
        switch (i.sub) {
        case 0: e = F("rbit<%s>(%s)", T, a.c_str()); break;
        case 1: e = sf ? F("rev16_64(%s)", a.c_str()) : F("rev16_32(%s)", a.c_str()); break;
        case 2: e = F("rev32_64(%s)", a.c_str()); break;
        case 3: e = sf ? F("bswap64(%s)", a.c_str()) : F("bswap32(%s)", a.c_str()); break;
        case 4: e = F("clz<%s>(%s)", T, a.c_str()); break;
        default: e = F("cls<%s>(%s)", T, a.c_str()); break;
        }
        line(W(i.rd, sf, e));
        break;
    }
    case Op::Dp2:
        line(W(i.rd, sf, F("%s<%s>(%s, %s)", i.sub ? "sdiv" : "udiv", T, X(i.rn, sf).c_str(), X(i.rm, sf).c_str())));
        break;
    case Op::Crc32:
        line(W(i.rd, false, F("crc32_update(%s, %s, %u, %s)", X(i.rn, false).c_str(), X(i.rm, i.sub == 3).c_str(), 1u << i.sub, i.opc ? "true" : "false")));
        break;
    case Op::Dp3: {
        std::string n = X(i.rn, sf), m = X(i.rm, sf), a = X(i.ra, sf), e;
        switch (i.sub) {
        case 0: e = F("%s(%s + %s * %s)", T, a.c_str(), n.c_str(), m.c_str()); break;
        case 1: e = F("%s(%s - %s * %s)", T, a.c_str(), n.c_str(), m.c_str()); break;
        case 2: e = F("%s + uint64_t(int64_t(int32_t(%s)) * int64_t(int32_t(%s)))", X(i.ra, true).c_str(), X(i.rn, false).c_str(), X(i.rm, false).c_str()); break;
        case 3: e = F("%s - uint64_t(int64_t(int32_t(%s)) * int64_t(int32_t(%s)))", X(i.ra, true).c_str(), X(i.rn, false).c_str(), X(i.rm, false).c_str()); break;
        case 4: e = F("smulh(int64_t(%s), int64_t(%s))", n.c_str(), m.c_str()); break;
        case 5: e = F("%s + uint64_t(%s) * uint64_t(%s)", X(i.ra, true).c_str(), X(i.rn, false).c_str(), X(i.rm, false).c_str()); break;
        case 6: e = F("%s - uint64_t(%s) * uint64_t(%s)", X(i.ra, true).c_str(), X(i.rn, false).c_str(), X(i.rm, false).c_str()); break;
        default: e = F("umulh(%s, %s)", n.c_str(), m.c_str()); break;
        }
        line(W(i.rd, sf, e));
        break;
    }
    case Op::LdStImm: case Op::LdStReg: case Op::LdStPair: case Op::LdLit: case Op::LdStExcl:
    case Op::Cas: case Op::Atomic: case Op::Prefetch: case Op::VLdStMulti: case Op::VLdStSingle:
        emit_ldst(i);
        break;
    case Op::FpMovImm: case Op::FpMov: case Op::Fp1: case Op::FpCvtPrec: case Op::FpRint: case Op::Fp2: case Op::Fp3:
    case Op::FpCmp: case Op::FpCCmp: case Op::FpCSel: case Op::FpToInt: case Op::IntToFp: case Op::FmovGp:
        emit_fp(i);
        break;
    default:
        emit_simd(i);
        break;
    }
    // fall through to the next instruction
    fallthrough(next);
}

void Gen::emit_ldst(const Insn& i) {
    auto base = [&]() { return X(i.rn, true, true); };
    auto wb = [&](const std::string& val) { return i.rn == 31 ? F("c.sp = %s;", val.c_str()) : F("c.x[%u] = %s;", i.rn, val.c_str()); };
    switch (i.op) {
    case Op::Prefetch: return;
    case Op::LdStImm: case Op::LdStReg: {
        std::string a;
        std::string pre;
        if (i.op == Op::LdStReg) {
            a = F("%s + extend_val(%s, %u, %u)", base().c_str(), X(i.rm, true).c_str(), i.ext, i.amt);
        } else if (i.mode == 1) a = base();
        else a = F("%s + %s", base().c_str(), H(uint64_t(i.imm)).c_str());
        std::string s = "{ uint64_t a = " + a + "; ";
        std::string post;
        if (i.mode == 2) post = wb("a");
        if (i.mode == 1) post = wb(F("a + %s", H(uint64_t(i.imm)).c_str()));
        if (i.vec) {
            if (i.load) s += F("ldv(c, a, %u, c.v[%u]); ", i.size, i.rd);
            else s += F("stv(c, a, %u, c.v[%u]); ", i.size, i.rd);
            s += post + " }";
        } else if (i.load) {
            std::string v;
            if (i.sgn) v = i.sf64 ? F("uint64_t(int64_t(ld<%s>(c, a)))", ST(i.size)) : F("uint64_t(uint32_t(int32_t(ld<%s>(c, a))))", ST(i.size));
            else v = F("uint64_t(ld<%s>(c, a))", UT(i.size));
            s += F("uint64_t v = %s; %s ", v.c_str(), post.c_str());
            s += i.rd == 31 ? "(void)v; }" : F("c.x[%u] = v; }", i.rd);
        } else {
            s += F("st<%s>(c, a, %s(%s)); %s }", UT(i.size), UT(i.size), X(i.rd, true).c_str(), post.c_str());
        }
        line(s);
        return;
    }
    case Op::LdStPair: {
        unsigned n = 1u << i.size;
        std::string a = i.mode == 1 ? base() : F("%s + %s", base().c_str(), H(uint64_t(i.imm)).c_str());
        std::string s = "{ uint64_t a = " + a + "; ";
        std::string post;
        if (i.mode == 2) post = wb("a");
        if (i.mode == 1) post = wb(F("a + %s", H(uint64_t(i.imm)).c_str()));
        if (i.vec) {
            if (i.load) {
                // read both before writing (rt == rt2 is unpredictable, rn overlap irrelevant for vectors)
                s += F("ldv(c, a, %u, c.v[%u]); ldv(c, a + %u, %u, c.v[%u]); ", i.size, i.rd, n, i.size, i.ra);
            } else s += F("stv(c, a, %u, c.v[%u]); stv(c, a + %u, %u, c.v[%u]); ", i.size, i.rd, n, i.size, i.ra);
            s += post + " }";
        } else if (i.load) {
            std::string v1, v2;
            if (i.sgn) { v1 = "uint64_t(int64_t(ld<int32_t>(c, a)))"; v2 = F("uint64_t(int64_t(ld<int32_t>(c, a + %u)))", n); }
            else { v1 = F("uint64_t(ld<%s>(c, a))", UT(i.size)); v2 = F("uint64_t(ld<%s>(c, a + %u))", UT(i.size), n); }
            s += F("uint64_t v1 = %s, v2 = %s; %s ", v1.c_str(), v2.c_str(), post.c_str());
            s += i.rd == 31 ? "" : F("c.x[%u] = v1; ", i.rd);
            s += i.ra == 31 ? "" : F("c.x[%u] = v2; ", i.ra);
            s += "(void)v1; (void)v2; }";
        } else {
            s += F("st<%s>(c, a, %s(%s)); st<%s>(c, a + %u, %s(%s)); %s }", UT(i.size), UT(i.size), X(i.rd, true).c_str(), UT(i.size), n, UT(i.size), X(i.ra, true).c_str(), post.c_str());
        }
        line(s);
        return;
    }
    case Op::LdLit: {
        std::string a = H(uint64_t(i.imm));
        if (i.vec) { line(F("ldv(c, %s, %u, c.v[%u]);", a.c_str(), i.size, i.rd)); return; }
        std::string v = i.sgn ? F("uint64_t(int64_t(ld<int32_t>(c, %s)))", a.c_str()) : F("uint64_t(ld<%s>(c, %s))", UT(i.size), a.c_str());
        line(i.rd == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rd, v.c_str()));
        return;
    }
    case Op::LdStExcl: {
        std::string a = base();
        if (i.pair) {
            const char* t = i.size == 3 ? "uint64_t" : "uint32_t";
            if (i.load) {
                line(F("{ %s lo, hi; ldxp<%s>(c, %s, lo, hi); %s%s }", t, t, a.c_str(),
                    i.rd == 31 ? "" : F("c.x[%u] = lo; ", i.rd).c_str(), i.ra == 31 ? "" : F("c.x[%u] = hi;", i.ra).c_str()));
            } else {
                line(F("{ uint64_t s = stxp<%s>(c, %s, %s(%s), %s(%s)); %s }", t, a.c_str(), t, X(i.rd, true).c_str(), t, X(i.ra, true).c_str(),
                    i.rm == 31 ? "(void)s;" : F("c.x[%u] = s;", i.rm).c_str()));
            }
            return;
        }
        if (i.excl) {
            if (i.load) {
                std::string v = F("uint64_t(ldx<%s>(c, %s, %s))", UT(i.size), a.c_str(), i.acq ? "true" : "false");
                line(i.rd == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rd, v.c_str()));
            } else {
                std::string v = F("stx<%s>(c, %s, %s(%s))", UT(i.size), a.c_str(), UT(i.size), X(i.rd, true).c_str());
                if (i.rel) line("fence_full();");
                line(i.rm == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rm, v.c_str()));
            }
            return;
        }
        if (i.load) {
            std::string v = F("uint64_t(ld_acq<%s>(c, %s))", UT(i.size), a.c_str());
            line(i.rd == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rd, v.c_str()));
        } else line(F("st_rel<%s>(c, %s, %s(%s));", UT(i.size), a.c_str(), UT(i.size), X(i.rd, true).c_str()));
        return;
    }
    case Op::Cas: {
        std::string a = base();
        if (i.pair) {
            const char* t = i.size == 3 ? "uint64_t" : "uint32_t";
            line(F("{ %s lo = %s(%s), hi = %s(%s); casp<%s>(c, %s, lo, hi, %s(%s), %s(%s)); %s%s }", t, t, X(i.rm, true).c_str(), t, X(i.rm + 1 > 31 ? 31 : i.rm + 1, true).c_str(), t, a.c_str(),
                t, X(i.rd, true).c_str(), t, X(i.rd == 31 ? 31 : i.rd + 1, true).c_str(),
                i.rm == 31 ? "" : F("c.x[%u] = lo; ", i.rm).c_str(), i.rm >= 30 ? "" : F("c.x[%u] = hi;", i.rm + 1).c_str()));
            return;
        }
        std::string v = F("uint64_t(cas<%s>(c, %s, %s(%s), %s(%s)))", UT(i.size), a.c_str(), UT(i.size), X(i.rm, true).c_str(), UT(i.size), X(i.rd, true).c_str());
        line(i.rm == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rm, v.c_str()));
        return;
    }
    case Op::Atomic: {
        std::string v = F("uint64_t(atomic_rmw<%s>(c, %s, %u, %s(%s)))", UT(i.size), base().c_str(), i.sub, UT(i.size), X(i.rm, true).c_str());
        line(i.rd == 31 ? F("(void)(%s);", v.c_str()) : F("c.x[%u] = %s;", i.rd, v.c_str()));
        return;
    }
    case Op::VLdStMulti: case Op::VLdStSingle: {
        unsigned bytes;
        if (i.op == Op::VLdStMulti) {
            static const unsigned regs[16] = {4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2, 0, 0, 0, 0, 0};
            bytes = regs[i.opcode] * (i.q ? 16 : 8);
        } else {
            unsigned sel = i.opcode >> 1, selem = (((i.opcode & 1) << 1) | i.aux) + 1, es;
            if (sel == 0) es = 1; else if (sel == 1) es = 2; else if (sel == 2) es = i.size == 0 ? 4 : 8; else es = 1u << i.size;
            bytes = selem * es;
        }
        std::string s = "{ uint64_t a = " + base() + "; ";
        if (i.op == Op::VLdStMulti)
            s += F("simd_ldst_multi(c, %u, %u, %u, %u, %u, a, 0x%08xu); ", i.q, i.load, i.opcode, i.size, i.rd, i.word);
        else
            s += F("simd_ldst_single(c, %u, %u, %u, %u, %u, %u, %u, a, 0x%08xu); ", i.q, i.load, i.aux, i.opcode, i.sub, i.size, i.rd, i.word);
        if (i.mode == 1) s += wb(i.rm == 31 ? F("a + %u", bytes) : F("a + c.x[%u]", i.rm));
        s += " }";
        line(s);
        return;
    }
    default: return;
    }
}

void Gen::emit_fp(const Insn& i) {
    const char* Fty = i.ftype == 0 ? "float" : "double";
    auto get = [&](unsigned r) { return F("%s(c.v[%u])", i.ftype == 0 ? "getf" : "getd", r); };
    auto set = [&](unsigned r, const std::string& e) { return F("%s(c.v[%u], %s);", i.ftype == 0 ? "setf" : "setd", r, e.c_str()); };
    if (i.ftype == 3 && i.op != Op::FpMov && i.op != Op::Fp1 && i.op != Op::FpCvtPrec) {
        line(F("nxrt_undefined(c, 0x%08xu, %s);", i.word, H(i.pc).c_str()));
        return;
    }
    switch (i.op) {
    case Op::FpMovImm: line(F("c.v[%u].u64[0] = %s; c.v[%u].u64[1] = 0;", i.rd, H(uint64_t(i.imm)).c_str(), i.rd)); break;
    case Op::FpMov: {
        unsigned bits = i.ftype == 0 ? 32 : i.ftype == 1 ? 64 : 16;
        line(F("{ uint64_t t = c.v[%u].u64[0]%s; c.v[%u].u64[0] = t; c.v[%u].u64[1] = 0; }", i.rn, bits == 64 ? "" : F(" & 0x%llxull", (1ull << bits) - 1).c_str(), i.rd, i.rd));
        break;
    }
    case Op::Fp1:
        if (i.ftype == 3) {
            line(F("{ uint64_t t = c.v[%u].u64[0] & 0xFFFFull; t %s; c.v[%u].u64[0] = t; c.v[%u].u64[1] = 0; }", i.rn, i.sub == 1 ? "&= 0x7FFFull" : "^= 0x8000ull", i.rd, i.rd));
            break;
        }
        line(set(i.rd, i.sub == 1 ? F("fp_abs<%s>(%s)", Fty, get(i.rn).c_str()) : i.sub == 2 ? F("fp_neg<%s>(%s)", Fty, get(i.rn).c_str()) : F("fp_sqrt<%s>(c, %s)", Fty, get(i.rn).c_str())));
        break;
    case Op::FpCvtPrec:
        line(F("{ uint64_t r = fcvt_prec(c, c.v[%u].u64[0], %u, %u); c.v[%u].u64[0] = r; c.v[%u].u64[1] = 0; }", i.rn, i.ftype, i.opc, i.rd, i.rd));
        break;
    case Op::FpRint:
        line(set(i.rd, F("fp_round_int<%s>(c, %s, %u, %s)", Fty, get(i.rn).c_str(), i.sub, i.sub == 5 ? "true" : "false")));
        break;
    case Op::Fp2: {
        static const char* names[] = {"fp_mul", "fp_div", "fp_add", "fp_sub", "fp_max", "fp_min", "fp_max", "fp_min", "fp_mul"};
        std::string a = get(i.rn), b = get(i.rm), e;
        if (i.sub >= 4 && i.sub <= 7) e = F("%s<%s>(c, %s, %s, %s)", names[i.sub], Fty, a.c_str(), b.c_str(), i.sub >= 6 ? "true" : "false");
        else e = F("%s<%s>(c, %s, %s)", names[i.sub], Fty, a.c_str(), b.c_str());
        if (i.sub == 8) e = F("fp_neg<%s>(%s)", Fty, e.c_str());
        line(set(i.rd, e));
        break;
    }
    case Op::Fp3: {
        bool opa_neg = i.sub >> 1, op1_neg = ((i.sub & 1) != (i.sub >> 1));
        std::string a = get(i.ra), n = get(i.rn), m = get(i.rm);
        if (opa_neg) a = F("fp_neg<%s>(%s)", Fty, a.c_str());
        if (op1_neg) n = F("fp_neg<%s>(%s)", Fty, n.c_str());
        line(set(i.rd, F("fp_muladd<%s>(c, %s, %s, %s)", Fty, a.c_str(), n.c_str(), m.c_str())));
        break;
    }
    case Op::FpCmp:
        line(F("fp_cmp<%s>(c, %s, %s, %s);", Fty, get(i.rn).c_str(), i.sub ? F("%s(0)", Fty).c_str() : get(i.rm).c_str(), i.sig ? "true" : "false"));
        break;
    case Op::FpCCmp:
        line(F("if (%s) fp_cmp<%s>(c, %s, %s, %s); else nzcv_set(c, %lluull);", COND(i.cond).c_str(), Fty, get(i.rn).c_str(), get(i.rm).c_str(), i.sig ? "true" : "false", (unsigned long long)i.imm << 28));
        break;
    case Op::FpCSel:
        line(set(i.rd, F("(%s) ? %s : %s", COND(i.cond).c_str(), get(i.rn).c_str(), get(i.rm).c_str())));
        break;
    case Op::FpToInt:
        line(W(i.rd, i.sf, F("fp_to_int<%s>(c, %s, %u, %s, %u, %u)", Fty, get(i.rn).c_str(), i.sub, i.sgn ? "true" : "false", i.sf ? 64 : 32, i.fixed ? i.fbits : 0)));
        break;
    case Op::IntToFp:
        line(set(i.rd, F("int_to_fp<%s>(c, %s, %s, %s, %u)", Fty, X(i.rn, true).c_str(), i.sgn ? "true" : "false", i.sf ? "true" : "false", i.fixed ? i.fbits : 0)));
        break;
    case Op::FmovGp:
        switch (i.sub) {
        case 0: line(W(i.rd, false, F("c.v[%u].u32[0]", i.rn))); break;
        case 1: line(F("c.v[%u].u64[0] = %s; c.v[%u].u64[1] = 0;", i.rd, X(i.rn, false).c_str(), i.rd)); break;
        case 2: line(W(i.rd, true, F("c.v[%u].u64[0]", i.rn))); break;
        case 3: line(F("c.v[%u].u64[0] = %s; c.v[%u].u64[1] = 0;", i.rd, X(i.rn, true).c_str(), i.rd)); break;
        case 4: line(W(i.rd, true, F("c.v[%u].u64[1]", i.rn))); break;
        default: line(F("c.v[%u].u64[1] = %s;", i.rd, X(i.rn, true).c_str())); break;
        }
        break;
    default: break;
    }
}

void Gen::emit_simd(const Insn& i) {
    const char* w = nullptr; (void)w;
    unsigned sc = i.scalar, q = i.q, u = i.u;
    switch (i.op) {
    case Op::VThreeSame: line(F("simd_three_same(c, %u, %u, %u, %u, %u, %u, %u, %u, 0x%08xu);", sc, q, u, i.size, i.opcode, i.rd, i.rn, i.rm, i.word)); break;
    case Op::VThreeDiff: line(F("simd_three_diff(c, %u, %u, %u, %u, %u, %u, %u, %u, 0x%08xu);", sc, q, u, i.size, i.opcode, i.rd, i.rn, i.rm, i.word)); break;
    case Op::VTwoMisc: line(F("simd_two_misc(c, %u, %u, %u, %u, %u, %u, %u, 0x%08xu);", sc, q, u, i.size, i.opcode, i.rd, i.rn, i.word)); break;
    case Op::VAcross: line(F("simd_across(c, %u, %u, %u, %u, %u, %u, 0x%08xu);", q, u, i.size, i.opcode, i.rd, i.rn, i.word)); break;
    case Op::VPairScalar: line(F("simd_pair_scalar(c, %u, %u, %u, %u, %u, 0x%08xu);", u, i.size, i.opcode, i.rd, i.rn, i.word)); break;
    case Op::VCopy: line(F("simd_copy(c, %u, %u, %u, %d, %d, %u, %u, 0x%08xu);", sc, q, u, i.aux, i.opcode, i.rd, i.rn, i.word)); break;
    case Op::VModImm: line(F("simd_modimm(c, %u, %u, %d, %u, %d, %u, 0x%08xu);", q, u, i.aux, i.opcode, i.aux2, i.rd, i.word)); break;
    case Op::VShiftImm: line(F("simd_shift_imm(c, %u, %u, %u, %d, %u, %u, %u, 0x%08xu);", sc, q, u, i.aux, i.opcode, i.rd, i.rn, i.word)); break;
    case Op::VIndexed: line(F("simd_indexed(c, %u, %u, %u, %u, %u, %d, %u, %u, %u, 0x%08xu);", sc, q, u, i.size, i.opcode, i.aux, i.rd, i.rn, i.rm, i.word)); break;
    case Op::VPermute: line(F("simd_permute(c, %u, %u, %u, %u, %u, %u, 0x%08xu);", q, i.size, i.opcode, i.rd, i.rn, i.rm, i.word)); break;
    case Op::VExt: line(F("simd_ext(c, %u, %d, %u, %u, %u);", q, i.aux, i.rd, i.rn, i.rm)); break;
    case Op::VTbl: line(F("simd_tbl(c, %u, %d, %u, %u, %u, %u);", q, i.aux, i.sub, i.rd, i.rn, i.rm)); break;
    case Op::VCrypto: line(F("simd_crypto(c, %u, %u, %u, %u, %u, %u, 0x%08xu);", i.sub, i.size, i.opcode, i.rd, i.rn, i.rm, i.word)); break;
    default: line(F("nxrt_undefined(c, 0x%08xu, %s);", i.word, H(i.pc).c_str())); break;
    }
}

const char* kPrologue =
    "#include \"nxrt/ops.hpp\"\n"
    "using namespace nxrt;\n"
    "using namespace nxrt::ops;\n";

} // namespace

std::string fn_name(uint64_t entry) { return F("f_%llx", (unsigned long long)entry); }

std::string emit_function(const FnEnv& env, uint64_t entry) {
    Gen g{env, {}, false, {}};
    // decode everything and find label targets
    std::vector<Insn> ins;
    ins.reserve(env.pcs->size());
    for (uint64_t pc : *env.pcs) {
        uint32_t w = 0;
        env.fetch(pc, w);
        ins.push_back(a64::decode(w, pc));
    }
    for (const Insn& i : ins) {
        switch (i.op) {
        case Op::B: case Op::BCond: case Op::CBZ: case Op::TBZ: g.need_label(uint64_t(i.imm)); break;
        case Op::BR: { auto it = env.tables->find(i.pc); if (it != env.tables->end()) for (uint64_t t : it->second) g.need_label(t); break; }
        default: break;
        }
    }
    const bool has_pads = env.pads && !env.pads->empty();
    if (has_pads) for (uint64_t pad : *env.pads) g.need_label(pad);
    std::string body;
    std::string head = F("void %s(Ctx& c) {\n", fn_name(entry).c_str());
    for (const Insn& i : ins) {
        std::string save;
        save.swap(g.out);
        g.emit(i);
        std::string code;
        code.swap(g.out);
        g.out.swap(save);
        if (g.labels.count(i.pc)) body += F("L_%llx:;\n", (unsigned long long)i.pc);
        body += code;
        g.after_mov_sp = i.op == Op::AddSubImm && !i.sub && !i.s && i.imm == 0 && i.rd == 31 && i.rn != 31;
    }
    if (!has_pads) return head + body + "}\n";
    // A function that owns C++ landing pads: the guest unwinder ends an unwind with an indirect branch to a pad, which the run-time turns into a host
    // exception (nxrt::LandingPad). It unwinds the host frames of the callees; the frame whose guest stack contains the restored sp resumes at the pad.
    std::string wrap = head;
    wrap += "    const uint64_t eh_sp = c.sp;\n    uint64_t eh_pad = 0;\neh_again:\n    try {\n        switch (eh_pad) {\n        case 0: break;\n";
    for (uint64_t pad : *env.pads) wrap += F("        case %s: goto L_%llx;\n", H(pad).c_str(), (unsigned long long)pad);
    wrap += "        default: nxrt_bad_landing_pad(c, eh_pad);\n        }\n";
    wrap += body;
    wrap += "    } catch (const LandingPad& lp) {\n        if (c.sp > eh_sp) throw;\n        switch (lp.target) {\n";
    for (uint64_t pad : *env.pads) wrap += F("        case %s:\n", H(pad).c_str());
    wrap += "            eh_pad = lp.target; goto eh_again;\n        default: throw;\n        }\n    }\n}\n";
    return wrap;
}

std::string emit_single(const std::string& name, uint32_t word, uint64_t pc) {
    std::vector<uint64_t> pcs{pc};
    std::map<uint64_t, std::vector<uint64_t>> tables;
    std::set<uint64_t> tail;
    FnEnv env;
    env.pcs = &pcs; env.tables = &tables; env.indirect_tail = &tail;
    env.is_entry = [](uint64_t) { return false; };
    env.fetch = [&](uint64_t a, uint32_t& w) { w = word; (void)a; return true; };
    env.is_noreturn = [](uint64_t) { return false; };
    Gen g{env, {}, true, {}};
    g.emit(a64::decode(word, pc));
    return F("void %s(Ctx& c) {\n", name.c_str()) + g.out + "}\n";
}

const char* generated_prologue() { return kPrologue; }

} // namespace nxg
