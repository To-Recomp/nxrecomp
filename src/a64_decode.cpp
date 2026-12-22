#include "nxrt/a64.hpp"
#include "nxrt/portable.hpp"
#include <cstdio>

namespace a64 {
namespace {

inline uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1u); }
inline bool bit(uint32_t w, int b) { return (w >> b) & 1; }
inline int64_t sext(uint64_t v, int nbits) { return int64_t(v << (64 - nbits)) >> (64 - nbits); }

uint64_t ror(uint64_t v, unsigned r, unsigned size) {
    r %= size;
    if (!r) return v;
    uint64_t mask = size == 64 ? ~0ull : ((1ull << size) - 1);
    return ((v >> r) | (v << (size - r))) & mask;
}

// VFPExpandImm: returns the bit pattern for the given ftype (0 single, 1 double, 3 half).
uint64_t fp_expand_imm(uint32_t imm8, int ftype) {
    uint64_t sign = (imm8 >> 7) & 1, b6 = (imm8 >> 6) & 1, b54 = (imm8 >> 4) & 3, frac = imm8 & 15;
    if (ftype == 1) {
        uint64_t e = ((b6 ^ 1) << 10) | ((b6 ? 0xFFull : 0) << 2) | b54;
        return (sign << 63) | (e << 52) | (frac << 48);
    }
    if (ftype == 0) {
        uint64_t e = ((b6 ^ 1) << 7) | ((b6 ? 0x1Full : 0) << 2) | b54;
        return (sign << 31) | (e << 23) | (frac << 19);
    }
    uint64_t e = ((b6 ^ 1) << 4) | ((b6 ? 3ull : 0) << 2) | b54;
    return (sign << 15) | (e << 10) | (frac << 6);
}

Insn mk(Op op, uint32_t w, uint64_t pc) { Insn i; i.op = op; i.word = w; i.pc = pc; return i; }
Insn undef(uint32_t w, uint64_t pc) { return mk(Op::Undef, w, pc); }

Insn dp_imm(uint32_t w, uint64_t pc) {
    uint32_t sf = bit(w, 31), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    Insn i = mk(Op::Undef, w, pc);
    i.sf = sf; i.rd = rd; i.rn = rn;
    switch (bits(w, 25, 23)) {
    case 0: case 1: {   // PC-relative
        i.op = Op::Adr;
        int64_t imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
        i.sf = 1;
        if (bit(w, 31)) i.imm = int64_t((pc & ~0xFFFull)) + (imm << 12); else i.imm = int64_t(pc) + imm;
        return i;
    }
    case 2: {           // add/sub immediate
        i.op = Op::AddSubImm; i.sub = bit(w, 30); i.s = bit(w, 29);
        i.imm = int64_t(bits(w, 21, 10)) << (bit(w, 22) ? 12 : 0);
        if (bit(w, 23)) return undef(w, pc);
        i.rd_sp = !i.s; i.rn_sp = 1;
        return i;
    }
    case 4: {           // logical immediate
        i.op = Op::LogicImm; i.sub = bits(w, 30, 29);
        unsigned N = bit(w, 22);
        if (!sf && N) return undef(w, pc);
        uint64_t m;
        if (!decode_bitmask(N, bits(w, 21, 16), bits(w, 15, 10), sf ? 64 : 32, m)) return undef(w, pc);
        i.imm = int64_t(m);
        i.rd_sp = i.sub != 3;
        return i;
    }
    case 5: {           // move wide
        i.op = Op::MovWide; i.sub = bits(w, 30, 29);
        if (i.sub == 1) return undef(w, pc);
        unsigned hw = bits(w, 22, 21);
        if (!sf && hw >= 2) return undef(w, pc);
        i.imm = bits(w, 20, 5); i.amt = hw * 16;
        return i;
    }
    case 6: {           // bitfield
        i.op = Op::Bitfield; i.sub = bits(w, 30, 29);
        if (i.sub == 3) return undef(w, pc);
        if (bit(w, 22) != sf) return undef(w, pc);
        i.amt = bits(w, 21, 16); i.imm = bits(w, 15, 10);
        if (!sf && (i.amt >= 32 || i.imm >= 32)) return undef(w, pc);
        return i;
    }
    case 7: {           // extract
        if (bits(w, 30, 29) != 0 || bit(w, 21) || bit(w, 22) != sf) return undef(w, pc);
        i.op = Op::Extr; i.rm = bits(w, 20, 16); i.amt = bits(w, 15, 10);
        if (!sf && i.amt >= 32) return undef(w, pc);
        return i;
    }
    }
    return undef(w, pc);
}

