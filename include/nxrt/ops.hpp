// Inline helpers used by generated code. Generated code includes this file only.
// Memory access is `c.mem + guest_address` (one flat reservation, little endian host assumed).
// Everything here is portable C++20 (GCC/Clang/MSVC): no __int128, no GNU builtins (see portable.hpp).
// Generated code and this header must be compiled with strict floating point semantics
// (-frounding-math -ffp-contract=off on GCC/Clang, /fp:strict on MSVC): the host FP environment
// mirrors FPCR (rounding mode, flush-to-zero) and results must not be constant folded or fused.
#pragma once
#include "nxrt/context.hpp"
#include "nxrt/rt.hpp"
#include "nxrt/portable.hpp"
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace nxrt::ops {

// ---------------------------------------------------------------------------------------------
// memory
// ---------------------------------------------------------------------------------------------
template <class T> inline T ld(Ctx& c, uint64_t a) { T v; std::memcpy(&v, c.mem + a, sizeof(T)); return v; }
template <class T> inline void st(Ctx& c, uint64_t a, T v) { std::memcpy(c.mem + a, &v, sizeof(T)); }

// Load/store a SIMD&FP register of 2^lg bytes (lg 0..4); a load zeroes the rest of the register.
inline void ldv(Ctx& c, uint64_t a, unsigned lg, V128& r) {
    r.u64[0] = 0; r.u64[1] = 0;
    std::memcpy(r.u8, c.mem + a, size_t(1) << lg);
}
inline void stv(Ctx& c, uint64_t a, unsigned lg, const V128& r) { std::memcpy(c.mem + a, r.u8, size_t(1) << lg); }

template <class T> inline std::atomic_ref<T> aref(Ctx& c, uint64_t a) { return std::atomic_ref<T>(*reinterpret_cast<T*>(c.mem + a)); }
template <class T> inline T ld_acq(Ctx& c, uint64_t a) { return aref<T>(c, a).load(std::memory_order_seq_cst); }
template <class T> inline void st_rel(Ctx& c, uint64_t a, T v) { aref<T>(c, a).store(v, std::memory_order_seq_cst); }

// Exclusive monitor: remembers address and the value seen; store-exclusive succeeds iff the memory
// still holds that value (compare-and-swap). Returns the status register value (0 = success).
template <class T> inline T ldx(Ctx& c, uint64_t a, bool acq) {
    T v = aref<T>(c, a).load(acq ? std::memory_order_seq_cst : std::memory_order_relaxed);
    c.excl_addr = a; c.excl_val = uint64_t(v); c.excl_size = sizeof(T);
    return v;
}
template <class T> inline uint64_t stx(Ctx& c, uint64_t a, T v) {
    bool ok = false;
    if (c.excl_size == sizeof(T) && c.excl_addr == a) {
        T expected = T(c.excl_val);
        ok = aref<T>(c, a).compare_exchange_strong(expected, v, std::memory_order_seq_cst);
    }
    c.excl_size = 0;
    return ok ? 0 : 1;
}
// 128-bit (pair) exclusives and CASP: serialized with one global lock (documented limitation:
// not atomic against plain 8-byte stores to the same location by other threads).
void pair_lock();
void pair_unlock();
template <class T> inline void ldxp(Ctx& c, uint64_t a, T& lo, T& hi) {
    pair_lock(); lo = ld<T>(c, a); hi = ld<T>(c, a + sizeof(T)); pair_unlock();
    c.excl_addr = a; c.excl_val = uint64_t(lo); c.excl_val2 = uint64_t(hi); c.excl_size = uint8_t(2 * sizeof(T));
}
template <class T> inline uint64_t stxp(Ctx& c, uint64_t a, T lo, T hi) {
    bool ok = false;
    pair_lock();
    if (c.excl_size == 2 * sizeof(T) && c.excl_addr == a && ld<T>(c, a) == T(c.excl_val) && ld<T>(c, a + sizeof(T)) == T(c.excl_val2)) {
        st<T>(c, a, lo); st<T>(c, a + sizeof(T), hi); ok = true;
    }
    pair_unlock();
    c.excl_size = 0;
    return ok ? 0 : 1;
}
template <class T> inline T cas(Ctx& c, uint64_t a, T expected, T desired) {
    aref<T>(c, a).compare_exchange_strong(expected, desired, std::memory_order_seq_cst);
    return expected;           // old memory value
}
template <class T> inline void casp(Ctx& c, uint64_t a, T& e_lo, T& e_hi, T d_lo, T d_hi) {
    pair_lock();
    T lo = ld<T>(c, a), hi = ld<T>(c, a + sizeof(T));
    if (lo == e_lo && hi == e_hi) { st<T>(c, a, d_lo); st<T>(c, a + sizeof(T), d_hi); }
    pair_unlock();
    e_lo = lo; e_hi = hi;
}
// LSE read-modify-write; returns the old value. kind: 0 add 1 clr 2 eor 3 set 4 smax 5 smin 6 umax 7 umin 8 swp
template <class T> inline T atomic_rmw(Ctx& c, uint64_t a, unsigned kind, T v) {
    auto r = aref<T>(c, a);
    using S = std::make_signed_t<T>;
    switch (kind) {
    case 0: return r.fetch_add(v);
    case 1: return r.fetch_and(T(~v));
    case 2: return r.fetch_xor(v);
    case 3: return r.fetch_or(v);
    case 8: return r.exchange(v);
    }
    T old = r.load();
    for (;;) {
        T nv;
        switch (kind) {
        case 4: nv = S(old) > S(v) ? old : v; break;
        case 5: nv = S(old) < S(v) ? old : v; break;
        case 6: nv = old > v ? old : v; break;
        default: nv = old < v ? old : v; break;
        }
        if (r.compare_exchange_weak(old, nv)) return old;
    }
}
inline void fence_full() { std::atomic_thread_fence(std::memory_order_seq_cst); }
inline void fence_isb() { std::atomic_signal_fence(std::memory_order_seq_cst); }
void cpu_relax();                 // yield/wfe/sev
inline void dc_zva(Ctx& c, uint64_t a) { std::memset(c.mem + (a & ~uint64_t(63)), 0, 64); }

// ---------------------------------------------------------------------------------------------
// integer data processing
// ---------------------------------------------------------------------------------------------
template <class T> inline T add_flags(Ctx& c, T a, T b, T cin) {
    T r = T(a + b + cin);
    constexpr int top = sizeof(T) * 8 - 1;
    c.n = uint8_t(r >> top);
    c.z = r == 0;
    c.c = uint8_t(r < a || (cin && r == a));
    c.vf = uint8_t(((a ^ r) & (b ^ r)) >> top);
    return r;
}
template <class T> inline T sub_flags(Ctx& c, T a, T b) { return add_flags<T>(c, a, T(~b), 1); }
template <class T> inline void logic_flags(Ctx& c, T r) {
    c.n = uint8_t(r >> (sizeof(T) * 8 - 1)); c.z = r == 0; c.c = 0; c.vf = 0;
}
template <class T> inline T shift_val(T v, unsigned type, unsigned amt) {
    constexpr unsigned bits = sizeof(T) * 8;
    amt &= bits - 1;
    switch (type) {
    case 0: return T(v << amt);
    case 1: return T(v >> amt);
    case 2: return T(std::make_signed_t<T>(v) >> amt);
    default: return amt ? T((v >> amt) | (v << (bits - amt))) : v;
    }
}
inline uint64_t extend_val(uint64_t v, unsigned option, unsigned shift) {
    uint64_t r;
    switch (option) {
    case 0: r = uint8_t(v); break;
    case 1: r = uint16_t(v); break;
    case 2: r = uint32_t(v); break;
    case 3: r = v; break;
    case 4: r = uint64_t(int64_t(int8_t(v))); break;
    case 5: r = uint64_t(int64_t(int16_t(v))); break;
    case 6: r = uint64_t(int64_t(int32_t(v))); break;
    default: r = v; break;
    }
    return r << shift;
}
template <class T> inline T udiv(T a, T b) { return b ? T(a / b) : T(0); }
template <class T> inline T sdiv(T a, T b) {
    using S = std::make_signed_t<T>;
    if (b == 0) return 0;
    if (S(a) == std::numeric_limits<S>::min() && S(b) == S(-1)) return a;
    return T(S(a) / S(b));
}
template <class T> inline T rbit(T v) {
    T r = 0;
    for (unsigned i = 0; i < sizeof(T) * 8; ++i) { r = T((r << 1) | (v & 1)); v = T(v >> 1); }
    return r;
}
inline uint64_t rev16_64(uint64_t v) { return ((v & 0x00FF00FF00FF00FFull) << 8) | ((v >> 8) & 0x00FF00FF00FF00FFull); }
inline uint32_t rev16_32(uint32_t v) { return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); }
inline uint64_t rev32_64(uint64_t v) { return (uint64_t(bswap32(uint32_t(v >> 32))) << 32) | bswap32(uint32_t(v)); }
template <class T> inline T clz(T v) { return T(sizeof(T) == 8 ? clz64(v) : clz32(uint32_t(v))); }
template <class T> inline T cls(T v) {
    return T(clz<T>(T(v ^ T(std::make_signed_t<T>(v) >> 1))) - 1);
}
template <class T> inline T bfm_op(T dst, T src, unsigned immr, T wmask, T tmask, unsigned imms, int kind) {
    constexpr unsigned bits = sizeof(T) * 8;
    T bot = immr ? T((src >> immr) | (src << (bits - immr))) : src;
    T top;
    if (kind == 0) { bot &= wmask; top = ((src >> imms) & 1) ? T(~T(0)) : T(0); }
    else if (kind == 2) { bot &= wmask; top = 0; }
    else { bot = T((dst & T(~wmask)) | (bot & wmask)); top = dst; }
    return T((top & T(~tmask)) | (bot & tmask));
}
uint32_t crc32_update(uint32_t acc, uint64_t data, unsigned nbytes, bool castagnoli);

