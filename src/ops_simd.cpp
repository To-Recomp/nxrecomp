// Advanced SIMD (NEON) semantics for generated code. Each entry point mirrors one encoding class;
// the generator passes the decoded fields as constants. Written lane-wise on 64-bit intermediates.
#include "nxrt/ops.hpp"
#include <cstdio>
#include <cstdlib>

namespace nxrt::ops {
namespace {

using i64 = int64_t; using u64 = uint64_t;

[[noreturn]] void bad(const char* what, uint32_t w) { fatal(what, w); }

inline u64 lmask(unsigned bits) { return bits >= 64 ? ~0ull : ((1ull << bits) - 1); }
inline u64 getu(const V128& v, unsigned esz, unsigned i) {   // esz in bytes
    switch (esz) {
    case 1: return v.u8[i]; case 2: return v.u16[i]; case 4: return v.u32[i]; default: return v.u64[i];
    }
}
inline void setu(V128& v, unsigned esz, unsigned i, u64 x) {
    switch (esz) {
    case 1: v.u8[i] = uint8_t(x); break; case 2: v.u16[i] = uint16_t(x); break;
    case 4: v.u32[i] = uint32_t(x); break; default: v.u64[i] = x; break;
    }
}
inline i64 sx(u64 x, unsigned bits) { return bits >= 64 ? i64(x) : i64(x << (64 - bits)) >> (64 - bits); }
inline i64 gets(const V128& v, unsigned esz, unsigned i) { return sx(getu(v, esz, i), esz * 8); }

inline i64 smin_of(unsigned bits) { return bits >= 64 ? INT64_MIN : -(i64(1) << (bits - 1)); }
inline i64 smax_of(unsigned bits) { return bits >= 64 ? INT64_MAX : (i64(1) << (bits - 1)) - 1; }

// saturating helpers (result as raw lane bits); QC set through `qc`
struct Sat {
    Ctx& c;
    void flag() { fp_qc(c); }
    // exact signed value (fits i64 when bits<=32 callers) -> clamp
    u64 clamp_s(i64 v, unsigned bits) {
        if (v > smax_of(bits)) { flag(); return u64(smax_of(bits)) & lmask(bits); }
        if (v < smin_of(bits)) { flag(); return u64(smin_of(bits)) & lmask(bits); }
        return u64(v) & lmask(bits);
    }
    u64 clamp_u(u64 v, unsigned bits) {      // unsigned value saturate
        if (v > lmask(bits)) { flag(); return lmask(bits); }
        return v;
    }
    u64 add_s(i64 a, i64 b, unsigned bits) {
        if (bits == 64) {
            i64 s = i64(u64(a) + u64(b));
            if (((a ^ s) & (b ^ s)) < 0) { flag(); return a < 0 ? u64(INT64_MIN) : u64(INT64_MAX); }
            return u64(s);
        }
        return clamp_s(a + b, bits);
    }
    u64 sub_s(i64 a, i64 b, unsigned bits) {
        if (bits == 64) {
            i64 s = i64(u64(a) - u64(b));
            if (((a ^ b) & (a ^ s)) < 0) { flag(); return a < 0 ? u64(INT64_MIN) : u64(INT64_MAX); }
            return u64(s);
        }
        return clamp_s(a - b, bits);
    }
    u64 add_u(u64 a, u64 b, unsigned bits) {
        if (bits == 64) { u64 s = a + b; if (s < a) { flag(); return ~0ull; } return s; }
        return clamp_u(a + b, bits);
    }
    u64 sub_u(u64 a, u64 b, unsigned bits) {
        if (a < b) { flag(); return 0; }
        return a - b;
    }
};

// shift right with rounding; amount >= 1
inline u64 rshr_u(u64 x, unsigned sh, bool round) {
    if (sh >= 64) return round && sh == 64 ? (x >> 63) : 0;
    u64 r = x >> sh;
    if (round) r += (x >> (sh - 1)) & 1;
    return r;
}
inline i64 rshr_s(i64 x, unsigned sh, bool round) {
    if (sh >= 64) return round ? 0 : (x < 0 ? -1 : 0);
    i64 r = x >> sh;
    if (round) r += (x >> (sh - 1)) & 1;
    return r;
}

struct Frame {      // operand set of a vector operation
    V128 n, m, d, r;
    unsigned bytes;   // 8 or 16 (datasize), 0 lanes beyond are zero
};

inline void put(Ctx& c, unsigned rd, const V128& r) { c.v[rd] = r; }

template <class F> inline F lane_f(const V128& v, unsigned i);
template <> inline float  lane_f<float>(const V128& v, unsigned i) { return v.f32[i]; }
template <> inline double lane_f<double>(const V128& v, unsigned i) { return v.f64[i]; }
template <class F> inline void set_f(V128& v, unsigned i, F f);
template <> inline void set_f<float>(V128& v, unsigned i, float f) { v.f32[i] = f; }
template <> inline void set_f<double>(V128& v, unsigned i, double f) { v.f64[i] = f; }

template <class F> inline u64 fmask(F r) { return sizeof(F) == 4 ? u64(0xFFFFFFFFu) : ~0ull; }

// ---- FP vector lane operations ----------------------------------------------------------------
template <class F> void fp_three_same(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    const unsigned esz = sizeof(F);
    const unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
    const bool hi = size >> 1;
    V128 n = c.v[rn], m = c.v[rm], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    using U = typename FpT<F>::U;
    auto cmpmask = [&](bool t) { return t ? U(~U(0)) : U(0); };
    auto put_l = [&](unsigned i, F v) { set_f<F>(r, i, v); };
    auto put_u = [&](unsigned i, U v) { set_f<F>(r, i, ffrom<F>(v)); };
    unsigned sel = (u << 5) | opcode;
    // pairwise ops draw from n:m
    auto pair_src = [&](unsigned i) -> F { unsigned half = total; unsigned j = i * 2; return j < half ? lane_f<F>(n, j) : lane_f<F>(m, j - half); };
    auto pair_src2 = [&](unsigned i) -> F { unsigned half = total; unsigned j = i * 2 + 1; return j < half ? lane_f<F>(n, j) : lane_f<F>(m, j - half); };
    for (unsigned i = 0; i < total; ++i) {
        F a = lane_f<F>(n, i), b = lane_f<F>(m, i), dd = lane_f<F>(d, i);
        switch (sel) {
        case 0x18: put_l(i, hi ? fp_min<F>(c, a, b, true) : fp_max<F>(c, a, b, true)); break;
        case 0x19: put_l(i, fp_muladd<F>(c, dd, hi ? fp_neg(a) : a, b)); break;
        case 0x1A: put_l(i, hi ? fp_sub<F>(c, a, b) : fp_add<F>(c, a, b)); break;
        case 0x1B: {        // fmulx
            if ((std::isinf(a) && b == 0) || (a == 0 && std::isinf(b))) { F two = F(2.0); put_l(i, (std::signbit(a) != std::signbit(b)) ? -two : two); }
            else put_l(i, fp_mul<F>(c, a, b));
            break;
        }
        case 0x1C: if (hi) bad("fcmeq reserved", w); put_u(i, cmpmask(!std::isnan(a) && !std::isnan(b) && a == b)); if (is_snan(a) || is_snan(b)) fp_ioc(c); break;
        case 0x1E: put_l(i, hi ? fp_min<F>(c, a, b, false) : fp_max<F>(c, a, b, false)); break;
        case 0x1F: put_l(i, hi ? fp_rsqrts<F>(c, a, b) : fp_recps<F>(c, a, b)); break;
        case 0x38: if (i * 2 >= total * 2) break; put_l(i, hi ? fp_min<F>(c, pair_src(i), pair_src2(i), true) : fp_max<F>(c, pair_src(i), pair_src2(i), true)); break;
        case 0x3A:
            if (hi) put_l(i, fp_abs(fp_sub<F>(c, a, b)));
            else put_l(i, fp_add<F>(c, pair_src(i), pair_src2(i)));
            break;
        case 0x3B: put_l(i, fp_mul<F>(c, a, b)); break;
        case 0x3C: if (hi) put_u(i, cmpmask(!std::isnan(a) && !std::isnan(b) && a > b)); else put_u(i, cmpmask(!std::isnan(a) && !std::isnan(b) && a >= b)); if (is_snan(a)||is_snan(b)||std::isnan(a)||std::isnan(b)) fp_ioc(c); break;
        case 0x3D: { F aa = fp_abs(a), bb = fp_abs(b); put_u(i, cmpmask(!std::isnan(a) && !std::isnan(b) && (hi ? aa > bb : aa >= bb))); if (std::isnan(a) || std::isnan(b)) fp_ioc(c); break; }
        case 0x3E: put_l(i, hi ? fp_min<F>(c, pair_src(i), pair_src2(i), false) : fp_max<F>(c, pair_src(i), pair_src2(i), false)); break;
        case 0x3F: put_l(i, fp_div<F>(c, a, b)); break;
        default: bad("unsupported FP three-same", w);
        }
    }
    (void)w;     put(c, rd, r);
}

// ---- integer lane operations -------------------------------------------------------------------
void int_three_same(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    const unsigned esz = 1u << size, bits = esz * 8;
    const unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
    V128 n = c.v[rn], m = c.v[rm], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    Sat S{c};
    const u64 mk = lmask(bits);
    if (opcode == 3) {      // logical
        V128 x{};
        unsigned sel = (u << 2) | size;
        for (int k = 0; k < 2; ++k) {
            u64 a = n.u64[k], b = m.u64[k], dd = d.u64[k], res;
            switch (sel) {
            case 0: res = a & b; break; case 1: res = a & ~b; break; case 2: res = a | b; break; case 3: res = a | ~b; break;
            case 4: res = a ^ b; break; case 5: res = (a & dd) | (b & ~dd); break;       // bsl: d selects n else m
            case 6: res = (a & b) | (dd & ~b); break;                                      // bit: insert n where m set
            default: res = (a & ~b) | (dd & b); break;                                     // bif: insert n where m clear
            }
            // bsl = (d & n) | (~d & m); with a = n, b = m
            if (sel == 5) res = (dd & a) | (~dd & b);
            if (sel == 6) res = (a & b) | (dd & ~b);
            if (sel == 7) res = (a & ~b) | (dd & b);
            x.u64[k] = res;
        }
        if (!q) x.u64[1] = 0;
        put(c, rd, x);
        return;
    }
    if (scalar && size != 3 && !(opcode == 1 || opcode == 5 || opcode == 9 || opcode == 11 || opcode == 22)) bad("scalar three-same size", w);
    if (opcode == 23 && !u) {            // addp: pairs from n:m
        unsigned t = total;
        for (unsigned i = 0; i < t; ++i) {
            unsigned j = i * 2;
            u64 a = j < t ? getu(n, esz, j) : getu(m, esz, j - t);
            u64 b = j + 1 < t ? getu(n, esz, j + 1) : getu(m, esz, j + 1 - t);
            setu(r, esz, i, (a + b) & mk);
        }
        put(c, rd, r); return;
    }
    if ((opcode == 20 || opcode == 21) ) {   // smaxp/sminp/umaxp/uminp
        unsigned t = total;
        for (unsigned i = 0; i < t; ++i) {
            unsigned j = i * 2;
            auto sel_lane = [&](unsigned k) -> u64 { return k < t ? getu(n, esz, k) : getu(m, esz, k - t); };
            u64 a = sel_lane(j), b = sel_lane(j + 1), res;
            if (u) res = opcode == 20 ? (a > b ? a : b) : (a < b ? a : b);
            else { i64 sa = sx(a, bits), sb = sx(b, bits); res = u64(opcode == 20 ? (sa > sb ? sa : sb) : (sa < sb ? sa : sb)) & mk; }
            setu(r, esz, i, res);
        }
        put(c, rd, r); return;
    }
    if (opcode == 19 && u) {             // pmul (8-bit)
        if (size != 0) bad("pmul size", w);
        for (unsigned i = 0; i < total; ++i) {
            unsigned a = n.u8[i], b = m.u8[i], p = 0;
            for (int k = 0; k < 8; ++k) if ((b >> k) & 1) p ^= a << k;
            r.u8[i] = uint8_t(p);
        }
        put(c, rd, r); return;
    }
    for (unsigned i = 0; i < total; ++i) {
        u64 a = getu(n, esz, i), b = getu(m, esz, i), dd = getu(d, esz, i), res = 0;
        i64 sa = sx(a, bits), sb = sx(b, bits);
        unsigned sel = (u << 5) | opcode;
        switch (sel) {
        case 0x00: res = u64((sa >> 1) + (sb >> 1) + (sa & sb & 1)) & mk; break;                     // shadd
        case 0x20: res = ((a >> 1) + (b >> 1) + (a & b & 1)) & mk; break;                             // uhadd
        case 0x01: res = S.add_s(sa, sb, bits); break;                                                // sqadd
        case 0x21: res = S.add_u(a, b, bits); break;                                                  // uqadd
        case 0x02: res = u64((sa >> 1) + (sb >> 1) + ((sa | sb) & 1)) & mk; break;                    // srhadd
        case 0x22: res = ((a >> 1) + (b >> 1) + ((a | b) & 1)) & mk; break;                           // urhadd
        case 0x04: res = u64((sa >> 1) - (sb >> 1) - ((~sa & sb) & 1)) & mk; break;                   // shsub
        case 0x24: res = ((a >> 1) - (b >> 1) - ((~a & b) & 1)) & mk; break;                          // uhsub
        case 0x05: res = S.sub_s(sa, sb, bits); break;
        case 0x25: res = S.sub_u(a, b, bits); break;
        case 0x06: res = sa > sb ? mk : 0; break;                                                     // cmgt
        case 0x26: res = a > b ? mk : 0; break;                                                       // cmhi
        case 0x07: res = sa >= sb ? mk : 0; break;                                                    // cmge
        case 0x27: res = a >= b ? mk : 0; break;                                                      // cmhs
        case 0x08: case 0x28: case 0x09: case 0x29: case 0x0A: case 0x2A: case 0x0B: case 0x2B: {   // shifts by register
            int sh = int(int8_t(b & 0xFF));
            bool sat = (opcode & 3) == 1 || (opcode & 3) == 3, rnd = (opcode & 3) == 2 || (opcode & 3) == 3;
            if (u == 0) {
                if (sh >= 0) {
                    if (sat) {
                        if (sa == 0) res = 0;
                        else if (unsigned(sh) >= bits) res = S.clamp_s(sa > 0 ? i64(1) << 62 : -(i64(1) << 62), bits);
                        else if (bits == 64) { i64 t = i64(u64(sa) << sh); if ((t >> sh) != sa) { S.flag(); res = sa < 0 ? u64(INT64_MIN) : u64(INT64_MAX); } else res = u64(t); }
                        else res = S.clamp_s(sa << sh, bits);
                    } else res = unsigned(sh) >= bits ? 0 : u64(sa) << sh & mk;
                } else {
                    unsigned rs = unsigned(-sh);
                    res = u64(rshr_s(sa, rs > 64 ? 64 : rs, rnd)) & mk;
                }
            } else {
                if (sh >= 0) {
                    if (sat) {
                        if (a == 0) res = 0;
                        else if (unsigned(sh) >= bits) { S.flag(); res = mk; }
                        else if (bits == 64) { u64 t = a << sh; if ((t >> sh) != a) { S.flag(); res = ~0ull; } else res = t; }
                        else res = S.clamp_u(a << sh, bits);
                    } else res = unsigned(sh) >= bits ? 0 : (a << sh) & mk;
                } else {
                    unsigned rs = unsigned(-sh);
                    res = rshr_u(a, rs > 64 ? 64 : rs, rnd) & mk;
                }
            }
            break;
        }
        case 0x0C: res = u64(sa > sb ? sa : sb) & mk; break;
        case 0x2C: res = a > b ? a : b; break;
        case 0x0D: res = u64(sa < sb ? sa : sb) & mk; break;
        case 0x2D: res = a < b ? a : b; break;
        case 0x0E: res = u64(sa > sb ? sa - sb : sb - sa) & mk; break;
        case 0x2E: res = (a > b ? a - b : b - a) & mk; break;
        case 0x0F: res = (dd + u64(sa > sb ? sa - sb : sb - sa)) & mk; break;
        case 0x2F: res = (dd + (a > b ? a - b : b - a)) & mk; break;
        case 0x10: res = (a + b) & mk; break;
        case 0x30: res = (a - b) & mk; break;
        case 0x11: res = (a & b) ? mk : 0; break;                                                     // cmtst
        case 0x31: res = a == b ? mk : 0; break;                                                      // cmeq
        case 0x12: res = (dd + a * b) & mk; break;
        case 0x32: res = (dd - a * b) & mk; break;
        case 0x13: res = (a * b) & mk; break;
        case 0x16: case 0x36: {                                                                       // sqdmulh / sqrdmulh
            if (size == 0 || size == 3) bad("sqdmulh size", w);
            i64 p = sa * sb * 2;
            if (u) p += i64(1) << (bits - 1);
            i64 hi = p >> bits;
            if (sa == smin_of(bits) && sb == smin_of(bits)) { S.flag(); hi = smax_of(bits); }
            res = u64(hi) & mk;
            break;
        }
        default: bad("unsupported integer three-same", w);
        }
        setu(r, esz, i, res);
    }
    put(c, rd, r);
}

} // namespace

void simd_three_same(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    if (opcode >= 24) {
        if (scalar && (opcode == 0x1A || opcode == 0x1C) ) {}
        bool dbl = size & 1;
        if (dbl && !q && !scalar) bad("FP three-same: 2D with Q=0 reserved", w);
        if (dbl) fp_three_same<double>(c, scalar, q, u, size, opcode, rd, rn, rm, w);
        else fp_three_same<float>(c, scalar, q, u, size, opcode, rd, rn, rm, w);
        return;
    }
    if (scalar && size != 3 && opcode != 1 && opcode != 5 && opcode != 9 && opcode != 11 && opcode != 22) bad("scalar three-same size", w);
    if (!scalar && size == 3 && !q) {
        switch (opcode) { case 0: case 2: case 4: case 12: case 13: case 14: case 15: case 18: case 19: case 20: case 21: case 22: bad("D lane with Q=0", w); default: break; }
    }
    int_three_same(c, scalar, q, u, size, opcode, rd, rn, rm, w);
}

// ----------------------------------------------------------------------------------------------
// three different (widening / narrowing)
// ----------------------------------------------------------------------------------------------
void simd_three_diff(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    V128 n = c.v[rn], m = c.v[rm], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    Sat S{c};
    if (opcode == 14) {                       // pmull
        if (u) bad("pmull U", w);
        if (size == 0) {
            for (unsigned i = 0; i < 8; ++i) {
                unsigned a = n.u8[q ? i + 8 : i], b = m.u8[q ? i + 8 : i], p = 0;
                for (int k = 0; k < 8; ++k) if ((b >> k) & 1) p ^= a << k;
                r.u16[i] = uint16_t(p);
            }
        } else if (size == 3) {
            u64 a = n.u64[q], b = m.u64[q], lo = 0, hi = 0;
            for (int k = 0; k < 64; ++k) if ((b >> k) & 1) { lo ^= a << k; if (k) hi ^= a >> (64 - k); }
            r.u64[0] = lo; r.u64[1] = hi;
        } else bad("pmull size", w);
        put(c, rd, r);
        return;
    }
    if (size == 3) bad("three-different size 3", w);
    const unsigned esz = 1u << size, bits = esz * 8, wbits = bits * 2, wesz = esz * 2;
    const bool narrowing = opcode == 4 || opcode == 6;
    const unsigned total = scalar ? 1 : 8 / esz;
    if (narrowing) {
        const unsigned nl = 8 / esz;      // lanes in the narrow result half
        for (unsigned i = 0; i < nl; ++i) {
            u64 a = getu(n, wesz, i), b = getu(m, wesz, i), res;
            if (opcode == 4) res = a + b; else res = a - b;
            if (u) res += u64(1) << (bits - 1);
            res = (res & lmask(wbits)) >> bits;
            setu(r, esz, i + (q ? nl : 0), res & lmask(bits));
        }
        if (q) { r.u64[0] = d.u64[0]; } else { /* upper cleared */ }
        put(c, rd, r);
        return;
    }
    const unsigned base = q ? 8 / esz : 0;      // source lane offset for the "2" forms
    if (scalar) { }
    for (unsigned i = 0; i < total; ++i) {
        unsigned si = scalar ? 0 : i + base;
        u64 a = getu(n, esz, si), b = getu(m, esz, si);
        i64 sa = sx(a, bits), sb = sx(b, bits);
        u64 wa = u ? a : u64(sa), wb = u ? b : u64(sb);        // widened (sign/zero extended to 64)
        u64 acc = getu(d, wesz, i), res = 0, wm = lmask(wbits);
        switch (opcode) {
        case 0: res = wa + wb; break;
        case 1: { u64 x = getu(n, wesz, i); res = (x + wb); (void)wa; break; }       // addw: n is wide
        case 2: res = wa - wb; break;
        case 3: { u64 x = getu(n, wesz, i); res = x - wb; break; }
        case 5: { u64 diff = u ? (a > b ? a - b : b - a) : u64(sa > sb ? sa - sb : sb - sa); res = acc + diff; break; }
        case 7: res = u ? (a > b ? a - b : b - a) : u64(sa > sb ? sa - sb : sb - sa); break;
        case 8: res = acc + (u ? a * b : u64(sa * sb)); break;
        case 10: res = acc - (u ? a * b : u64(sa * sb)); break;
        case 12: res = u ? a * b : u64(sa * sb); break;
        case 9: case 11: case 13: {            // sqdmlal / sqdmlsl / sqdmull
            if (u || size == 0) bad("sqdmull U/size", w);
            i64 p = sa * sb;
            u64 prod;
            if (p == (i64(1) << (wbits - 2)) && false) {}
            if (sa == smin_of(bits) && sb == smin_of(bits)) { S.flag(); prod = u64(smax_of(wbits)); }
            else prod = u64(p * 2);
            i64 sp = sx(prod, wbits), sacc = sx(acc, wbits);
            if (opcode == 13) res = prod;
            else if (opcode == 9) res = S.add_s(sacc, sp, wbits);
            else res = S.sub_s(sacc, sp, wbits);
            break;
        }
        default: bad("unsupported three-different", w);
        }
        setu(r, wesz, i, res & wm);
    }
    put(c, rd, r);
}

// ----------------------------------------------------------------------------------------------
// two-register miscellaneous
// ----------------------------------------------------------------------------------------------
namespace {
template <class F> F frecpx(Ctx& c, F a) {
    using U = typename FpT<F>::U;
    F r; if (nan1(c, a, r)) return r;
    constexpr unsigned fb = sizeof(F) == 4 ? 23 : 52, eb = sizeof(F) == 4 ? 8 : 11;
    U b = fbits(a), sign = b & FpT<F>::sign, ex = (b >> fb) & ((U(1) << eb) - 1);
    U res = ex == 0 ? U(((U(1) << eb) - 2) << fb) : U(((~ex) & ((U(1) << eb) - 1)) << fb);
    return ffrom<F>(U(sign | res));
}
template <class F> void fp_two_misc(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w) {
    const unsigned esz = sizeof(F);
    const unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
    const bool hi = size >> 1;
    V128 n = c.v[rn], r{};
    r.u64[0] = r.u64[1] = 0;
    using U = typename FpT<F>::U;
    const unsigned bitsw = esz * 8;
    for (unsigned i = 0; i < total; ++i) {
        F a = lane_f<F>(n, i);
        unsigned sel = (u << 5) | opcode;
        auto put_l = [&](F v) { set_f<F>(r, i, v); };
        auto put_m = [&](bool t) { set_f<F>(r, i, ffrom<F>(t ? U(~U(0)) : U(0))); };
        auto cvt = [&](unsigned mode) {
            u64 v = fp_to_int<F>(c, a, mode, u, bitsw, 0);
            setu(r, esz, i, v & lmask(bitsw));
        };
        switch (sel) {
        case 0x18: put_l(fp_round_int<F>(c, a, hi ? 1 : 0, false)); break;        // frintn/p
        case 0x19: put_l(fp_round_int<F>(c, a, hi ? 3 : 2, false)); break;        // frintm/z
        case 0x38: if (hi) bad("frinta size", w); put_l(fp_round_int<F>(c, a, 4, false)); break;
        case 0x39: put_l(fp_round_int<F>(c, a, 6 - (hi ? 0 : 1), !hi)); break;    // frintx(exact, current) / frinti
        case 0x1A: cvt(hi ? 1 : 0); break;                                         // fcvtns/ps
        case 0x3A: cvt(hi ? 1 : 0); break;                                         // fcvtnu/pu
        case 0x1B: cvt(hi ? 3 : 2); break;                                         // fcvtms/zs
        case 0x3B: cvt(hi ? 3 : 2); break;
        case 0x1C: case 0x3C: if (hi) bad("urecpe handled elsewhere", w); cvt(4); break;      // fcvtas/au
        case 0x1D: case 0x3D:
            if (!hi) put_l(int_to_fp<F>(c, getu(n, esz, i), u, esz == 8, 0));       // scvtf/ucvtf (integer lanes); sign handled below
            else put_l(sizeof(F) == 4 ? ffrom<F>(U(u ? frsqrte32(c, uint32_t(fbits(a))) : frecpe32(c, uint32_t(fbits(a))))) : ffrom<F>(U(u ? frsqrte64(c, uint64_t(fbits(a))) : frecpe64(c, uint64_t(fbits(a))))));
            if (!hi && !u) {   // scvtf: signed lanes
                u64 raw = getu(n, esz, i);
                set_f<F>(r, i, int_to_fp<F>(c, raw, false, esz == 8, 0));
            }
            break;
        case 0x0C: if (!hi) bad("fcmgt0 size", w); put_m(!std::isnan(a) && a > 0); if (std::isnan(a)) fp_ioc(c); break;
        case 0x0D: if (!hi) bad("fcmeq0 size", w); put_m(!std::isnan(a) && a == 0); if (is_snan(a)) fp_ioc(c); break;
        case 0x0E: if (!hi) bad("fcmlt0 size", w); put_m(!std::isnan(a) && a < 0); if (std::isnan(a)) fp_ioc(c); break;
        case 0x2C: if (!hi) bad("fcmge0 size", w); put_m(!std::isnan(a) && a >= 0); if (std::isnan(a)) fp_ioc(c); break;
        case 0x2D: if (!hi) bad("fcmle0 size", w); put_m(!std::isnan(a) && a <= 0); if (std::isnan(a)) fp_ioc(c); break;
        case 0x0F: if (!hi) bad("fabs size", w); put_l(fp_abs(a)); break;
        case 0x2F: if (!hi) bad("fneg size", w); put_l(fp_neg(a)); break;
        case 0x3F: if (!hi) bad("fsqrt size", w); put_l(fp_sqrt<F>(c, a)); break;
        case 0x1F: if (!hi) bad("frecpx size", w); put_l(frecpx<F>(c, a)); break;
        default: bad("unsupported FP two-misc", w);
        }
    }
    put(c, rd, r);
}
} // namespace

void simd_two_misc(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w) {
    V128 n = c.v[rn], r{};
    r.u64[0] = r.u64[1] = 0;
    Sat S{c};
    // ---- conversions between precisions and unsigned estimates (special layouts) ----
    if (opcode == 22 || opcode == 23) {      // fcvtn(2) / fcvtl(2) / fcvtxn
        bool dbl = size & 1;
        if (opcode == 23) {                   // fcvtl: narrow -> wide, uses lower or upper (Q) half
            if (u) bad("fcvtl U", w);
            unsigned lanes = dbl ? 2 : 4;
            for (unsigned i = 0; i < lanes; ++i) {
                unsigned si = i + (q ? lanes : 0);
                if (dbl) { float f = n.f32[si]; uint64_t b = fcvt_prec(c, std::bit_cast<uint32_t>(f), 0, 1); r.u64[i] = b; }
                else r.u32[i] = uint32_t(fcvt_prec(c, n.u16[si], 3, 0));
            }
            put(c, rd, r); return;
        }
        unsigned lanes = scalar ? 1 : (dbl ? 2 : 4);
        V128 d = c.v[rd];
        for (unsigned i = 0; i < lanes; ++i) {
            if (dbl) {
                double f = fz_in(c, n.f64[i]);
                uint32_t b;
                if (u) {                          // fcvtxn: round to odd
                    if (std::isnan(f) || std::isinf(f)) b = uint32_t(fcvt_prec(c, std::bit_cast<uint64_t>(f), 1, 0));
                    else {
                        float t = float(f);
                        // round-to-odd: if inexact choose odd mantissa
                        if (double(t) != f) {
                            uint32_t tb = std::bit_cast<uint32_t>(t);
                            // compute truncation toward zero
                            float tz = (std::fabs(double(t)) > std::fabs(f)) ? std::nextafter(t, 0.0f) : t;
                            tb = std::bit_cast<uint32_t>(tz);
                            tb |= 1;
                            c.fpsr |= 0x10;
                            b = tb;
                        } else b = std::bit_cast<uint32_t>(t);
                    }
                } else b = uint32_t(fcvt_prec(c, std::bit_cast<uint64_t>(f), 1, 0));
                r.u32[i + (q && !scalar ? 2 : 0)] = b;
            } else {
                r.u16[i + (q ? 4 : 0)] = uint16_t(fcvt_prec(c, n.u32[i], 0, 3));
            }
        }
        if (q && !scalar) r.u64[0] = d.u64[0];
        put(c, rd, r); return;
    }
    if (opcode >= 24 || (opcode >= 12 && opcode <= 15 && (size >> 1))) {
        if (opcode == 28 && (size >> 1)) {          // urecpe (U=0) / ursqrte (U=1): 32-bit integer lanes
            unsigned total = q ? 4 : 2;
            for (unsigned i = 0; i < total; ++i) {
                uint32_t op = n.u32[i];
                if (!u) {     // URECPE
                    if (!(op & 0x80000000u)) { r.u32[i] = 0xFFFFFFFFu; continue; }
                    uint32_t scaled = (op >> 23) & 0x1FF;
                    int a = int(scaled) * 2 + 1; int b = (1 << 19) / a; int est = (b + 1) / 2;
                    r.u32[i] = uint32_t(est & 0xFF) << 23 | 0x80000000u;
                } else {      // URSQRTE
                    if (!(op & 0xC0000000u)) { r.u32[i] = 0xFFFFFFFFu; continue; }
                    int a = int((op >> 23) & 0x1FF);
                    if (a < 256) a = a * 2 + 1; else { a = (a >> 1) << 1; a = (a + 1) * 2; }
                    int64_t b = 512; while (int64_t(a) * (b + 1) * (b + 1) < (1ll << 28)) ++b;
                    int est = int((b + 1) / 2);
                    r.u32[i] = uint32_t(est & 0xFF) << 23 | 0x80000000u;
                }
            }
            put(c, rd, r); return;
        }
        bool dbl = size & 1;
        if (dbl && !q && !scalar) bad("FP two-misc 2D with Q=0", w);
        if (dbl) fp_two_misc<double>(c, scalar, q, u, size, opcode, rd, rn, w);
        else fp_two_misc<float>(c, scalar, q, u, size, opcode, rd, rn, w);
        return;
    }
    const unsigned esz = 1u << size, bits = esz * 8;
    unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
    V128 d = c.v[rd];
    unsigned sel = (u << 5) | opcode;
    // narrowing family
    if (opcode == 18 || opcode == 20) {
        if (size == 3) bad("narrow size", w);
        const unsigned wesz = esz * 2, wbits = wesz * 8;
        unsigned nl = scalar ? 1 : 8 / esz;
        for (unsigned i = 0; i < nl; ++i) {
            u64 x = getu(n, wesz, i), res;
            i64 sxv = sx(x, wbits);
            if (opcode == 18 && !u) res = x & lmask(bits);                                       // xtn
            else if (opcode == 18) {                                                              // sqxtun
                if (sxv < 0) { S.flag(); res = 0; } else res = S.clamp_u(u64(sxv), bits);
            } else if (!u) res = S.clamp_s(sxv, bits);                                            // sqxtn
            else res = S.clamp_u(x, bits);                                                        // uqxtn
            setu(r, esz, scalar ? 0 : i + (q ? nl : 0), res);
        }
        if (q && !scalar) r.u64[0] = d.u64[0];
        put(c, rd, r); return;
    }
    if (sel == 0x33) {                       // shll/shll2
        unsigned nl = 8 / esz, wesz = esz * 2;
        for (unsigned i = 0; i < nl; ++i) setu(r, wesz, i, getu(n, esz, i + (q ? nl : 0)) << bits);
        put(c, rd, r); return;
    }
    if (opcode == 2 || opcode == 6) {        // saddlp/uaddlp/sadalp/uadalp
        if (size == 3) bad("addlp size", w);
        unsigned wesz = esz * 2, wbits = wesz * 8, nl = (q ? 16 : 8) / wesz;
        for (unsigned i = 0; i < nl; ++i) {
            u64 a = getu(n, esz, 2 * i), b = getu(n, esz, 2 * i + 1), res;
            if (u) res = a + b; else res = u64(sx(a, bits) + sx(b, bits));
            if (opcode == 6) res += getu(d, wesz, i);
            setu(r, wesz, i, res & lmask(wbits));
        }
        put(c, rd, r); return;
    }
    if (opcode <= 1 && (sel == 0x00 || sel == 0x01 || sel == 0x20)) {   // rev64 / rev16 / rev32
        unsigned grp = sel == 0x00 ? 8 : sel == 0x20 ? 4 : 2;           // group size in bytes: rev64=8, rev32=4, rev16=2
        if (esz >= grp) bad("rev size", w);
        unsigned nb = q ? 16 : 8;
        for (unsigned g = 0; g < nb; g += grp)
            for (unsigned e = 0; e < grp; e += esz)
                for (unsigned b = 0; b < esz; ++b) r.u8[g + (grp - esz - e) + b] = n.u8[g + e + b];
        put(c, rd, r); return;
    }
    if (sel == 0x05) {                       // cnt
        if (size != 0) bad("cnt size", w);
        for (unsigned i = 0; i < (q ? 16u : 8u); ++i) r.u8[i] = uint8_t(popcnt64(n.u8[i]));
        put(c, rd, r); return;
    }
    if (sel == 0x25) {                       // not / rbit
        if (size == 0) { r.u64[0] = ~n.u64[0]; r.u64[1] = q ? ~n.u64[1] : 0; }
        else if (size == 1) { for (unsigned i = 0; i < (q ? 16u : 8u); ++i) { uint8_t x = n.u8[i], y = 0; for (int k = 0; k < 8; ++k) y = uint8_t((y << 1) | ((x >> k) & 1)); r.u8[i] = y; } }
        else bad("not/rbit size", w);
        if (!q) r.u64[1] = 0;
        put(c, rd, r); return;
    }
    if (scalar && size != 3 && !(sel == 0x03 || sel == 0x23 || sel == 0x07 || sel == 0x27 )) bad("scalar two-misc size", w);
    for (unsigned i = 0; i < total; ++i) {
        u64 a = getu(n, esz, i), dd = getu(d, esz, i), res = 0;
        i64 sa = sx(a, bits);
        switch (sel) {
        case 0x03: {   // suqadd: signed accumulator d + unsigned a
            i64 sd = sx(dd, bits);
            if (bits == 64) { u64 s = u64(sd) + a; bool ov = (sd >= 0 && s < a) ? false : false; (void)ov;
                // sd + (unsigned a): saturate to INT64_MAX
                if (sd >= 0) { u64 t = u64(sd) + a; if (t < a || t > u64(INT64_MAX)) { S.flag(); res = u64(INT64_MAX); } else res = t; }
                else { res = u64(sd) + a; } }
            else res = S.clamp_s(sd + i64(a), bits);
            break;
        }
        case 0x23: {   // usqadd: unsigned accumulator d + signed a
            if (bits == 64) {
                if (sa >= 0) { u64 t = dd + u64(sa); if (t < dd) { S.flag(); res = ~0ull; } else res = t; }
                else { u64 m = u64(-(sa + 1)) + 1; if (dd < m) { S.flag(); res = 0; } else res = dd - m; }
            } else {
                i64 t = i64(dd) + sa;
                if (t < 0) { S.flag(); res = 0; } else res = S.clamp_u(u64(t), bits);
            }
            break;
        }
        case 0x04: { unsigned cnt = 0; u64 x = u64(sa ^ (sa >> 1)) & lmask(bits); for (int k = int(bits) - 1; k >= 0 && !((x >> k) & 1); --k) ++cnt; res = cnt - 1; break; }  // cls
        case 0x24: { unsigned cnt = 0; for (int k = int(bits) - 1; k >= 0 && !((a >> k) & 1); --k) ++cnt; res = cnt; break; }  // clz
        case 0x07: res = (sa == smin_of(bits)) ? (S.flag(), u64(smax_of(bits))) : u64(sa < 0 ? -sa : sa); res &= lmask(bits); break;   // sqabs
        case 0x27: res = (sa == smin_of(bits)) ? (S.flag(), u64(smax_of(bits))) : u64(-sa); res &= lmask(bits); break;                // sqneg
        case 0x08: res = sa > 0 ? lmask(bits) : 0; break;
        case 0x09: res = sa == 0 ? lmask(bits) : 0; break;
        case 0x0A: res = sa < 0 ? lmask(bits) : 0; break;
        case 0x0B: res = u64(sa < 0 ? 0 - u64(sa) : u64(sa)) & lmask(bits); break;      // abs
        case 0x28: res = sa >= 0 ? lmask(bits) : 0; break;
        case 0x29: res = sa <= 0 ? lmask(bits) : 0; break;
        case 0x2B: res = (0 - a) & lmask(bits); break;                                  // neg
        default: bad("unsupported two-misc", w);
        }
        setu(r, esz, i, res);
    }
    put(c, rd, r);
}

// ----------------------------------------------------------------------------------------------
// across lanes / scalar pairwise
// ----------------------------------------------------------------------------------------------
void simd_across(Ctx& c, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w) {
    V128 n = c.v[rn], r{};
    r.u64[0] = r.u64[1] = 0;
    if (opcode == 12 || opcode == 15) {       // fmaxnmv/fminnmv/fmaxv/fminv (4S only)
        if (!u || !q || (size & 1)) bad("FP across form", w);
        bool mn = size >> 1, num = opcode == 12;
        float acc = n.f32[0];
        // reduction tree as in the ARM pseudocode: ((l0 op l1) op (l2 op l3))
        auto op = [&](float a, float b) { return mn ? fp_min<float>(c, a, b, num) : fp_max<float>(c, a, b, num); };
        float x = op(n.f32[0], n.f32[1]), y = op(n.f32[2], n.f32[3]);
        acc = op(x, y);
        r.f32[0] = acc;
        put(c, rd, r); return;
    }
    const unsigned esz = 1u << size, bits = esz * 8;
    const unsigned total = (q ? 16 : 8) / esz;
    if (size == 3 || (size == 2 && !q)) bad("across size", w);
    u64 acc = 0; i64 sacc = 0;
    bool first = true;
    for (unsigned i = 0; i < total; ++i) {
        u64 a = getu(n, esz, i); i64 sa = sx(a, bits);
        switch (opcode) {
        case 3: acc += u ? a : u64(sa); break;                                    // saddlv/uaddlv (wide)
        case 26: if (first) { acc = a; sacc = sa; } else { if (u) acc = a < acc ? a : acc; else sacc = sa < sacc ? sa : sacc; } break;
        case 10: if (first) { acc = a; sacc = sa; } else { if (u) acc = a > acc ? a : acc; else sacc = sa > sacc ? sa : sacc; } break;
        case 27: acc += a; break;
        default: bad("unsupported across", w);
        }
        first = false;
    }
    unsigned rbits = bits;
    if (opcode == 3) { rbits = bits * 2; }
    u64 res = (opcode == 10 || opcode == 26) && !u ? u64(sacc) : acc;
    res &= lmask(rbits);
    size_t rsz = rbits / 8;
    setu(r, unsigned(rsz), 0, res);
    put(c, rd, r);
}

void simd_pair_scalar(Ctx& c, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w) {
    V128 n = c.v[rn], r{};
    r.u64[0] = r.u64[1] = 0;
    if (opcode == 27) {                        // addp d, v.2d
        if (u || size != 3) bad("addp scalar", w);
        r.u64[0] = n.u64[0] + n.u64[1];
        put(c, rd, r); return;
    }
    if (!u) bad("scalar pairwise U", w);
    bool dbl = size & 1, hi = size >> 1;
    auto run = [&](auto tag) {
        using F = decltype(tag);
        F a = lane_f<F>(n, 0), b = lane_f<F>(n, 1), res;
        switch (opcode) {
        case 12: res = hi ? fp_min<F>(c, a, b, true) : fp_max<F>(c, a, b, true); break;
        case 13: res = fp_add<F>(c, a, b); break;
        case 15: res = hi ? fp_min<F>(c, a, b, false) : fp_max<F>(c, a, b, false); break;
        default: bad("unsupported scalar pairwise", w);
        }
        set_f<F>(r, 0, res);
    };
    if (dbl) run(double{}); else run(float{});
    put(c, rd, r);
}

// ----------------------------------------------------------------------------------------------
// copy (dup/ins/umov/smov)
// ----------------------------------------------------------------------------------------------
void simd_copy(Ctx& c, bool scalar, bool q, bool op, unsigned imm5, unsigned imm4, unsigned rd, unsigned rn, uint32_t w) {
    unsigned size;
    if (imm5 & 1) size = 0; else if (imm5 & 2) size = 1; else if (imm5 & 4) size = 2; else if (imm5 & 8) size = 3; else bad("copy imm5", w);
    const unsigned esz = 1u << size;
    const unsigned idx = imm5 >> (size + 1);
    V128 r{};
    r.u64[0] = r.u64[1] = 0;
    auto gp = [&](unsigned n) -> u64 { return n == 31 ? 0 : c.x[n]; };
    if (op) {                                   // ins (element)
        if (!q) bad("ins element Q", w);
        unsigned sidx = imm4 >> size;
        V128 d = c.v[rd];
        setu(d, esz, idx, getu(c.v[rn], esz, sidx));
        c.v[rd] = d;
        return;
    }
    switch (imm4) {
    case 0: {                                   // dup element
        if (size == 3 && !q && !scalar) bad("dup 1D", w);
        unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
        u64 x = getu(c.v[rn], esz, idx);
        for (unsigned i = 0; i < total; ++i) setu(r, esz, i, x);
        c.v[rd] = r; return;
    }
    case 1: {                                   // dup general
        if (size == 3 && !q) bad("dup 1D", w);
        unsigned total = (q ? 16 : 8) / esz;
        u64 x = gp(rn);
        for (unsigned i = 0; i < total; ++i) setu(r, esz, i, x);
        c.v[rd] = r; return;
    }
    case 3: {                                   // ins general
        if (!q) bad("ins general Q", w);
        V128 d = c.v[rd];
        setu(d, esz, idx, gp(rn));
        c.v[rd] = d; return;
    }
    case 5: {                                   // smov
        if (size == 3 || (size == 2 && !q)) bad("smov size", w);
        i64 v = gets(c.v[rn], esz, idx);
        if (rd != 31) c.x[rd] = q ? u64(v) : uint32_t(v);
        return;
    }
    case 7: {                                   // umov
        if ((size == 3) != q) bad("umov size", w);
        u64 v = getu(c.v[rn], esz, idx);
        if (rd != 31) c.x[rd] = v;
        return;
    }
    default: bad("copy imm4", w);
    }
}

// ----------------------------------------------------------------------------------------------
// modified immediate
// ----------------------------------------------------------------------------------------------
void simd_modimm(Ctx& c, bool q, bool op, unsigned cmode, unsigned o2, unsigned imm8, unsigned rd, uint32_t w) {
    u64 imm = 0;
    unsigned kind = 0;          // 0 mov, 1 orr/bic
    bool inv = false;
    unsigned esize = 32;
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3: imm = u64(imm8) << (8 * (cmode >> 1)); esize = 32; kind = (cmode & 1) ? 1 : 0; inv = op; break;
    case 4: case 5: imm = u64(imm8) << (8 * ((cmode >> 1) & 1)); esize = 16; kind = (cmode & 1) ? 1 : 0; inv = op; break;
    case 6: imm = (u64(imm8) << (8 << (cmode & 1))) | ((1ull << (8 << (cmode & 1))) - 1); esize = 32; inv = op; break;
    default:
        if (o2) bad("modimm o2", w);
        if ((cmode & 1) == 0) {
            if (!op) { imm = imm8; esize = 8; }
            else { imm = 0; for (int b = 0; b < 8; ++b) if ((imm8 >> b) & 1) imm |= 0xFFull << (8 * b); esize = 64; if (false) {} }
        } else {
            if (!op) { u64 a = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1, cc = imm8 & 63; imm = (a << 31) | ((b ^ 1) << 30) | ((b ? 0x1Full : 0) << 25) | (cc << 19); esize = 32; }
            else { if (!q) bad("fmov 2D Q", w); u64 a = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1, cc = imm8 & 63;
                imm = (a << 63) | ((b ^ 1) << 62) | ((b ? 0xFFull : 0) << 54) | (cc << 48); esize = 64; }
        }
        break;
    }
    // replicate to 64 bits
    u64 pat = imm;
    if (esize == 8) pat = imm * 0x0101010101010101ull;
    else if (esize == 16) pat = imm * 0x0001000100010001ull;
    else if (esize == 32) pat = (imm & 0xFFFFFFFFull) | (imm << 32);
    V128 d = c.v[rd], r{};
    if (kind == 1) {          // orr / bic
        u64 m = pat;
        for (int k = 0; k < 2; ++k) r.u64[k] = inv ? (d.u64[k] & ~m) : (d.u64[k] | m);
    } else {
        u64 m = (cmode >> 1) == 7 && (cmode & 1) == 0 && op ? pat : (inv ? ~pat : pat);
        r.u64[0] = r.u64[1] = m;
    }
    if (!q) r.u64[1] = 0;
    c.v[rd] = r;
}