Insn branch_sys(uint32_t w, uint64_t pc) {
    Insn i = mk(Op::Undef, w, pc);
    uint32_t top7 = bits(w, 31, 25);
    if (bits(w, 30, 26) == 5) {            // B / BL
        i.op = bit(w, 31) ? Op::BL : Op::B;
        i.imm = int64_t(pc) + (sext(bits(w, 25, 0), 26) << 2);
        return i;
    }
    if (bits(w, 30, 25) == 0x1A) {         // CBZ / CBNZ
        i.op = Op::CBZ; i.sf = bit(w, 31); i.sub = bit(w, 24); i.rd = bits(w, 4, 0);
        i.imm = int64_t(pc) + (sext(bits(w, 23, 5), 19) << 2);
        return i;
    }
    if (bits(w, 30, 25) == 0x1B) {         // TBZ / TBNZ
        i.op = Op::TBZ; i.sub = bit(w, 24); i.rd = bits(w, 4, 0);
        i.amt = (bit(w, 31) << 5) | bits(w, 23, 19);
        i.imm = int64_t(pc) + (sext(bits(w, 18, 5), 14) << 2);
        return i;
    }
    if (top7 == 0x2A && !bit(w, 24) && !bit(w, 4)) {   // B.cond
        i.op = Op::BCond; i.cond = bits(w, 3, 0);
        i.imm = int64_t(pc) + (sext(bits(w, 23, 5), 19) << 2);
        return i;
    }
    if (bits(w, 31, 24) == 0xD4) {         // exception generation
        uint32_t opc = bits(w, 23, 21), ll = bits(w, 1, 0), op2 = bits(w, 4, 2);
        if (op2 != 0) return undef(w, pc);
        i.imm = bits(w, 20, 5);
        if (opc == 0 && ll == 1) { i.op = Op::Svc; return i; }
        if (opc == 1 && ll == 0) { i.op = Op::Brk; return i; }
        if (opc == 2 && ll == 0) { i.op = Op::Brk; i.sub = 1; return i; }   // hlt
        return undef(w, pc);
    }
    if (bits(w, 31, 22) == 0x354) {        // system
        uint32_t L = bit(w, 21), op0 = bits(w, 20, 19), op1 = bits(w, 18, 16), crn = bits(w, 15, 12);
        uint32_t crm = bits(w, 11, 8), op2 = bits(w, 7, 5), rt = bits(w, 4, 0);
        if (op0 == 0) {
            if (L) return undef(w, pc);
            if (crn == 2 && rt == 31) {    // hints
                i.op = Op::Hint;
                uint32_t h = (crm << 3) | op2;
                switch (h) { case 1: i.sub = 1; break; case 2: i.sub = 2; break; case 3: i.sub = 3; break;
                             case 4: i.sub = 4; break; case 5: i.sub = 5; break; default: i.sub = 0; }
                return i;
            }
            if (crn == 3) {
                if (op2 == 2) { i.op = Op::Clrex; return i; }
                if (op2 == 4 || op2 == 5) { i.op = Op::Barrier; i.sub = op2 == 4 ? 0 : 1; return i; }
                if (op2 == 6) { i.op = Op::Barrier; i.sub = 2; return i; }
                return undef(w, pc);
            }
            if (crn == 4 && rt == 31) { i.op = Op::MsrImm; i.imm = (op1 << 3) | op2; i.amt = crm; return i; }
            return undef(w, pc);
        }
        if (op0 == 1) {                    // SYS / SYSL
            if (L) return undef(w, pc);
            i.op = Op::Sys; i.rd = rt; i.imm = (op1 << 11) | (crn << 7) | (crm << 3) | op2;
            return i;
        }
        i.op = L ? Op::Mrs : Op::Msr; i.rd = rt; i.imm = bits(w, 20, 5);
        return i;
    }
    if (bits(w, 31, 25) == 0x6B) {         // unconditional branch (register)
        uint32_t opc = bits(w, 24, 21), op2 = bits(w, 20, 16), op3 = bits(w, 15, 10), op4 = bits(w, 4, 0);
        if (op2 != 0x1F || op3 != 0 || op4 != 0) return undef(w, pc);
        i.rn = bits(w, 9, 5);
        if (opc == 0) { i.op = Op::BR; return i; }
        if (opc == 1) { i.op = Op::BLR; return i; }
        if (opc == 2) { i.op = Op::RET; return i; }
        return undef(w, pc);
    }
    return undef(w, pc);
}

