// host1x command stream parser (see video.hpp).
#include "nxrt/video.hpp"
#include <bit>

namespace nxrt {

void Host1xStream::write(uint32_t off, uint32_t v) {
    if (cls_ == 0x01) return;                          // host1x class: syncpoint waits and increments, nothing to do
    if (off == 0x10) { method0_ = v; return; }         // THI_METHOD0
    if (off == 0x11) { if (engine_) engine_->method(method0_, v); return; }   // THI_METHOD1
}

void Host1xStream::push(const uint32_t* w, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const uint32_t v = w[i];
        if (mask_) {                                   // MASK / SETCL payload: one word per set bit, lowest first
            uint32_t bit = uint32_t(std::countr_zero(mask_)); mask_ &= ~(1u << bit);
            write(offset_ + bit, v); continue;
        }
        if (count_) {
            count_--; write(offset_, v);
            if (incr_) offset_++;
            continue;
        }
        const uint32_t op = v >> 28, off = (v >> 16) & 0xFFF;
        switch (op) {
        case 0: cls_ = (v >> 6) & 0x3FF; offset_ = off; mask_ = v & 0x3F; break;          // SETCL
        case 1: case 2: offset_ = off; count_ = v & 0xFFFF; incr_ = op == 1; break;         // INCR / NONINCR
        case 3: offset_ = off; mask_ = v & 0xFFFF; break;                                   // MASK
        case 4: write(off, v & 0xFFFF); break;                                              // IMM
        default: break;                                                                     // RESTART, GATHER, EXTEND: no effect here
        }
    }
}

} // namespace nxrt