// ----------------------------------------------------------------------------------------------
// shift by immediate
// ----------------------------------------------------------------------------------------------
void simd_shift_imm(Ctx& c, bool scalar, bool q, bool u, unsigned immhb, unsigned opcode, unsigned rd, unsigned rn, uint32_t w) {
    unsigned immh = immhb >> 3;
    if (!immh) bad("shift immh", w);
    unsigned size = immh & 8 ? 3 : immh & 4 ? 2 : immh & 2 ? 1 : 0;
    const unsigned esz = 1u << size, bits = esz * 8;
    unsigned rshift = bits * 2 - immhb, lshift = immhb - bits;
    V128 n = c.v[rn], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    Sat S{c};
    // fixed-point conversions
    if (opcode == 28 || opcode == 31) {
        if (size < 2) bad("fixed-point size", w);
        bool dbl = size == 3;
        if (dbl && !q && !scalar) bad("fixed 2D Q=0", w);
        unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
        for (unsigned i = 0; i < total; ++i) {
            if (opcode == 28) {
                u64 raw = getu(n, esz, i);
                if (dbl) r.f64[i] = int_to_fp<double>(c, raw, u, true, rshift);
                else r.f32[i] = int_to_fp<float>(c, raw, u, false, rshift);
            } else {
                if (dbl) setu(r, 8, i, fp_to_int<double>(c, n.f64[i], 3, u, 64, rshift));
                else setu(r, 4, i, fp_to_int<float>(c, n.f32[i], 3, u, 32, rshift));
            }
        }
        put(c, rd, r); return;
    }
    if (opcode >= 16 && opcode <= 20 && opcode != 20 || opcode == 20) {
        // narrowing shifts and widening shifts
        if (opcode == 20) {                       // sshll/ushll
            if (size == 3) bad("shll size", w);
            const unsigned nl = 8 / esz, wesz = esz * 2, wbits = wesz * 8;
            for (unsigned i = 0; i < nl; ++i) {
                u64 a = getu(n, esz, i + (q ? nl : 0));
                u64 v = u ? a : u64(sx(a, bits));
                setu(r, wesz, i, (v << lshift) & lmask(wbits));
            }
            put(c, rd, r); return;
        }
        if (size == 3) bad("narrowing shift size", w);
        const unsigned wesz = esz * 2, wbits = wesz * 8;
        unsigned nl = scalar ? 1 : 8 / esz;
        for (unsigned i = 0; i < nl; ++i) {
            u64 x = getu(n, wesz, i), res;
            i64 sxv = sx(x, wbits);
            bool rnd = opcode == 17 || opcode == 19;
            if (opcode == 16 || opcode == 17) {
                if (!u) res = rshr_u(x, rshift, rnd) & lmask(bits);                             // shrn / rshrn
                else { i64 t = rshr_s(sxv, rshift, rnd); res = t < 0 ? (S.flag(), 0) : S.clamp_u(u64(t), bits); }  // sqshrun
            } else {
                if (!u) res = S.clamp_s(rshr_s(sxv, rshift, rnd), bits);                        // sqshrn
                else res = S.clamp_u(rshr_u(x, rshift, rnd), bits);                             // uqshrn
            }
            setu(r, esz, scalar ? 0 : i + (q ? nl : 0), res);
        }
        if (q && !scalar) r.u64[0] = d.u64[0];
        put(c, rd, r); return;
    }
    unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
    if (scalar && size != 3 && opcode != 14 && opcode != 12 ) bad("scalar shift size", w);
    if (size == 3 && !q && !scalar) bad("shift 1D", w);
    for (unsigned i = 0; i < total; ++i) {
        u64 a = getu(n, esz, i), dd = getu(d, esz, i), res = 0;
        i64 sa = sx(a, bits);
        switch (opcode) {
        case 0: res = u ? (rshift >= 64 ? 0 : a >> rshift) : u64(sa >> (rshift >= 64 ? 63 : rshift)); break;
        case 2: res = (dd + (u ? (rshift >= 64 ? 0 : a >> rshift) : u64(sa >> (rshift >= 64 ? 63 : rshift)))); break;
        case 4: res = u ? rshr_u(a, rshift, true) : u64(rshr_s(sa, rshift, true)); break;
        case 6: res = dd + (u ? rshr_u(a, rshift, true) : u64(rshr_s(sa, rshift, true))); break;
        case 8: {   // sri
            if (!u) bad("sri U", w);
            u64 mask = rshift >= bits ? 0 : (lmask(bits) >> rshift);
            res = (dd & ~mask) | ((rshift >= bits ? 0 : a >> rshift) & mask);
            break;
        }
        case 10: {  // shl / sli
            if (!u) res = lshift >= 64 ? 0 : a << lshift;
            else { u64 mask = (lmask(bits) << lshift) & lmask(bits); res = (dd & ~mask) | ((a << lshift) & mask); }
            break;
        }
        case 12: {  // sqshlu
            if (!u) bad("sqshlu U", w);
            if (sa < 0) { S.flag(); res = 0; }
            else if (a == 0) res = 0;
            else if (bits == 64) { u64 t = a << lshift; if ((t >> lshift) != a) { S.flag(); res = ~0ull; } else res = t; }
            else res = S.clamp_u(a << lshift, bits);
            break;
        }
        case 14: {  // sqshl / uqshl immediate
            if (!u) {
                if (bits == 64) { i64 t = i64(u64(sa) << lshift); if ((t >> lshift) != sa) { S.flag(); res = sa < 0 ? u64(INT64_MIN) : u64(INT64_MAX); } else res = u64(t); }
                else res = S.clamp_s(sa << lshift, bits);
            } else {
                if (bits == 64) { u64 t = a << lshift; if ((t >> lshift) != a) { S.flag(); res = ~0ull; } else res = t; }
                else res = S.clamp_u(a << lshift, bits);
            }
            break;
        }
        default: bad("unsupported shift immediate", w);
        }
        setu(r, esz, i, res & lmask(bits));
    }
    put(c, rd, r);
}