Insn ldst(uint32_t w, uint64_t pc) {
    Insn i = mk(Op::Undef, w, pc);
    uint32_t size = bits(w, 31, 30), V = bit(w, 26), opc = bits(w, 23, 22);
    i.rd = bits(w, 4, 0); i.rn = bits(w, 9, 5); i.rn_sp = 1; i.vec = V;
    uint32_t b29_27 = bits(w, 29, 27);
    // ---- SIMD load/store structures ----
    if (V && bit(w, 31) == 0 && bit(w, 28) == 0 && bits(w, 29, 27) == 1) {
        i.q = bit(w, 30); i.load = bit(w, 22); i.rm = bits(w, 20, 16);
        if (bits(w, 29, 23) == 0x18 || bits(w, 29, 23) == 0x19) {          // multiple structures
            bool post = bit(w, 23);
            if (!post && bits(w, 21, 16) != 0) return undef(w, pc);
            if (post && bit(w, 21)) return undef(w, pc);
            i.op = Op::VLdStMulti; i.mode = post ? 1 : 0;
            i.opcode = bits(w, 15, 12); i.size = bits(w, 11, 10);
            switch (i.opcode) { case 0: case 2: case 4: case 6: case 7: case 8: case 10: break; default: return undef(w, pc); }
            if (i.opcode == 7 && i.load == 0 && false) {}
            if (i.size == 3 && !i.q && (i.opcode == 0 || i.opcode == 4 || i.opcode == 8 || i.opcode == 2 || i.opcode == 6 || i.opcode == 7 || i.opcode == 10)) {
                // 1D with ld2/3/4 is reserved; ld1 1D valid
                if (i.opcode == 0 || i.opcode == 4 || i.opcode == 8) return undef(w, pc);
            }
            return i;
        }
        if (bits(w, 29, 23) == 0x1A || bits(w, 29, 23) == 0x1B) {          // single structure
            bool post = bit(w, 23);
            i.op = Op::VLdStSingle; i.mode = post ? 1 : 0;
            if (!post && bits(w, 20, 16) != 0) return undef(w, pc);
            i.aux = bit(w, 21);                 // R
            i.opcode = bits(w, 15, 13); i.sub = bit(w, 12); i.size = bits(w, 11, 10);
            uint32_t sel = i.opcode >> 1;       // 0: byte, 1: half, 2: word/dword, 3: replicate
            if (sel == 3 && i.sub) return undef(w, pc);
            if (sel == 3 && !i.load) return undef(w, pc);
            if (sel == 1 && (i.size & 1)) return undef(w, pc);
            if (sel == 2) {
                if (i.size >= 2) return undef(w, pc);
                if (i.size == 1 && i.sub) return undef(w, pc);   // dword lane: S must be 0
            }
            if (sel == 3 && i.size == 3 && i.sub) return undef(w, pc);
            return i;
        }
        return undef(w, pc);
    }
    // ---- exclusive / ordered / CAS ----
    if (b29_27 == 1 && !V && bits(w, 25, 24) == 0) {
        uint32_t o2 = bit(w, 23), L = bit(w, 22), o1 = bit(w, 21), o0 = bit(w, 15);
        i.rm = bits(w, 20, 16); i.ra = bits(w, 14, 10); i.size = size; i.load = L;
        if (o2 == 0 && o1 == 0) {
            i.op = Op::LdStExcl; i.excl = 1;
            if (L) i.acq = o0; else i.rel = o0;
            return i;
        }
        if (o2 == 0 && o1 == 1) {
            if (size >= 2) {                // LDXP/STXP
                i.op = Op::LdStExcl; i.excl = 1; i.pair = 1; i.size = size;
                if (L) i.acq = o0; else i.rel = o0;
                return i;
            }
            if (i.ra != 31) return undef(w, pc);        // CASP
            i.op = Op::Cas; i.pair = 1; i.size = 2 + (size & 1); i.acq = L; i.rel = o0;
            if (i.rd & 1 || i.rm & 1) return undef(w, pc);
            return i;
        }
        if (o2 == 1 && o1 == 0) {           // LDAR/STLR (and LORegion forms treated the same)
            i.op = Op::LdStExcl; i.acq = L; i.rel = !L;
            return i;
        }
        if (i.ra != 31) return undef(w, pc);
        i.op = Op::Cas; i.acq = L; i.rel = o0;
        return i;
    }
    // ---- load register (literal) ----
    if (b29_27 == 3 && bits(w, 25, 24) == 0) {
        i.op = Op::LdLit; i.load = 1;
        i.imm = int64_t(pc) + (sext(bits(w, 23, 5), 19) << 2);
        if (V) { if (size == 3) return undef(w, pc); i.size = 2 + size; }
        else if (size == 0) i.size = 2;
        else if (size == 1) i.size = 3;
        else if (size == 2) { i.size = 2; i.sgn = 1; i.sf64 = 1; }
        else { i.op = Op::Prefetch; }
        return i;
    }
    // ---- load/store pair ----
    if (b29_27 == 5) {
        uint32_t kind = bits(w, 24, 23);
        i.op = Op::LdStPair; i.load = bit(w, 22); i.ra = bits(w, 14, 10);
        i.mode = kind == 1 ? 1 : kind == 3 ? 2 : 0;
        if (V) { if (size == 3) return undef(w, pc); i.size = 2 + size; }
        else if (size == 0) i.size = 2;
        else if (size == 2) i.size = 3;
        else if (size == 1) { if (!i.load) return undef(w, pc); i.size = 2; i.sgn = 1; }
        else return undef(w, pc);
        i.imm = sext(bits(w, 21, 15), 7) << i.size;
        if (kind == 0 && false) return undef(w, pc);
        return i;
    }
    // ---- load/store register ----
    if (b29_27 == 7) {
        i.sf = 0;
        auto setsize = [&](Insn& r) -> bool {
            if (V) {
                if (opc == 0 || opc == 1) { r.size = size; }
                else if (size == 0) { r.size = 4; }
                else return false;
                r.load = opc & 1;
            } else {
                r.size = size;
                if (opc == 0 || opc == 1) { r.load = opc; }
                else if (opc == 2) { if (size == 3) return false; r.load = 1; r.sgn = 1; r.sf64 = 1; }
                else { if (size >= 2) return false; r.load = 1; r.sgn = 1; r.sf64 = 0; }
            }
            return true;
        };
        if (bit(w, 24)) {                   // unsigned offset
            i.op = Op::LdStImm; i.mode = 0;
            if (!V && size == 3 && opc == 2) { i.op = Op::Prefetch; return i; }
            if (!setsize(i)) return undef(w, pc);
            i.imm = int64_t(bits(w, 21, 10)) << i.size;
            return i;
        }
        if (!bit(w, 21)) {
            uint32_t k = bits(w, 11, 10);
            // LDTR/STTR (k == 2) behave like LDUR/STUR at EL0, the only level guest code runs at
            i.op = Op::LdStImm; i.mode = k == 1 ? 1 : k == 3 ? 2 : 0;
            if (!V && size == 3 && opc == 2) { if (k == 0) { i.op = Op::Prefetch; return i; } return undef(w, pc); }
            if (!setsize(i)) return undef(w, pc);
            i.imm = sext(bits(w, 20, 12), 9);
            return i;
        }
        uint32_t k = bits(w, 11, 10);
        if (k == 2) {                       // register offset
            uint32_t option = bits(w, 15, 13);
            if (!(option & 2)) return undef(w, pc);
            i.op = Op::LdStReg; i.rm = bits(w, 20, 16); i.ext = option;
            if (!V && size == 3 && opc == 2) { i.op = Op::Prefetch; return i; }
            if (!setsize(i)) return undef(w, pc);
            i.amt = bit(w, 12) ? i.size : 0;
            return i;
        }
        if (k == 0 && !V) {                 // LSE atomics
            i.op = Op::Atomic; i.rm = bits(w, 20, 16); i.size = size; i.acq = bit(w, 23); i.rel = bit(w, 22);
            uint32_t o3 = bit(w, 15), opc3 = bits(w, 14, 12);
            if (o3) { if (opc3 != 0) return undef(w, pc); i.sub = 8; }
            else i.sub = opc3;
            return i;
        }
        return undef(w, pc);
    }
    return undef(w, pc);
}

