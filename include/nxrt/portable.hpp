// Portable bit tricks (clz, ctz, popcount, bswap, rbit, 64x64->128 multiply high) for GCC/Clang/MSVC.
#pragma once
#include <cstdint>
#include <bit>

namespace nxrt {
inline uint32_t clz32(uint32_t x) { return uint32_t(std::countl_zero(x)); }
inline uint64_t clz64(uint64_t x) { return uint64_t(std::countl_zero(x)); }
inline uint32_t popcnt64(uint64_t x) { return uint32_t(std::popcount(x)); }
inline uint32_t bswap32(uint32_t x) { return (x >> 24) | ((x >> 8) & 0xFF00u) | ((x << 8) & 0xFF0000u) | (x << 24); }
inline uint64_t bswap64(uint64_t x) { return (uint64_t(bswap32(uint32_t(x))) << 32) | bswap32(uint32_t(x >> 32)); }
inline uint16_t bswap16(uint16_t x) { return uint16_t((x >> 8) | (x << 8)); }
inline uint64_t umulh(uint64_t a, uint64_t b) {
    uint64_t a0 = uint32_t(a), a1 = a >> 32, b0 = uint32_t(b), b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + uint32_t(p01) + uint32_t(p10);
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}
inline uint64_t smulh(int64_t a, int64_t b) {
    uint64_t hi = umulh(uint64_t(a), uint64_t(b));
    if (a < 0) hi -= uint64_t(b);
    if (b < 0) hi -= uint64_t(a);
    return hi;
}
} // namespace nxrt