// ----------------------------------------------------------------------------------------------
// vector x indexed element
// ----------------------------------------------------------------------------------------------
void simd_indexed(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned hlm, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    unsigned H = (hlm >> 2) & 1, L = (hlm >> 1) & 1, M = hlm & 1;
    V128 n = c.v[rn], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    Sat S{c};
    // floating point forms
    if (opcode == 1 || opcode == 5 || opcode == 9) {
        if (size < 2) bad("FP indexed size", w);
        bool dbl = size == 3;
        unsigned idx = dbl ? H : (H << 1) | L;
        unsigned mreg = dbl ? ((M << 4) | rm) : ((M << 4) | rm);
        if (dbl && L) bad("fmla L", w);
        if (dbl && !q && !scalar) bad("2D Q=0", w);
        V128 m = c.v[mreg];
        auto run = [&](auto tag) {
            using F = decltype(tag);
            unsigned total = scalar ? 1 : (q ? 16 : 8) / sizeof(F);
            F b = lane_f<F>(m, idx);
            for (unsigned i = 0; i < total; ++i) {
                F a = lane_f<F>(n, i), dd = lane_f<F>(d, i), res;
                if (opcode == 1) res = fp_muladd<F>(c, dd, a, b);
                else if (opcode == 5) res = fp_muladd<F>(c, dd, fp_neg(a), b);
                else if (!u) res = fp_mul<F>(c, a, b);
                else if ((std::isinf(a) && b == 0) || (a == 0 && std::isinf(b))) res = (std::signbit(a) != std::signbit(b)) ? F(-2.0) : F(2.0);
                else res = fp_mul<F>(c, a, b);
                set_f<F>(r, i, res);
            }
        };
        if (opcode == 1 && u) bad("fmla U", w);
        if (opcode == 5 && u) bad("fmls U", w);
        if (dbl) run(double{}); else run(float{});
        put(c, rd, r); return;
    }
    if (size == 0 || size == 3) bad("indexed size", w);
    const unsigned esz = 1u << size, bits = esz * 8;
    unsigned idx, mreg;
    if (size == 1) { idx = (H << 2) | (L << 1) | M; mreg = rm; }
    else { idx = (H << 1) | L; mreg = (M << 4) | rm; }
    V128 m = c.v[mreg];
    u64 bm = getu(m, esz, idx); i64 sbm = sx(bm, bits);
    bool longop = opcode == 2 || opcode == 6 || opcode == 10 || opcode == 3 || opcode == 7 || opcode == 11;
    if (!longop) {
        unsigned total = scalar ? 1 : (q ? 16 : 8) / esz;
        for (unsigned i = 0; i < total; ++i) {
            u64 a = getu(n, esz, i), dd = getu(d, esz, i), res;
            i64 sa = sx(a, bits);
            switch (opcode) {
            case 8: res = (a * bm) & lmask(bits); break;                         // mul
            case 0: if (!u) bad("mla U", w); res = (dd + a * bm) & lmask(bits); break;
            case 4: if (!u) bad("mls U", w); res = (dd - a * bm) & lmask(bits); break;
            case 12: case 13: {            // sqdmulh / sqrdmulh
                i64 p = sa * sbm * 2;
                if (opcode == 13) p += i64(1) << (bits - 1);
                i64 hi = p >> bits;
                if (sa == smin_of(bits) && sbm == smin_of(bits)) { S.flag(); hi = smax_of(bits); }
                res = u64(hi) & lmask(bits);
                break;
            }
            default: bad("unsupported indexed", w);
            }
            if ((opcode == 8 || opcode == 0 || opcode == 4) && scalar) bad("scalar mul indexed", w);
            if ((opcode == 12 || opcode == 13) && u) bad("sqdmulh U", w);
            setu(r, esz, i, res);
        }
        put(c, rd, r); return;
    }
    const unsigned wesz = esz * 2, wbits = wesz * 8;
    unsigned total = scalar ? 1 : 8 / esz, base = q ? 8 / esz : 0;
    for (unsigned i = 0; i < total; ++i) {
        unsigned si = scalar ? 0 : i + base;
        u64 a = getu(n, esz, si), acc = getu(d, wesz, i), res;
        i64 sa = sx(a, bits);
        switch (opcode) {
        case 2: res = acc + (u ? a * bm : u64(sa * sbm)); break;
        case 6: res = acc - (u ? a * bm : u64(sa * sbm)); break;
        case 10: res = u ? a * bm : u64(sa * sbm); break;
        case 3: case 7: case 11: {
            if (u) bad("sqdmull U", w);
            u64 prod;
            if (sa == smin_of(bits) && sbm == smin_of(bits)) { S.flag(); prod = u64(smax_of(wbits)); }
            else prod = u64(sa * sbm * 2);
            if (opcode == 11) res = prod;
            else if (opcode == 3) res = S.add_s(sx(acc, wbits), sx(prod, wbits), wbits);
            else res = S.sub_s(sx(acc, wbits), sx(prod, wbits), wbits);
            break;
        }
        default: bad("unsupported long indexed", w);
        }
        setu(r, wesz, i, res & lmask(wbits));
    }
    put(c, rd, r);
}