Insn dp_reg(uint32_t w, uint64_t pc) {
    Insn i = mk(Op::Undef, w, pc);
    i.sf = bit(w, 31); i.rd = bits(w, 4, 0); i.rn = bits(w, 9, 5); i.rm = bits(w, 20, 16);
    if (!bit(w, 28)) {
        if (!bit(w, 24)) {                  // logical shifted register
            i.op = Op::LogicShift; i.sub = bits(w, 30, 29); i.inv = bit(w, 21);
            i.shtype = bits(w, 23, 22); i.amt = bits(w, 15, 10);
            if (!i.sf && i.amt >= 32) return undef(w, pc);
            return i;
        }
        i.sub = bit(w, 30); i.s = bit(w, 29);
        if (!bit(w, 21)) {
            i.op = Op::AddSubShift; i.shtype = bits(w, 23, 22); i.amt = bits(w, 15, 10);
            if (i.shtype == 3) return undef(w, pc);
            if (!i.sf && i.amt >= 32) return undef(w, pc);
            return i;
        }
        if (bits(w, 23, 22) != 0) return undef(w, pc);
        i.op = Op::AddSubExt; i.ext = bits(w, 15, 13); i.amt = bits(w, 12, 10);
        if (i.amt > 4) return undef(w, pc);
        i.rd_sp = !i.s; i.rn_sp = 1;
        return i;
    }
    uint32_t b = bits(w, 28, 21);
    if (b == 0xD0) {                        // add/sub with carry
        if (bits(w, 15, 10) != 0) return undef(w, pc);
        i.op = Op::AddSubCarry; i.sub = bit(w, 30); i.s = bit(w, 29);
        return i;
    }
    if (b == 0xD2) {                        // conditional compare
        if (!bit(w, 29) || bit(w, 10) || bit(w, 4)) return undef(w, pc);
        i.op = Op::CondCmp; i.sub = bit(w, 30); i.cond = bits(w, 15, 12); i.imm_form = bit(w, 11);
        i.imm = bits(w, 3, 0);
        if (i.imm_form) i.amt = bits(w, 20, 16);   // imm5 in amt
        return i;
    }
    if (b == 0xD4) {                        // conditional select
        if (bit(w, 29) || bit(w, 11)) return undef(w, pc);
        i.op = Op::CondSel; i.cond = bits(w, 15, 12);
        i.sub = (bit(w, 30) << 1) | bit(w, 10);
        // op=0,o2=0 csel; op=0,o2=1 csinc; op=1,o2=0 csinv; op=1,o2=1 csneg
        return i;
    }
    if (bits(w, 28, 24) == 0x1B) {          // 3 source
        if (bits(w, 30, 29) != 0) return undef(w, pc);
        i.op = Op::Dp3; i.ra = bits(w, 14, 10);
        uint32_t op31 = bits(w, 23, 21), o0 = bit(w, 15);
        switch (op31) {
        case 0: i.sub = o0; break;
        case 1: if (!i.sf) return undef(w, pc); i.sub = 2 + o0; break;
        case 2: if (!i.sf || o0) return undef(w, pc); i.sub = 4; break;
        case 5: if (!i.sf) return undef(w, pc); i.sub = 5 + o0; break;
        case 6: if (!i.sf || o0) return undef(w, pc); i.sub = 7; break;
        default: return undef(w, pc);
        }
        return i;
    }
    if (b == 0xD6) {                        // 1 / 2 source
        if (bit(w, 29)) return undef(w, pc);
        uint32_t opcode = bits(w, 15, 10);
        if (bit(w, 30)) {
            if (bits(w, 20, 16) != 0) return undef(w, pc);
            i.op = Op::Dp1;
            switch (opcode) {
            case 0: i.sub = 0; break;
            case 1: i.sub = 1; break;
            case 2: i.sub = i.sf ? 2 : 3; break;
            case 3: if (!i.sf) return undef(w, pc); i.sub = 3; break;
            case 4: i.sub = 4; break;
            case 5: i.sub = 5; break;
            default: return undef(w, pc);
            }
            return i;
        }
        switch (opcode) {
        case 2: i.op = Op::Dp2; i.sub = 0; return i;
        case 3: i.op = Op::Dp2; i.sub = 1; return i;
        case 8: case 9: case 10: case 11: i.op = Op::ShiftVar; i.sub = opcode - 8; return i;
        default: break;
        }
        if ((opcode & 0x38) == 0x10) {      // crc32{b,h,w,x} (0100xx) / crc32c{...} (0101xx)
            i.op = Op::Crc32; i.sub = opcode & 3; i.opc = (opcode >> 2) & 1;
            if ((i.sub == 3) != (i.sf == 1)) return undef(w, pc);
            return i;
        }
        return undef(w, pc);
    }
    return undef(w, pc);
}

