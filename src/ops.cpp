// Out-of-line helpers for generated code (non-SIMD): see include/nxrt/ops.hpp.
#include "nxrt/ops.hpp"
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <thread>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <xmmintrin.h>
#define NXRT_X86_MXCSR 1
#endif

namespace nxrt::ops {

void (*g_fatal_hook)(const char*, uint32_t) = nullptr;
[[noreturn]] void fatal(const char* what, uint32_t word) {
    if (g_fatal_hook) g_fatal_hook(what, word);          // differential tests throw from here
    std::fprintf(stderr, "nxrt: %s (encoding 0x%08x)\n", what, word);
    std::abort();
}

static std::atomic_flag g_pair_lock = ATOMIC_FLAG_INIT;
void pair_lock() { while (g_pair_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield(); }
void pair_unlock() { g_pair_lock.clear(std::memory_order_release); }
void cpu_relax() { std::this_thread::yield(); }

uint32_t crc32_update(uint32_t acc, uint64_t data, unsigned nbytes, bool castagnoli) {
    const uint32_t poly = castagnoli ? 0x82F63B78u : 0xEDB88320u;
    for (unsigned b = 0; b < nbytes; ++b) {
        acc ^= uint32_t(data >> (8 * b)) & 0xFF;
        for (int k = 0; k < 8; ++k) acc = (acc >> 1) ^ (poly & (0u - (acc & 1)));
    }
    return acc;
}

void fpcr_write(Ctx& c, uint32_t v) {
    c.fpcr = v & 0x07FF9F07u;
    switch ((v >> 22) & 3) {
    case 0: std::fesetround(FE_TONEAREST); break;
    case 1: std::fesetround(FE_UPWARD); break;
    case 2: std::fesetround(FE_DOWNWARD); break;
    default: std::fesetround(FE_TOWARDZERO); break;
    }
#ifdef NXRT_X86_MXCSR
    unsigned m = _mm_getcsr() & ~0x8040u;
    if (v & (1u << 24)) m |= 0x8040u;           // FTZ | DAZ
    _mm_setcsr(m);
#endif
}

// ---- precision conversion -------------------------------------------------------------------
namespace {
double half_to_double(uint16_t h) {
    int sign = h >> 15, e = (h >> 10) & 31, f = h & 0x3FF;
    double v;
    if (e == 0) v = std::ldexp(double(f), -24);
    else if (e == 31) v = f ? std::nan("") : HUGE_VAL;
    else v = std::ldexp(double(1024 + f), e - 25);
    return sign ? -v : v;
}
// round a finite double to half bits using FPCR rounding mode `mode` (0 N, 1 P, 2 M, 3 Z)
uint16_t double_to_half(Ctx& c, double d, unsigned mode) {
    uint16_t sign = std::signbit(d) ? 0x8000 : 0;
    double a = std::fabs(d);
    if (a == 0) return sign;
    if (std::isinf(a)) return sign | 0x7C00;
    int ex;
    std::frexp(a, &ex);            // a = m * 2^ex, m in [0.5,1): floor(log2 a) = ex-1
    int E = ex - 1;
    if (E < -14) E = -14;
    double q = std::ldexp(1.0, E - 10);
    double n = a / q;               // exact
    double fl = std::floor(n), fr = n - fl;
    bool neg = sign != 0, inc = false;
    switch (mode) {
    case 0: inc = fr > 0.5 || (fr == 0.5 && std::fmod(fl, 2.0) != 0); break;
    case 1: inc = fr > 0 && !neg; break;
    case 2: inc = fr > 0 && neg; break;
    default: break;
    }
    if (fr != 0) c.fpsr |= 0x10;
    double r = (fl + (inc ? 1 : 0)) * q;
    if (r >= 65536.0) {
        c.fpsr |= 0x4 | 0x10;
        bool to_inf = mode == 0 || (mode == 1 && !neg) || (mode == 2 && neg);
        return sign | (to_inf ? 0x7C00 : 0x7BFF);
    }
    int re; double m = std::frexp(r, &re);
    if (r < std::ldexp(1.0, -14)) return sign | uint16_t(std::ldexp(r, 24));       // subnormal / zero
    uint16_t frac = uint16_t(std::ldexp(m * 2 - 1, 10));
    return sign | uint16_t(((re - 1 + 15) << 10) | frac);
}
} // namespace

uint16_t f64_to_f16(Ctx& c, double v) { return double_to_half(c, v, fpcr_rmode(c)); }
uint16_t f32_to_f16(Ctx& c, float v) { return double_to_half(c, double(v), fpcr_rmode(c)); }
float f16_to_f32(Ctx&, uint16_t h) { return float(half_to_double(h)); }

uint64_t fcvt_prec(Ctx& c, uint64_t bits, unsigned from, unsigned to) {
    if (c.fpcr & (1u << 26)) fatal("alternative half precision (FPCR.AHP) is not supported", 0);
    const unsigned fw = from == 0 ? 32 : from == 1 ? 64 : 16, tw = to == 0 ? 32 : to == 1 ? 64 : 16;
    const unsigned ffrac = fw == 32 ? 23 : fw == 64 ? 52 : 10, tfrac = tw == 32 ? 23 : tw == 64 ? 52 : 10;
    const unsigned fexp = fw - 1 - ffrac;
    uint64_t sign = (bits >> (fw - 1)) & 1, frac = bits & ((1ull << ffrac) - 1), ex = (bits >> ffrac) & ((1ull << fexp) - 1);
    if (ex == (1ull << fexp) - 1 && frac) {        // NaN
        bool snan = !(frac >> (ffrac - 1));
        if (snan) fp_ioc(c);
        if (fpcr_dn(c)) sign = 0, frac = 1ull << (tfrac - 1), ex = (1ull << (tw - 1 - tfrac)) - 1;
        else {
            frac = ffrac > tfrac ? frac >> (ffrac - tfrac) : frac << (tfrac - ffrac);
            frac |= 1ull << (tfrac - 1);
            ex = (1ull << (tw - 1 - tfrac)) - 1;
        }
        return (sign << (tw - 1)) | (ex << tfrac) | frac;
    }
    double d;
    if (from == 0) { float f; uint32_t b = uint32_t(bits); std::memcpy(&f, &b, 4); f = fz_in(c, f); d = double(f); }
    else if (from == 1) { std::memcpy(&d, &bits, 8); d = fz_in(c, d); }
    else d = half_to_double(uint16_t(bits));
    if (to == 1) { uint64_t o; std::memcpy(&o, &d, 8); return o; }
    if (to == 0) { float f = float(d); uint32_t o; std::memcpy(&o, &f, 4); return o; }
    return double_to_half(c, d, fpcr_rmode(c));
}

// ---- reciprocal estimates (ARM pseudocode FPRecipEstimate / FPRSqrtEstimate) ---------------------
namespace {
int recip_estimate(int a) {          // a in [256, 511]
    a = a * 2 + 1;
    int b = (1 << 19) / a;
    return (b + 1) / 2;
}
int rsqrt_estimate(int a) {          // a in [128, 511]
    if (a < 256) a = a * 2 + 1;
    else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    int b = 512;
    while (int64_t(a) * (b + 1) * (b + 1) < (1ll << 28)) ++b;
    return (b + 1) / 2;
}
struct Layout { unsigned width, fracbits, expbits; };
constexpr Layout L32{32, 23, 8}, L64{64, 52, 11};

uint64_t frecpe_gen(Ctx& c, uint64_t op, Layout L) {
    const uint64_t expmax = (1ull << L.expbits) - 1;
    uint64_t sign = op >> (L.width - 1), exp = (op >> L.fracbits) & expmax, frac = op & ((1ull << L.fracbits) - 1);
    const uint64_t inf = (expmax << L.fracbits), qbit = 1ull << (L.fracbits - 1), signbit = sign << (L.width - 1);
    bool fz = (c.fpcr >> 24) & 1;
    if (exp == expmax && frac) {            // NaN
        if (!(frac & qbit)) fp_ioc(c);
        if (fpcr_dn(c)) return inf | qbit;
        return op | qbit;
    }
    if (exp == expmax) return signbit;      // infinity -> zero
    if (exp == 0 && (frac == 0 || fz)) { c.fpsr |= 2; return signbit | inf; }   // zero -> infinity (DZC)
    // fraction as 52 bit field
    uint64_t f52 = frac << (52 - L.fracbits);
    int64_t e = int64_t(exp);
    if (exp == 0) {
        if (!(f52 >> 51)) { e = -1; f52 = (f52 << 2) & ((1ull << 52) - 1); }
        else f52 = (f52 << 1) & ((1ull << 52) - 1);
    }
    const int64_t bias = (1 << (L.expbits - 1)) - 1;
    uint64_t scaled = (1ull << 8) | (f52 >> 44);          // '1' : fraction<51:44>
    int64_t result_exp = (L.width == 32 ? 253 : 2045) - e;
    // exact real value for the overflow / underflow tests
    double value = (exp == 0) ? std::ldexp(double(frac), -int(L.fracbits) + 1 - int(bias)) : std::ldexp(1.0 + double(frac) / double(1ull << L.fracbits), int(exp) - int(bias));
    if (L.width == 32 ? value < std::ldexp(1.0, -128) : value < std::ldexp(1.0, -1024)) {
        c.fpsr |= 0x4 | 0x10;
        unsigned rm = fpcr_rmode(c);
        bool to_inf = rm == 0 || (rm == 1 && !sign) || (rm == 2 && sign);
        return to_inf ? (signbit | inf) : (signbit | (inf - 1));
    }
    if (fz && (L.width == 32 ? value >= std::ldexp(1.0, 126) : value >= std::ldexp(1.0, 1022))) { c.fpsr |= 0x8; return signbit; }
    uint64_t estimate = uint64_t(recip_estimate(int(scaled)));
    uint64_t fr = (estimate & 0xFF) << 44;
    if (result_exp == 0) fr = (1ull << 51) | (fr >> 1);
    else if (result_exp == -1) { fr = (1ull << 50) | (fr >> 2); result_exp = 0; }
    return signbit | (uint64_t(result_exp) << L.fracbits) | (fr >> (52 - L.fracbits));
}

uint64_t frsqrte_gen(Ctx& c, uint64_t op, Layout L) {
    const uint64_t expmax = (1ull << L.expbits) - 1;
    uint64_t sign = op >> (L.width - 1), exp = (op >> L.fracbits) & expmax, frac = op & ((1ull << L.fracbits) - 1);
    const uint64_t inf = (expmax << L.fracbits), qbit = 1ull << (L.fracbits - 1), signbit = sign << (L.width - 1);
    bool fz = (c.fpcr >> 24) & 1;
    if (exp == expmax && frac) {
        if (!(frac & qbit)) fp_ioc(c);
        if (fpcr_dn(c)) return inf | qbit;
        return op | qbit;
    }
    bool zero = exp == 0 && (frac == 0 || fz);
    if (zero) { c.fpsr |= 2; return signbit | inf; }
    if (sign) { fp_ioc(c); return inf | qbit; }
    if (exp == expmax) return 0;
    uint64_t f52 = frac << (52 - L.fracbits);
    int64_t e = int64_t(exp);
    if (exp == 0) {
        while (!(f52 >> 51)) { f52 = (f52 << 1) & ((1ull << 52) - 1); --e; }
        f52 = (f52 << 1) & ((1ull << 52) - 1);
    }
    uint64_t scaled;
    if (!(e & 1)) scaled = (1ull << 8) | (f52 >> 44);          // '1':fraction<51:44>  -> 9 bits
    else scaled = (1ull << 7) | (f52 >> 45);                   // '01':fraction<51:45> -> 9 bits
    int64_t num = L.width == 32 ? 380 : 3068;
    int64_t result_exp = (num - e);
    result_exp = result_exp >= 0 ? result_exp / 2 : -((-result_exp + 1) / 2);   // DIV rounds toward -inf for the (never negative here) general case
    uint64_t estimate = uint64_t(rsqrt_estimate(int(scaled)));
    return (uint64_t(result_exp) << L.fracbits) | (((estimate & 0xFF) << 44) >> (52 - L.fracbits));
}
} // namespace

uint32_t frecpe32(Ctx& c, uint32_t v) { return uint32_t(frecpe_gen(c, v, L32)); }
uint64_t frecpe64(Ctx& c, uint64_t v) { return frecpe_gen(c, v, L64); }
uint32_t frsqrte32(Ctx& c, uint32_t v) { return uint32_t(frsqrte_gen(c, v, L32)); }
uint64_t frsqrte64(Ctx& c, uint64_t v) { return frsqrte_gen(c, v, L64); }

} // namespace nxrt::ops