// ----------------------------------------------------------------------------------------------
// permute / extract / table
// ----------------------------------------------------------------------------------------------
void simd_permute(Ctx& c, bool q, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    const unsigned esz = 1u << size, total = (q ? 16 : 8) / esz;
    if (size == 3 && !q) bad("permute 1D", w);
    V128 n = c.v[rn], m = c.v[rm], r{};
    r.u64[0] = r.u64[1] = 0;
    unsigned part = opcode >> 2;       // 0: *1, 1: *2
    for (unsigned i = 0; i < total; ++i) {
        u64 x;
        switch (opcode & 3) {
        case 1: {   // uzp
            unsigned j = 2 * i + part;
            x = i < total / 2 ? getu(n, esz, j) : getu(m, esz, j - total);
            break;
        }
        case 2: {   // trn
            unsigned j = (i & ~1u) + part;
            x = (i & 1) ? getu(m, esz, j) : getu(n, esz, j);
            break;
        }
        default: {  // zip
            unsigned base = part * (total / 2), j = base + i / 2;
            x = (i & 1) ? getu(m, esz, j) : getu(n, esz, j);
            break;
        }
        }
        setu(r, esz, i, x);
    }
    c.v[rd] = r;
}

void simd_ext(Ctx& c, bool q, unsigned imm4, unsigned rd, unsigned rn, unsigned rm) {
    uint8_t cat[32], res[16];
    const unsigned nb = q ? 16 : 8;
    V128 n = c.v[rn], m = c.v[rm], r{};
    r.u64[0] = r.u64[1] = 0;
    for (unsigned i = 0; i < nb; ++i) { cat[i] = n.u8[i]; cat[nb + i] = m.u8[i]; }
    for (unsigned i = 0; i < nb; ++i) res[i] = cat[imm4 + i];
    for (unsigned i = 0; i < nb; ++i) r.u8[i] = res[i];
    c.v[rd] = r;
}