Insn fp_scalar_inner(uint32_t w, uint64_t pc) {
    Insn i = mk(Op::Undef, w, pc);
    i.rd = bits(w, 4, 0); i.rn = bits(w, 9, 5); i.rm = bits(w, 20, 16);
    i.ftype = bits(w, 23, 22); i.sf = bit(w, 31);
    if (bits(w, 30, 29) != 0) return undef(w, pc);
    if (bits(w, 28, 24) == 0x1F) {          // 3 source
        if (i.sf || i.ftype == 2 || i.ftype == 3) return undef(w, pc);
        i.op = Op::Fp3; i.ra = bits(w, 14, 10); i.sub = (bit(w, 21) << 1) | bit(w, 15);
        return i;
    }
    if (i.ftype == 2 && !(bit(w, 21) && bits(w, 15, 10) == 0 && bits(w, 20, 19) == 1)) return undef(w, pc);
    if (!bit(w, 21)) {                      // fixed-point conversions (rmode:opcode)
        uint32_t rmode = bits(w, 20, 19), opcode = bits(w, 18, 16), scale = bits(w, 15, 10);
        if (i.ftype >= 2) return undef(w, pc);
        if (!i.sf && !(scale & 32)) return undef(w, pc);
        i.fixed = 1; i.fbits = 64 - scale;
        if (rmode == 0 && (opcode == 2 || opcode == 3)) { i.op = Op::IntToFp; i.sgn = opcode == 3; return i; }
        if (rmode == 3 && (opcode == 0 || opcode == 1)) { i.op = Op::FpToInt; i.sub = 3; i.sgn = opcode; return i; }
        return undef(w, pc);
    }
    if (bits(w, 14, 10) == 0x10) {          // one source
        uint32_t opcode = bits(w, 20, 15);
        if (bit(w, 15) && false) return undef(w, pc);
        if (i.sf) return undef(w, pc);
        if (i.ftype == 2) return undef(w, pc);
        switch (opcode) {
        case 0: i.op = Op::FpMov; return i;
        case 1: i.op = Op::Fp1; i.sub = 1; return i;
        case 2: i.op = Op::Fp1; i.sub = 2; return i;
        case 3: i.op = Op::Fp1; i.sub = 3; return i;
        case 4: case 5: case 7:
            i.op = Op::FpCvtPrec; i.opc = opcode & 3;
            if (i.opc == i.ftype || i.opc == 2) return undef(w, pc);
            return i;
        case 8: case 9: case 10: case 11: case 12: i.op = Op::FpRint; i.sub = opcode - 8; return i;
        case 14: i.op = Op::FpRint; i.sub = 5; return i;
        case 15: i.op = Op::FpRint; i.sub = 6; return i;
        default: return undef(w, pc);
        }
    }
    if (bits(w, 13, 10) == 8) {             // compare
        if (bits(w, 15, 14) != 0 || bits(w, 2, 0) != 0 || i.sf) return undef(w, pc);
        i.op = Op::FpCmp; i.sig = bit(w, 4); i.sub = bit(w, 3);
                return i;
    }
    if (bits(w, 12, 10) == 4) {             // immediate
        if (bits(w, 9, 5) != 0 || i.sf) return undef(w, pc);
        if (i.ftype == 2 || i.ftype == 3) return undef(w, pc);
        i.op = Op::FpMovImm; i.imm = int64_t(fp_expand_imm(bits(w, 20, 13), i.ftype));
        return i;
    }
    if (bits(w, 15, 10) == 0) {             // FP <-> integer
        uint32_t rmode = bits(w, 20, 19), opcode = bits(w, 18, 16);
        if (i.ftype == 3) return undef(w, pc);
        if (i.ftype == 2) {
            if (!i.sf || rmode != 1) return undef(w, pc);
            if (opcode == 6) { i.op = Op::FmovGp; i.sub = 4; return i; }
            if (opcode == 7) { i.op = Op::FmovGp; i.sub = 5; return i; }
            return undef(w, pc);
        }
        if (rmode == 0 && (opcode == 2 || opcode == 3)) { i.op = Op::IntToFp; i.sgn = opcode == 3; return i; }
        if (rmode == 0 && opcode == 6) {
            if (i.sf != i.ftype) return undef(w, pc);
            i.op = Op::FmovGp; i.sub = i.sf ? 2 : 0; return i;
        }
        if (rmode == 0 && opcode == 7) {
            if (i.sf != i.ftype) return undef(w, pc);
            i.op = Op::FmovGp; i.sub = i.sf ? 3 : 1; return i;
        }
        if (opcode <= 1 || (rmode == 0 && (opcode == 4 || opcode == 5))) {
            i.op = Op::FpToInt; i.sgn = opcode & 1;
            if (rmode == 0 && opcode >= 4) i.sub = 4;
            else if (opcode >= 4) return undef(w, pc);
            else i.sub = rmode == 0 ? 0 : rmode == 1 ? 1 : rmode == 2 ? 2 : 3;
            return i;
        }
        return undef(w, pc);
    }
    switch (bits(w, 11, 10)) {
    case 1: if (i.ftype == 2 || i.sf) return undef(w, pc);
            i.op = Op::FpCCmp; i.cond = bits(w, 15, 12); i.imm = bits(w, 3, 0); i.sig = bit(w, 4); return i;
    case 2: {
        if (i.ftype == 2 || i.sf) return undef(w, pc);
        uint32_t opcode = bits(w, 15, 12);
        if (opcode > 8) return undef(w, pc);
        i.op = Op::Fp2; i.sub = opcode; return i;
    }
    case 3: if (i.ftype == 2 || i.sf) return undef(w, pc);
            i.op = Op::FpCSel; i.cond = bits(w, 15, 12); return i;
    }
    return undef(w, pc);
}

