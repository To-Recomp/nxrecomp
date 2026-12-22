// AArch64 (A64) instruction decoder shared by analysis, code generator and tools.
// The decoder classifies an encoding and extracts its fields; it never executes anything.
// Field meaning per op is documented next to each Op value. `rd/rn/rm/ra` are raw 0..31 numbers;
// the generator decides whether 31 is the zero register or sp (flags rd_sp/rn_sp say which).
#pragma once
#include <cstdint>
#include <string>

namespace a64 {

enum class Op : uint8_t {
    Undef,
    // ---- control flow ----
    B,        // imm = target (absolute)
    BL,       // imm = target
    BR, BLR, RET,   // rn
    BCond,    // imm = target, cond
    CBZ,      // sf, rd=Rt, imm = target, sub: 0 = cbz, 1 = cbnz
    TBZ,      // rd=Rt, amt = bit number, imm = target, sub: 0 = tbz, 1 = tbnz
    Svc, Brk, // imm = immediate (Brk covers hlt too)
    Hint,     // sub: 0 nop/pac/bti..., 1 yield, 2 wfe, 3 wfi, 4 sev, 5 sevl
    Barrier,  // sub: 0 dsb, 1 dmb, 2 isb
    Clrex,
    Sys,      // dc/ic/tlbi...: imm = op1:CRn:CRm:op2 (14 bits), rd = Rt; generator handles dc zva and treats others as no-op
    Mrs, Msr, // rd = Rt, imm = 16-bit system register field (bits 20:5)
    MsrImm,   // pstate field write (op1:op2 in imm, CRm in amt)
    // ---- integer data processing ----
    Adr,      // rd, imm = absolute address (adr/adrp resolved against pc)
    AddSubImm,   // sf, sub: 0 add 1 sub, s (setflags), rd(sp unless s), rn(sp), imm = shifted immediate
    AddSubShift, // sf, sub, s, rd, rn, rm, shtype, amt
    AddSubExt,   // sf, sub, s, rd(sp unless s), rn(sp), rm, ext (option), amt (0..4)
    AddSubCarry, // sf, sub, s, rd, rn, rm
    LogicImm,    // sf, sub: 0 and 1 orr 2 eor 3 ands, rd(sp unless ands), rn, imm = decoded bitmask
    LogicShift,  // sf, sub: 0 and 1 orr 2 eor 3 ands, inv (N), rd, rn, rm, shtype, amt
    MovWide,     // sf, sub: 0 movn 2 movz 3 movk, rd, imm = imm16, amt = hw*16
    Bitfield,    // sf, sub: 0 sbfm 1 bfm 2 ubfm, rd, rn, amt = immr, imm = imms
    Extr,        // sf, rd, rn, rm, amt = imms (lsb)
    ShiftVar,    // sf, sub: shtype (lsl lsr asr ror), rd, rn, rm
    CondSel,     // sf, sub: 0 csel 1 csinc 2 csinv 3 csneg, cond, rd, rn, rm
    CondCmp,     // sf, sub: 0 ccmn 1 ccmp, cond, rn, rm or imm (imm_form), imm = nzcv
    Dp1,         // sf, sub: 0 rbit 1 rev16 2 rev32 3 rev(64 for sf) 4 clz 5 cls
    Dp2,         // sf, sub: 0 udiv 1 sdiv, rd, rn, rm
    Crc32,       // sub: size (0..3), c = castagnoli, rd, rn, rm
    Dp3,         // sub: 0 madd 1 msub 2 smaddl 3 smsubl 4 smulh 5 umaddl 6 umsubl 7 umulh, rd rn rm ra
    // ---- loads and stores ----
    LdStImm,     // rd = Rt, rn (sp), size (log2 bytes 0..4), vec, load, sgn (sign-extend), sf64 (sign-extend into 64), mode: 0 offset 1 post 2 pre, imm = offset
    LdStReg,     // as LdStImm with register offset: rm, ext (option), amt (shift amount)
    LdStPair,    // rd = Rt, ra = Rt2, rn, size (log2 4 bytes... 2,3,4 for gp/vec), vec, load, sgn (ldpsw), mode, imm = offset
    LdLit,       // rd, size, vec, sgn (ldrsw), imm = absolute address, sub = 1 prfm
    LdStExcl,    // rd = Rt, rn, rm = Rs, ra = Rt2, size, load, excl (exclusive), acq, rel, pair
    Cas,         // rd = Rt, rn, rm = Rs, size, acq (A), rel (R), pair (casp)
    Atomic,      // rd = Rt, rn, rm = Rs, size, acq, rel, sub: 0 add 1 clr 2 eor 3 set 4 smax 5 smin 6 umax 7 umin 8 swp
    Prefetch,
    // ---- scalar floating point ----
    FpMovImm,    // ftype, rd, imm = decoded value bits (for the type)
    FpMov,       // rd, rn (same type) -- fmov vd, vn
    Fp1,         // sub: 1 fabs 2 fneg 3 fsqrt 4.. (see decoder) , ftype, rd, rn ; Fcvt uses ftype/opc
    FpCvtPrec,   // fcvt: ftype = source type, opc = dest type
    FpRint,      // sub: 0 n 1 p 2 m 3 z 4 a 5 x(current, inexact) 6 i(current); ftype
    Fp2,         // sub: 0 fmul 1 fdiv 2 fadd 3 fsub 4 fmax 5 fmin 6 fmaxnm 7 fminnm 8 fnmul
    Fp3,         // sub: 0 fmadd 1 fmsub 2 fnmadd 3 fnmsub, rd rn rm ra
    FpCmp,       // ftype, rn, rm (or zero: sub=1), sig (fcmpe)
    FpCCmp,      // ftype, rn, rm, cond, imm = nzcv, sig
    FpCSel,      // ftype, rd rn rm cond
    FpToInt,     // sf, ftype, sub: rounding 0 n 1 p 2 m 3 z 4 a ; sgn (1 unsigned) ; fbits (fixed: 64 - scale) ; fixed
    IntToFp,     // sf, ftype, sgn (1 = ucvtf), fbits, fixed
    FmovGp,      // fmov between general and fp: sub: 0 w<-s 1 s<-w 2 x<-d 3 d<-x 4 x<-v.d[1] 5 v.d[1]<-x; rd, rn
    // ---- Advanced SIMD (vector and scalar forms; `scalar` selects the scalar encoding) ----
    VThreeSame, VThreeDiff, VTwoMisc, VAcross, VPairScalar, VCopy, VModImm, VShiftImm, VIndexed,
    VPermute, VExt, VTbl, VLdStMulti, VLdStSingle, VCrypto,
};

struct Insn {
    Op       op = Op::Undef;
    uint32_t word = 0;
    uint64_t pc = 0;
    uint8_t  sf = 0, rd = 0, rn = 0, rm = 0, ra = 0;
    uint8_t  sub = 0, s = 0, shtype = 0, ext = 0, amt = 0, cond = 0;
    uint8_t  size = 0, ftype = 0, opc = 0;
    uint8_t  vec = 0, load = 0, sgn = 0, sf64 = 0, mode = 0;
    uint8_t  excl = 0, acq = 0, rel = 0, pair = 0, inv = 0, sig = 0, fixed = 0, imm_form = 0;
    uint8_t  q = 0, u = 0, scalar = 0, opcode = 0, rd_sp = 0, rn_sp = 0;
    uint8_t  fbits = 0;
    int64_t  imm = 0;
    int32_t  aux = 0;      // SIMD: extra field (imm5/immh:immb/cmode/index ...), see decoder
    int32_t  aux2 = 0;
};

// Decode one instruction word located at `pc`.
Insn decode(uint32_t word, uint64_t pc);

// Short class name for diagnostics ("AddSubImm"), and a one-line description with fields.
const char* op_name(Op op);
std::string describe(const Insn& i);

// Does control never fall through to the next instruction?
bool ends_block(const Insn& i);
// Decode a bitmask immediate (N:immr:imms). Returns false if reserved.
bool decode_bitmask(unsigned N, unsigned immr, unsigned imms, unsigned datasize, uint64_t& out);

} // namespace a64