void simd_tbl(Ctx& c, bool q, unsigned len, bool tbx, unsigned rd, unsigned rn, unsigned rm) {
    V128 tab[4];
    for (unsigned i = 0; i <= len; ++i) tab[i] = c.v[(rn + i) & 31];
    V128 idx = c.v[rm], d = c.v[rd], r{};
    r.u64[0] = r.u64[1] = 0;
    for (unsigned i = 0; i < (q ? 16u : 8u); ++i) {
        unsigned k = idx.u8[i];
        if (k < 16 * (len + 1)) r.u8[i] = tab[k >> 4].u8[k & 15];
        else r.u8[i] = tbx ? d.u8[i] : 0;
    }
    c.v[rd] = r;
}

// ----------------------------------------------------------------------------------------------
// structure loads and stores
// ----------------------------------------------------------------------------------------------
void simd_ldst_multi(Ctx& c, bool q, bool load, unsigned opcode, unsigned size, unsigned rt, uint64_t addr, uint32_t w) {
    unsigned regs, selem;
    switch (opcode) {
    case 0: regs = 4; selem = 4; break;
    case 2: regs = 4; selem = 1; break;
    case 4: regs = 3; selem = 3; break;
    case 6: regs = 3; selem = 1; break;
    case 7: regs = 1; selem = 1; break;
    case 8: regs = 2; selem = 2; break;
    case 10: regs = 2; selem = 1; break;
    default: bad("ld/st multiple opcode", w);
    }
    const unsigned esz = 1u << size, rpt = selem == 1 ? regs : 1, nb = q ? 16 : 8, lanes = nb / esz;
    if (size == 3 && !q && selem != 1) bad("ld/st 1D multi", w);
    uint64_t a = addr;
    V128 tmp[4];
    if (load) for (unsigned i = 0; i < 4; ++i) tmp[i] = c.v[(rt + i) & 31];
    for (unsigned rr = 0; rr < rpt; ++rr)
        for (unsigned e = 0; e < lanes; ++e)
            for (unsigned s = 0; s < selem; ++s) {
                unsigned reg = (rr + s) & 31;
                if (load) {
                    u64 v = 0; std::memcpy(&v, c.mem + a, esz);
                    setu(tmp[reg], esz, e, v);
                } else {
                    u64 v = getu(c.v[(rt + reg) & 31], esz, e);
                    std::memcpy(c.mem + a, &v, esz);
                }
                a += esz;
            }
    if (load) {
        for (unsigned i = 0; i < regs; ++i) {
            V128 v = tmp[i];
            if (!q) v.u64[1] = 0;
            c.v[(rt + i) & 31] = v;
        }
    }
}