Insn fp_scalar(uint32_t w, uint64_t pc) {
    Insn i = fp_scalar_inner(w, pc);
    // half precision data processing needs FEAT_FP16; only moves, abs/neg and conversions are base ARMv8
    if (i.op != Op::Undef && i.ftype == 3 && i.op != Op::FpMov && i.op != Op::FpCvtPrec && !(i.op == Op::Fp1 && i.sub != 3))
        return undef(w, pc);
    return i;
}

Insn simd(uint32_t w, uint64_t pc) {
    Insn i = mk(Op::Undef, w, pc);
    i.rd = bits(w, 4, 0); i.rn = bits(w, 9, 5); i.rm = bits(w, 20, 16);
    i.q = bit(w, 30); i.u = bit(w, 29); i.size = bits(w, 23, 22);
    auto m = [&](uint32_t mask, uint32_t val) { return (w & mask) == val; };
    // crypto
    if (m(0xFF3E0C00, 0x4E280800)) { i.op = Op::VCrypto; i.sub = 0; i.opcode = bits(w, 16, 12); i.q = 1;
        if (i.size != 0 || i.opcode < 4 || i.opcode > 7) return undef(w, pc); return i; }
    if (m(0xFF208C00, 0x5E000000)) { i.op = Op::VCrypto; i.sub = 1; i.opcode = bits(w, 14, 12); i.q = 1;
        if (i.size >= 2 || (i.size == 1 && i.opcode > 6) ) {}
        if (i.opcode == 7 || (i.size != 0 && (i.opcode <= 6 || true))) { if (i.size != 0) return undef(w, pc); }
        if (i.opcode == 7) return undef(w, pc);
        return i; }
    if (m(0xFF3E0C00, 0x5E280800)) { i.op = Op::VCrypto; i.sub = 2; i.opcode = bits(w, 16, 12); i.q = 1;
        if (i.size != 0 || i.opcode > 2) return undef(w, pc); return i; }
    // scalar forms (bits 31:30 = 01, 29 = U)
    if ((w & 0xC0000000) == 0x40000000 && ((w & 0x1F000000) == 0x1E000000 || (w & 0x1F000000) == 0x1F000000)) {
        i.scalar = 1; i.q = 1;
        if (m(0xDFE08400, 0x5E000400)) { i.op = Op::VCopy; i.aux = bits(w, 20, 16); i.opcode = bits(w, 14, 11);
            if (i.opcode != 0 || bit(w, 29)) return undef(w, pc); return i; }
        if (m(0xDF200400, 0x5E200400)) { i.op = Op::VThreeSame; i.opcode = bits(w, 15, 11); return i; }
        if (m(0xDF200C00, 0x5E200000)) { i.op = Op::VThreeDiff; i.opcode = bits(w, 15, 12); return i; }
        if (m(0xDF3E0C00, 0x5E200800)) { i.op = Op::VTwoMisc; i.opcode = bits(w, 16, 12); return i; }
        if (m(0xDF3E0C00, 0x5E300800)) { i.op = Op::VPairScalar; i.opcode = bits(w, 16, 12); return i; }
        if (m(0xDF800400, 0x5F000400)) { i.op = Op::VShiftImm; i.aux = bits(w, 22, 16); i.opcode = bits(w, 15, 11); return i; }
        if (m(0xDF000400, 0x5F000000)) { i.op = Op::VIndexed; i.opcode = bits(w, 15, 12);
            i.aux = (bit(w, 11) << 2) | (bit(w, 21) << 1) | bit(w, 20); i.rm = bits(w, 19, 16); i.sub = bit(w, 20); return i; }
    }
    // Advanced SIMD, vector
    if (!bit(w, 31)) {
        if (m(0x9FE08400, 0x0E000400)) {          // copy
            i.op = Op::VCopy; i.aux = bits(w, 20, 16); i.opcode = bits(w, 14, 11); i.u = bit(w, 29);
            return i;
        }
        if (m(0x9F200400, 0x0E200400)) { i.op = Op::VThreeSame; i.opcode = bits(w, 15, 11); return i; }
        if (m(0x9F200C00, 0x0E200000)) { i.op = Op::VThreeDiff; i.opcode = bits(w, 15, 12); return i; }
        if (m(0x9F3E0C00, 0x0E200800)) { i.op = Op::VTwoMisc; i.opcode = bits(w, 16, 12); return i; }
        if (m(0x9F3E0C00, 0x0E300800)) { i.op = Op::VAcross; i.opcode = bits(w, 16, 12); return i; }
        if (m(0xBF208C00, 0x0E000800)) { i.op = Op::VPermute; i.opcode = bits(w, 14, 12); i.q = bit(w, 30);
            if (i.opcode == 0 || i.opcode == 4) return undef(w, pc); return i; }
        if (m(0xBFE08400, 0x2E000000)) { i.op = Op::VExt; i.aux = bits(w, 14, 11); i.q = bit(w, 30);
            if (!i.q && (i.aux & 8)) return undef(w, pc); return i; }
        if (m(0xBFE08C00, 0x0E000000)) { i.op = Op::VTbl; i.aux = bits(w, 14, 13); i.sub = bit(w, 12); return i; }
        if (m(0x9FF80400, 0x0F000400)) { i.op = Op::VModImm; i.aux = bits(w, 15, 12); i.opcode = bit(w, 11);
            i.aux2 = (bits(w, 18, 16) << 5) | bits(w, 9, 5); i.rd = bits(w, 4, 0); i.rn = 0; return i; }
        if (m(0x9F800400, 0x0F000400)) { i.op = Op::VShiftImm; i.aux = bits(w, 22, 16); i.opcode = bits(w, 15, 11); return i; }
        if (m(0x9F000400, 0x0F000000)) { i.op = Op::VIndexed; i.opcode = bits(w, 15, 12);
            i.aux = (bit(w, 11) << 2) | (bit(w, 21) << 1) | bit(w, 20);      // H:L:M (M is also rm bit 4 for 16-bit)
            i.rm = bits(w, 19, 16); i.sub = bit(w, 20); return i; }
        return undef(w, pc);
    }
    return undef(w, pc);
}

} // namespace