// ---------------------------------------------------------------------------------------------
// floating point environment (FPCR): the host mirrors it
// ---------------------------------------------------------------------------------------------
void fpcr_write(Ctx& c, uint32_t v);        // updates c.fpcr and the host rounding mode / flush-to-zero
inline uint32_t fpcr_rmode(const Ctx& c) { return (c.fpcr >> 22) & 3; }
inline bool fpcr_dn(const Ctx& c) { return (c.fpcr >> 25) & 1; }
inline void fp_ioc(Ctx& c) { c.fpsr |= 1; }
inline void fp_qc(Ctx& c) { c.fpsr |= (1u << 27); }

template <class F> struct FpT;
template <> struct FpT<float>  { using U = uint32_t; static constexpr U qbit = 0x00400000u; static constexpr U defnan = 0x7FC00000u; static constexpr U sign = 0x80000000u; };
template <> struct FpT<double> { using U = uint64_t; static constexpr U qbit = 0x0008000000000000ull; static constexpr U defnan = 0x7FF8000000000000ull; static constexpr U sign = 0x8000000000000000ull; };
template <class F> inline typename FpT<F>::U fbits(F f) { return std::bit_cast<typename FpT<F>::U>(f); }
template <class F> inline F ffrom(typename FpT<F>::U u) { return std::bit_cast<F>(u); }
template <class F> inline bool is_snan(F f) { return std::isnan(f) && !(fbits(f) & FpT<F>::qbit); }
// FPCR.FZ: denormal inputs read as zero (sign kept). Tested on the bits: with DAZ set the host
// classifies a denormal as zero.
template <class F> inline F fz_in(const Ctx& c, F a) {
    using U = typename FpT<F>::U;
    constexpr unsigned fb = sizeof(F) == 4 ? 23 : 52;
    U b = std::bit_cast<U>(a);
    if ((c.fpcr & (1u << 24)) && ((b >> fb) & ((U(1) << (sizeof(F) * 8 - 1 - fb)) - 1)) == 0 && (b & ((U(1) << fb) - 1)) != 0)
        return std::bit_cast<F>(U(b & FpT<F>::sign));
    return a;
}
template <class F> inline F default_nan() { return ffrom<F>(FpT<F>::defnan); }
template <class F> inline F quiet(F f) { return ffrom<F>(typename FpT<F>::U(fbits(f) | FpT<F>::qbit)); }