void simd_ldst_single(Ctx& c, bool q, bool load, unsigned R, unsigned opcode, unsigned S, unsigned size, unsigned rt, uint64_t addr, uint32_t w) {
    unsigned sel = opcode >> 1, selem = (((opcode & 1) << 1) | R) + 1, esz;
    unsigned scale = sel;
    unsigned index = 0;
    bool replicate = false;
    switch (sel) {
    case 0: index = (q << 3) | (S << 2) | size; esz = 1; break;
    case 1: index = (q << 2) | (S << 1) | (size >> 1); esz = 2; break;
    case 2:
        if (!(size & 1)) { index = (q << 1) | S; esz = 4; }
        else { index = q; esz = 8; }
        break;
    default: replicate = true; esz = 1u << size; break;
    }
    (void)scale; (void)w;
    uint64_t a = addr;
    for (unsigned s = 0; s < selem; ++s) {
        unsigned reg = (rt + s) & 31;
        if (replicate) {
            u64 v = 0; std::memcpy(&v, c.mem + a, esz);
            V128 r{}; r.u64[0] = r.u64[1] = 0;
            unsigned total = (q ? 16 : 8) / esz;
            for (unsigned i = 0; i < total; ++i) setu(r, esz, i, v);
            c.v[reg] = r;
        } else if (load) {
            u64 v = 0; std::memcpy(&v, c.mem + a, esz);
            setu(c.v[reg], esz, index, v);
        } else {
            u64 v = getu(c.v[reg], esz, index);
            std::memcpy(c.mem + a, &v, esz);
        }
        a += esz;
    }
}