bool decode_bitmask(unsigned N, unsigned immr, unsigned imms, unsigned datasize, uint64_t& out) {
    unsigned x = (N << 6) | ((~imms) & 0x3F);
    if (x == 0) return false;
    int len = 31 - int(nxrt::clz32(x));
    if (len < 1) return false;
    unsigned esize = 1u << len;
    if (esize > datasize) return false;
    unsigned levels = esize - 1, S = imms & levels, R = immr & levels;
    if (S == levels) return false;
    uint64_t welem = (S + 1 >= 64) ? ~0ull : ((1ull << (S + 1)) - 1);
    uint64_t elem = ror(welem, R, esize);
    uint64_t r = 0;
    for (unsigned p = 0; p < datasize; p += esize) r |= elem << p;
    out = r;
    return true;
}

Insn decode(uint32_t w, uint64_t pc) {
    uint32_t op0 = bits(w, 28, 25);
    switch (op0) {
    case 0: case 1: case 2: case 3: {
        if (bits(w, 31, 16) == 0) { Insn i = mk(Op::Undef, w, pc); i.sub = 1; i.imm = bits(w, 15, 0); return i; }   // udf
        return undef(w, pc);
    }
    case 8: case 9: return dp_imm(w, pc);
    case 10: case 11: return branch_sys(w, pc);
    case 4: case 6: case 12: case 14: return ldst(w, pc);
    case 5: case 13: return dp_reg(w, pc);
    case 7: case 15:
        if (bit(w, 28) && bits(w, 27, 24) == 0xE && !bit(w, 30)) return fp_scalar(w, pc);   // 11110, bit30 = 0
        if (bits(w, 28, 24) == 0x1F && !bit(w, 30)) return fp_scalar(w, pc);
        return simd(w, pc);
    }
    return undef(w, pc);
}