// FPProcessNaNs for two operands. Returns true and sets r when a NaN was involved.
template <class F> inline bool nan2(Ctx& c, F a, F b, F& r) {
    bool sa = is_snan(a), sb = is_snan(b);
    if (!(std::isnan(a) || std::isnan(b))) return false;
    if (sa || sb) fp_ioc(c);
    if (sa) r = quiet(a); else if (sb) r = quiet(b); else if (std::isnan(a)) r = a; else r = b;
    if (fpcr_dn(c)) r = default_nan<F>();
    return true;
}
template <class F> inline bool nan1(Ctx& c, F a, F& r) {
    if (!std::isnan(a)) return false;
    if (is_snan(a)) fp_ioc(c);
    r = fpcr_dn(c) ? default_nan<F>() : quiet(a);
    return true;
}
template <class F> inline F fin(Ctx& c, F r) {      // result of a host operation on non-NaN inputs
    if (std::isnan(r)) { fp_ioc(c); return default_nan<F>(); }
    return r;
}
template <class F> inline F fp_add(Ctx& c, F a, F b) { F r; if (nan2(c, a, b, r)) return r; F x = a, y = b; return fin(c, F(x + y)); }
template <class F> inline F fp_sub(Ctx& c, F a, F b) { F r; if (nan2(c, a, b, r)) return r; F x = a, y = b; return fin(c, F(x - y)); }
template <class F> inline F fp_mul(Ctx& c, F a, F b) { F r; if (nan2(c, a, b, r)) return r; F x = a, y = b; return fin(c, F(x * y)); }
template <class F> inline F fp_div(Ctx& c, F a, F b) {
    F r; if (nan2(c, a, b, r)) return r;
    if (b == 0 && a != 0 && !std::isinf(a)) c.fpsr |= 2;     // DZC
    F x = a, y = b; return fin(c, F(x / y));
}
template <class F> inline F fp_neg(F a) { return ffrom<F>(typename FpT<F>::U(fbits(a) ^ FpT<F>::sign)); }
template <class F> inline F fp_abs(F a) { return ffrom<F>(typename FpT<F>::U(fbits(a) & ~FpT<F>::sign)); }
template <class F> inline F fp_sqrt(Ctx& c, F a) {
    F r; if (nan1(c, a, r)) return r;
    if (a < 0) { fp_ioc(c); return default_nan<F>(); }
    return F(std::sqrt(a));
}
template <class F> inline F fp_max(Ctx& c, F a, F b, bool num) {   // num: FMAXNM
    F r; a = fz_in(c, a); b = fz_in(c, b);
    if (num) {
        bool qa = std::isnan(a) && !is_snan(a), qb = std::isnan(b) && !is_snan(b);
        if (qa && !std::isnan(b)) return b;
        if (qb && !std::isnan(a)) return a;
        if (qa && qb) { /* falls to nan2 */ }
    }
    if (nan2(c, a, b, r)) return r;
    if (a == 0 && b == 0) return (std::signbit(a) && std::signbit(b)) ? a : (std::signbit(a) ? b : a);
    return a > b ? a : b;
}
template <class F> inline F fp_min(Ctx& c, F a, F b, bool num) {
    F r; a = fz_in(c, a); b = fz_in(c, b);
    if (num) {
        bool qa = std::isnan(a) && !is_snan(a), qb = std::isnan(b) && !is_snan(b);
        if (qa && !std::isnan(b)) return b;
        if (qb && !std::isnan(a)) return a;
    }
    if (nan2(c, a, b, r)) return r;
    if (a == 0 && b == 0) return (std::signbit(a) || std::signbit(b)) ? (std::signbit(a) ? a : b) : a;
    return a < b ? a : b;
}
// a*b+addend, fused (FPMulAdd)
template <class F> inline F fp_muladd(Ctx& c, F addend, F a, F b) {
    bool qaddend = std::isnan(addend) && !is_snan(addend);
    bool inf1 = std::isinf(a), inf2 = std::isinf(b), z1 = a == 0, z2 = b == 0;
    if (qaddend && ((inf1 && z2) || (z1 && inf2))) { fp_ioc(c); return default_nan<F>(); }
    if (std::isnan(a) || std::isnan(b) || std::isnan(addend)) {
        F r;
        bool s1 = is_snan(a), s2 = is_snan(b), s3 = is_snan(addend);
        if (s1 || s2 || s3) fp_ioc(c);
        if (s3) r = quiet(addend); else if (s1) r = quiet(a); else if (s2) r = quiet(b);
        else if (std::isnan(addend)) r = addend; else if (std::isnan(a)) r = a; else r = b;
        return fpcr_dn(c) ? default_nan<F>() : r;
    }
    if ((inf1 && z2) || (z1 && inf2)) { fp_ioc(c); return default_nan<F>(); }
    return fin(c, F(std::fma(a, b, addend)));
}
template <class F> inline void fp_cmp(Ctx& c, F a, F b, bool signalling) {
    if (std::isnan(a) || std::isnan(b)) {
        c.n = 0; c.z = 0; c.c = 1; c.vf = 1;
        if (is_snan(a) || is_snan(b) || signalling) fp_ioc(c);
    } else if (a == b) { c.n = 0; c.z = 1; c.c = 1; c.vf = 0; }
    else if (a < b)    { c.n = 1; c.z = 0; c.c = 0; c.vf = 0; }
    else               { c.n = 0; c.z = 0; c.c = 1; c.vf = 0; }
}
// Round to integral value with an explicit mode: 0 N(even) 1 P 2 M 3 Z 4 A(ties away) 5/6 use FPCR rmode.
template <class F> inline F fp_round_int(Ctx& c, F x, unsigned mode, bool exact) {
    F r;
    if (nan1(c, x, r)) return r;
    x = fz_in(c, x);
    if (std::isinf(x) || x == 0) return x;
    if (mode >= 5) { static const unsigned map[4] = {0, 1, 2, 3}; mode = map[fpcr_rmode(c)]; }
    if (std::fabs(x) >= F(4503599627370496.0) || (sizeof(F) == 4 && std::fabs(x) >= F(8388608.0))) return x;
    F f = std::floor(x);
    switch (mode) {
    case 1: r = std::ceil(x); break;
    case 2: r = f; break;
    case 3: r = std::trunc(x); break;
    case 4: r = std::round(x); break;
    default: {
        F d = x - f;
        if (d < F(0.5)) r = f; else if (d > F(0.5)) r = f + 1;
        else r = std::fmod(f, F(2)) == 0 ? f : f + 1;
    }
    }
    if (r == 0 && std::signbit(x)) r = -F(0);
    if (exact && r != x) c.fpsr |= 0x10;
    return r;
}
// FP -> integer (saturating, NaN -> 0), rounding `mode` as fp_round_int (3 = toward zero for fcvtz*).
template <class F> inline uint64_t fp_to_int(Ctx& c, F x, unsigned mode, bool is_unsigned, unsigned bits, unsigned fbits_) {
    if (std::isnan(x)) { fp_ioc(c); return 0; }
    double xd = double(fz_in(c, x));
    if (fbits_) xd = std::ldexp(xd, int(fbits_));
    double d = fp_round_int<double>(c, xd, mode, false);
    if (is_unsigned) {
        double hi = bits == 64 ? 18446744073709551616.0 : 4294967296.0;
        if (d <= -1.0 || (d < 0 && d != 0)) { fp_ioc(c); return 0; }
        if (d >= hi) { fp_ioc(c); return bits == 64 ? ~0ull : 0xFFFFFFFFull; }
        return uint64_t(d);
    }
    double hi = bits == 64 ? 9223372036854775808.0 : 2147483648.0;
    if (d >= hi) { fp_ioc(c); return bits == 64 ? 0x7FFFFFFFFFFFFFFFull : 0x7FFFFFFFull; }
    if (d < -hi) { fp_ioc(c); return bits == 64 ? 0x8000000000000000ull : 0x80000000ull; }
    return uint64_t(int64_t(d));
}
template <class F> inline F int_to_fp(Ctx&, uint64_t v, bool is_unsigned, bool is64, unsigned fbits_) {
    F r;
    if (is_unsigned) r = is64 ? F(v) : F(uint32_t(v));
    else r = is64 ? F(int64_t(v)) : F(int32_t(v));
    F x = r;
    return fbits_ ? F(std::ldexp(x, -int(fbits_))) : x;
}
// fcvt between precisions: from/to in {0 = single, 1 = double, 3 = half}; operates on raw bits.
uint64_t fcvt_prec(Ctx& c, uint64_t bits, unsigned from, unsigned to);
// half precision (software)
uint16_t f32_to_f16(Ctx& c, float v);
uint16_t f64_to_f16(Ctx& c, double v);
float    f16_to_f32(Ctx& c, uint16_t h);
// estimates
uint32_t frecpe32(Ctx& c, uint32_t v);
uint64_t frecpe64(Ctx& c, uint64_t v);
uint32_t frsqrte32(Ctx& c, uint32_t v);
uint64_t frsqrte64(Ctx& c, uint64_t v);
template <class F> inline F fp_recps(Ctx& c, F a, F b) {
    a = fp_neg(a);                           // the pseudocode negates op1 before any NaN processing
    F r; if (nan2(c, a, b, r)) return r;
    if ((std::isinf(a) && b == 0) || (a == 0 && std::isinf(b))) return F(2.0);
    return fp_muladd<F>(c, F(2.0), a, b);
}
template <class F> inline F fp_rsqrts(Ctx& c, F a, F b) {
    a = fp_neg(a);
    F r; if (nan2(c, a, b, r)) return r;
    if ((std::isinf(a) && b == 0) || (a == 0 && std::isinf(b))) return F(1.5);
    F p = fp_muladd<F>(c, F(3.0), a, b);
    return std::isnan(p) ? p : F(p / F(2.0));   // exact: halving
}
// register access helpers for scalar FP
inline float  getf(const V128& v) { return v.f32[0]; }
inline double getd(const V128& v) { return v.f64[0]; }
inline void setf(V128& v, float f) { v.u64[1] = 0; v.u64[0] = std::bit_cast<uint32_t>(f); }
inline void setd(V128& v, double d) { v.u64[1] = 0; v.u64[0] = std::bit_cast<uint64_t>(d); }
inline void seth(V128& v, uint16_t h) { v.u64[1] = 0; v.u64[0] = h; }