// ----------------------------------------------------------------------------------------------
// cryptographic extensions
// ----------------------------------------------------------------------------------------------
namespace {
const uint8_t kSbox[256] = {
 0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
 0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
 0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
 0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
 0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
 0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
 0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
 0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
inline uint8_t xtime(uint8_t x) { return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }
inline uint8_t gmul(uint8_t a, uint8_t b) { uint8_t p = 0; for (int i = 0; i < 8; ++i) { if (b & 1) p ^= a; a = xtime(a); b >>= 1; } return p; }
uint8_t inv_sbox(uint8_t v) { static uint8_t t[256]; static bool init = false; if (!init) { for (int i = 0; i < 256; ++i) t[kSbox[i]] = uint8_t(i); init = true; } return t[v]; }
inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
inline uint32_t rol32(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
} // namespace

void simd_crypto(Ctx& c, unsigned kind, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w) {
    (void)size;
    V128 d = c.v[rd], n = c.v[rn], m = c.v[rm], r{};
    r.u64[0] = r.u64[1] = 0;
    if (kind == 0) {                           // AES
        switch (opcode) {
        case 4: case 5: {   // aese / aesd
            uint8_t st[16];
            for (int i = 0; i < 16; ++i) st[i] = d.u8[i] ^ n.u8[i];
            uint8_t t[16];
            if (opcode == 4) {
                static const int shift[16] = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};
                for (int i = 0; i < 16; ++i) t[i] = kSbox[st[shift[i]]];
            } else {
                static const int shift[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
                for (int i = 0; i < 16; ++i) t[i] = inv_sbox(st[shift[i]]);
            }
            for (int i = 0; i < 16; ++i) r.u8[i] = t[i];
            break;
        }
        case 6: case 7: {   // aesmc / aesimc
            for (int col = 0; col < 4; ++col) {
                uint8_t a0 = n.u8[col * 4], a1 = n.u8[col * 4 + 1], a2 = n.u8[col * 4 + 2], a3 = n.u8[col * 4 + 3];
                if (opcode == 6) {
                    r.u8[col * 4 + 0] = uint8_t(gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3);
                    r.u8[col * 4 + 1] = uint8_t(a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3);
                    r.u8[col * 4 + 2] = uint8_t(a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3));
                    r.u8[col * 4 + 3] = uint8_t(gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2));
                } else {
                    r.u8[col * 4 + 0] = uint8_t(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
                    r.u8[col * 4 + 1] = uint8_t(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
                    r.u8[col * 4 + 2] = uint8_t(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
                    r.u8[col * 4 + 3] = uint8_t(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
                }
            }
            break;
        }
        default: bad("unsupported AES", w);
        }
        c.v[rd] = r; return;
    }
    auto ch = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (~x & z); };
    auto par = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
    auto maj = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (x & z) ^ (y & z); };
    if (kind == 1) {                           // SHA three-register
        switch (opcode) {
        case 0: case 1: case 2: {             // sha1c / sha1p / sha1m
            uint32_t X[4] = {d.u32[0], d.u32[1], d.u32[2], d.u32[3]};
            uint32_t Y = n.u32[0];
            for (int e = 0; e < 4; ++e) {
                uint32_t t = opcode == 0 ? ch(X[1], X[2], X[3]) : opcode == 1 ? par(X[1], X[2], X[3]) : maj(X[1], X[2], X[3]);
                Y = Y + rol32(X[0], 5) + t + m.u32[e];
                X[1] = ror32(X[1], 2);
                // rotate state: (X, Y) = (Y : X[3:1]) ; new X[0] = Y, X[1..3] shift
                uint32_t nx0 = Y, nx1 = X[0], nx2 = X[1], nx3 = X[2];
                Y = X[3];
                X[0] = nx0; X[1] = nx1; X[2] = nx2; X[3] = nx3;
            }
            for (int i = 0; i < 4; ++i) r.u32[i] = X[i];
            break;
        }
        case 3: {                              // sha1su0
            uint64_t t_lo = d.u64[1], t_hi = n.u64[0];
            r.u64[0] = t_lo ^ d.u64[0] ^ m.u64[0];
            r.u64[1] = t_hi ^ d.u64[1] ^ m.u64[1];
            break;
        }
        case 4: case 5: {                      // sha256h / sha256h2
            // Use the straightforward spec formulation:
            const V128& vx = opcode == 4 ? d : n; const V128& vy = opcode == 4 ? n : d;
            uint32_t Xv[4] = {vx.u32[0], vx.u32[1], vx.u32[2], vx.u32[3]}, Yv[4] = {vy.u32[0], vy.u32[1], vy.u32[2], vy.u32[3]};
            for (int k = 0; k < 4; ++k) {
                uint32_t chv = (Yv[0] & Yv[1]) ^ (~Yv[0] & Yv[2]);
                uint32_t majv = (Xv[0] & Xv[1]) ^ (Xv[0] & Xv[2]) ^ (Xv[1] & Xv[2]);
                uint32_t t1 = Yv[3] + (ror32(Yv[0], 6) ^ ror32(Yv[0], 11) ^ ror32(Yv[0], 25)) + chv + m.u32[k];
                uint32_t Xn3 = t1 + Xv[3];
                uint32_t Yn3 = t1 + (ror32(Xv[0], 2) ^ ror32(Xv[0], 13) ^ ror32(Xv[0], 22)) + majv;
                // (Y, X) = (X, Y) shifted: new X = Y3:X[2..0] ... see pseudocode
                // pseudocode: X = X<127:32>...: result of round: {X3,X2,X1,X0} <- {X2,X1,X0,Yn3}; {Y3..Y0} <- {Y2,Y1,Y0,Xn3}
                uint32_t newX[4] = {Yn3, Xv[0], Xv[1], Xv[2]};
                uint32_t newY[4] = {Xn3, Yv[0], Yv[1], Yv[2]};
                for (int i = 0; i < 4; ++i) { Xv[i] = newX[i]; Yv[i] = newY[i]; }
            }
            const uint32_t* out = opcode == 4 ? Xv : Yv;
            for (int i = 0; i < 4; ++i) r.u32[i] = out[i];
            break;
        }
        case 6: {                              // sha256su1
            uint32_t W0[4] = {d.u32[0], d.u32[1], d.u32[2], d.u32[3]};
            auto s1 = [&](uint32_t x) { return ror32(x, 17) ^ ror32(x, 19) ^ (x >> 10); };
            // spec: T0 = Vm<31:0> : Vn<127:32>
            uint32_t t0[4] = {n.u32[1], n.u32[2], n.u32[3], m.u32[0]};
            uint32_t x2[2] = {m.u32[2], m.u32[3]};
            uint32_t R[4];
            R[0] = W0[0] + s1(x2[0]) + t0[0];
            R[1] = W0[1] + s1(x2[1]) + t0[1];
            R[2] = W0[2] + s1(R[0]) + t0[2];
            R[3] = W0[3] + s1(R[1]) + t0[3];
            for (int i = 0; i < 4; ++i) r.u32[i] = R[i];
            break;
        }
        default: bad("unsupported SHA three-reg", w);
        }
        c.v[rd] = r; return;
    }
    // SHA two-register
    switch (opcode) {
    case 0: r.u32[0] = rol32(n.u32[0], 30); break;                                   // sha1h
    case 1: {                                                                         // sha1su1
        uint32_t t0 = d.u32[0] ^ n.u32[1], t1 = d.u32[1] ^ n.u32[2], t2 = d.u32[2] ^ n.u32[3], t3 = d.u32[3] ^ 0;
        // spec: T = Vd ^ (Vn >> 32); W0 = ROL(T0,1) ... W3 = ROL(T3,1) ^ ROL(W0,2)
        t3 = d.u32[3];
        uint32_t w0 = rol32(t0, 1), w1 = rol32(t1, 1), w2 = rol32(t2, 1), w3 = rol32(t3, 1) ^ rol32(t0, 2);
        r.u32[0] = w0; r.u32[1] = w1; r.u32[2] = w2; r.u32[3] = w3;
        break;
    }
    case 2: {                                                                         // sha256su0
        auto s0 = [&](uint32_t x) { return ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3); };
        uint32_t t[4] = {d.u32[1], d.u32[2], d.u32[3], n.u32[0]};
        for (int i = 0; i < 4; ++i) r.u32[i] = d.u32[i] + s0(t[i]);
        break;
    }
    default: bad("unsupported SHA two-reg", w);
    }
    c.v[rd] = r;
}

} // namespace nxrt::ops
