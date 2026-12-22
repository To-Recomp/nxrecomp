// Contract between generated code (front end) and the run-time. Both sides include this file.
#pragma once
#include <cstdint>
#include <cstddef>

namespace nxrt {

// 128-bit SIMD/FP register. Scalar FP uses the low bytes (upper bytes zeroed on writes, as on hardware).
union V128 {
    uint8_t  u8[16];  int8_t  s8[16];
    uint16_t u16[8];  int16_t s16[8];
    uint32_t u32[4];  int32_t s32[4];
    uint64_t u64[2];  int64_t s64[2];
    float    f32[4];  double  f64[2];
};
static_assert(sizeof(V128) == 16);

// One per guest thread. Generated functions take `Ctx&` and nothing else.
struct Ctx {
    uint64_t x[31];        // x0..x30 (x30 = link register). xzr is never stored.
    uint64_t sp;
    V128     v[32];
    // NZCV kept as four bytes (0 or 1): cheap to set from compares, cheap to test.
    uint8_t  n, z, c, vf;
    uint32_t fpcr, fpsr;
    uint64_t tpidr_el0;    // TLS pointer (guest address)
    uint64_t tpidrro_el0;  // read-only thread pointer (guest address of the kernel's thread-local region)
    uint64_t cntfrq_el0;   // 19200000
    // Exclusive monitor: address and the value seen by the last load-exclusive.
    uint64_t excl_addr;
    uint64_t excl_val;
    uint64_t excl_val2;    // second value seen by a load-exclusive pair (ldxp/ldaxp)
    uint8_t  excl_size;    // 0 = no monitor set
    uint8_t* mem;          // host pointer of guest address 0 (guest memory is one flat reservation)
    void*    rt;           // run-time (thread/process) back pointer, owned by the run-time
};

// Guest memory is a single host reservation: host = ctx.mem + guest address. The guest address
// space is limited to 39 bits (Horizon's AS39 / 36-bit layouts), so an address never overflows.
constexpr uint64_t kGuestAddressBits = 39;

// Function signature of every recompiled guest function and of every host (HLE) function that
// guest code can call. Arguments and result travel in ctx.x[0..7] / ctx.v[0..7] as in AAPCS64.
using GuestFn = void (*)(Ctx&);

} // namespace nxrt