// ---------------------------------------------------------------------------------------------
// system registers handled inline
// ---------------------------------------------------------------------------------------------
inline uint64_t nzcv_get(const Ctx& c) { return (uint64_t(c.n) << 31) | (uint64_t(c.z) << 30) | (uint64_t(c.c) << 29) | (uint64_t(c.vf) << 28); }
inline void nzcv_set(Ctx& c, uint64_t v) { c.n = (v >> 31) & 1; c.z = (v >> 30) & 1; c.c = (v >> 29) & 1; c.vf = (v >> 28) & 1; }

// ---------------------------------------------------------------------------------------------
// Advanced SIMD (implemented in src/ops_simd.cpp); `w` is the encoding, kept for diagnostics only.
// ---------------------------------------------------------------------------------------------
void simd_three_same(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w);
void simd_three_diff(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w);
void simd_two_misc(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w);
void simd_across(Ctx& c, bool q, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w);
void simd_pair_scalar(Ctx& c, bool u, unsigned size, unsigned opcode, unsigned rd, unsigned rn, uint32_t w);
void simd_copy(Ctx& c, bool scalar, bool q, bool op, unsigned imm5, unsigned imm4, unsigned rd, unsigned rn, uint32_t w);
void simd_modimm(Ctx& c, bool q, bool op, unsigned cmode, unsigned o2, unsigned imm8, unsigned rd, uint32_t w);
void simd_shift_imm(Ctx& c, bool scalar, bool q, bool u, unsigned immhb, unsigned opcode, unsigned rd, unsigned rn, uint32_t w);
void simd_indexed(Ctx& c, bool scalar, bool q, bool u, unsigned size, unsigned opcode, unsigned hlm, unsigned rd, unsigned rn, unsigned rm, uint32_t w);
void simd_permute(Ctx& c, bool q, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w);
void simd_ext(Ctx& c, bool q, unsigned imm4, unsigned rd, unsigned rn, unsigned rm);
void simd_tbl(Ctx& c, bool q, unsigned len, bool tbx, unsigned rd, unsigned rn, unsigned rm);
void simd_ldst_multi(Ctx& c, bool q, bool load, unsigned opcode, unsigned size, unsigned rt, uint64_t addr, uint32_t w);
void simd_ldst_single(Ctx& c, bool q, bool load, unsigned R, unsigned opcode, unsigned S, unsigned size, unsigned rt, uint64_t addr, uint32_t w);
void simd_crypto(Ctx& c, unsigned kind, unsigned size, unsigned opcode, unsigned rd, unsigned rn, unsigned rm, uint32_t w);
extern void (*g_fatal_hook)(const char*, uint32_t);   // test hook (must not return); null in production
[[noreturn]] void fatal(const char* what, uint32_t word);

} // namespace nxrt::ops