bool ends_block(const Insn& i) {
    switch (i.op) {
    case Op::B: case Op::BR: case Op::RET: case Op::Undef: case Op::Brk: return true;
    default: return false;
    }
}

const char* op_name(Op op) {
    static const char* names[] = {"Undef","B","BL","BR","BLR","RET","BCond","CBZ","TBZ","Svc","Brk","Hint","Barrier","Clrex","Sys","Mrs","Msr","MsrImm",
        "Adr","AddSubImm","AddSubShift","AddSubExt","AddSubCarry","LogicImm","LogicShift","MovWide","Bitfield","Extr","ShiftVar","CondSel","CondCmp","Dp1","Dp2","Crc32","Dp3",
        "LdStImm","LdStReg","LdStPair","LdLit","LdStExcl","Cas","Atomic","Prefetch",
        "FpMovImm","FpMov","Fp1","FpCvtPrec","FpRint","Fp2","Fp3","FpCmp","FpCCmp","FpCSel","FpToInt","IntToFp","FmovGp",
        "VThreeSame","VThreeDiff","VTwoMisc","VAcross","VPairScalar","VCopy","VModImm","VShiftImm","VIndexed","VPermute","VExt","VTbl","VLdStMulti","VLdStSingle","VCrypto"};
    return names[int(op)];
}

std::string describe(const Insn& i) {
    char b[200];
    std::snprintf(b, sizeof b, "%s w=%08x rd=%u rn=%u rm=%u ra=%u sf=%u sub=%u size=%u imm=%lld", op_name(i.op), i.word, i.rd, i.rn, i.rm, i.ra, i.sf, i.sub, i.size, (long long)i.imm);
    return b;
}

} // namespace a64
