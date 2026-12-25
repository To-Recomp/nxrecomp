// VIC: the video image compositor. Takes the pictures NVDEC decoded (found by the device address of the slot's luma surface)
// and writes them into the output surface the game later samples: 8-bit RGB(A) or NV12, pitch linear or block linear.
// One slot is composed (the whole picture scaled to the whole output surface); blending, filters and colour matrices of the
// configuration block are not applied: the picture is converted with BT.709 (BT.601 below 720 lines), limited range.
#include "nxrt/video.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace nxrt {
namespace {

constexpr uint32_t kA8B8G8R8 = 31, kA8R8G8B8 = 32, kB8G8R8A8 = 33, kR8G8B8A8 = 34, kX8B8G8R8 = 35, kX8R8G8B8 = 36, kB8G8R8X8 = 37, kR8G8B8X8 = 38;
constexpr uint32_t kY8_U8V8_N420 = 67, kY8_V8U8_N420 = 68;

template <class T> T rd(const uint8_t* b, size_t off) { T v; std::memcpy(&v, b + off, sizeof(T)); return v; }

inline uint32_t gob_offset(uint32_t x, uint32_t y) {          // Maxwell/Tegra X1 address swizzle inside a 64x8 byte gob
    return ((x & 63) >> 5) * 256 + ((y & 7) >> 1) * 64 + ((x & 31) >> 4) * 32 + (y & 1) * 16 + (x & 15);
}

struct Surface {
    uint8_t* mem = nullptr; size_t size = 0;
    bool block_linear = false; uint32_t gob_h = 1;           // gobs per block
    uint32_t row_bytes = 0, rows = 0, pitch = 0;
    // Bytes the surface occupies.
    static size_t needed(bool bl, uint32_t gob_h, uint32_t row_bytes, uint32_t rows, uint32_t pitch) {
        if (!bl) return size_t(pitch) * rows;
        size_t gobs_x = (row_bytes + 63) / 64, blocks_y = (rows + 8 * gob_h - 1) / (8 * gob_h);
        return gobs_x * blocks_y * gob_h * 512;
    }
    // Copy a packed row-major image (row_bytes x rows) in.
    void store(const uint8_t* src) const {
        if (!block_linear) { for (uint32_t y = 0; y < rows; y++) std::memcpy(mem + size_t(y) * pitch, src + size_t(y) * row_bytes, row_bytes); return; }
        const size_t gobs_x = (row_bytes + 63) / 64;
        for (uint32_t y = 0; y < rows; y++) {
            const size_t gob_row = (y >> 3) / gob_h, in_block = (y >> 3) % gob_h;
            const uint8_t* s = src + size_t(y) * row_bytes;
            for (uint32_t x = 0; x < row_bytes; x++) mem[((gob_row * gobs_x + (x >> 6)) * gob_h + in_block) * 512 + gob_offset(x, y)] = s[x];
        }
    }
};

class Vic : public VideoEngine {
public:
    explicit Vic(Process& p) : p_(p) {}
    void method(uint32_t m, uint32_t a) override {
        if (m < 0x500) r_[m] = a;
        if (p_.cfg.log_services) p_.log("vic", "method 0x%03x = 0x%08x", m, a);
        if (m == 0xC0) execute();
    }
private:
    uint64_t addr(uint32_t m) const { return uint64_t(r_[m]) << 8; }

    void execute() {
        const uint8_t* c = nv_device_ptr(p_, addr(0x1C2), 0x610);                 // configuration block (VIC method 0x708)
        if (!c) { std::fprintf(stderr, "[vic] configuration block is not mapped\n"); return; }
        const uint32_t w0 = rd<uint32_t>(c, 0x20), w1 = rd<uint32_t>(c, 0x24), w2 = rd<uint32_t>(c, 0x28), w3 = rd<uint32_t>(c, 0x2C);
        const uint32_t fmt = w0 & 0x7F, kind = (w0 >> 11) & 15, bh_log2 = (w0 >> 15) & 15;
        const uint32_t out_w = (w1 & 0x3FFF) + 1, out_h = ((w1 >> 14) & 0x3FFF) + 1;
        const uint32_t luma_w = (w2 & 0x3FFF) + 1, luma_h = ((w2 >> 14) & 0x3FFF) + 1;
        const uint32_t chroma_w = (w3 & 0x3FFF) + 1, chroma_h = ((w3 >> 14) & 0x3FFF) + 1;
        std::shared_ptr<const DecodedFrame> frame;
        for (int i = 0; i < 8 && !frame; i++) {
            if (!(rd<uint64_t>(c, 0x90 + size_t(i) * 0xB0) & 1)) continue;        // slot_enable
            frame = video_take_frame(p_, nv_surface_key(p_, uint64_t(r_[0x100 + i * 24]) << 8));
        }
        if (p_.cfg.log_services) p_.log("vic", "execute: format %u kind %u block %u out %ux%u luma %ux%u chroma %ux%u frame %s", fmt, kind, 1u << bh_log2, out_w, out_h, luma_w, luma_h, chroma_w, chroma_h, frame ? "yes" : "no");
        if (!frame && wrote_) return;                                          // nothing new: the surface keeps its last picture
        const bool bl = kind != 0; const uint32_t gob_h = 1u << std::min(bh_log2, 5u);
        const uint32_t w = std::min(out_w, luma_w), h = std::min(out_h, luma_h);

        auto sample = [&](int x, int y, int& Y, int& U, int& V) {
            if (!frame) { Y = 16; U = V = 128; return; }
            int sx = int(uint64_t(uint32_t(x)) * uint64_t(frame->width) / w), sy = int(uint64_t(uint32_t(y)) * uint64_t(frame->height) / h);
            Y = frame->y[size_t(sy) * size_t(frame->width) + size_t(sx)];
            size_t ci = size_t(sy / 2) * size_t((frame->width + 1) / 2) + size_t(sx / 2);
            U = frame->u[ci]; V = frame->v[ci];
        };
        const bool hd = (frame ? frame->height : int(h)) >= 720;
        // fixed point (16.16) limited range YCbCr -> RGB
        const int cr_r = hd ? 103206 : 91881, cb_g = hd ? 12276 : 22554, cr_g = hd ? 30679 : 46802, cb_b = hd ? 121609 : 116130;
        auto rgb = [&](int Y, int U, int V, uint8_t* o) {
            int y = (Y - 16) * 76309, u = U - 128, v = V - 128;
            auto clamp = [](int x) { return uint8_t(x < 0 ? 0 : x > 255 ? 255 : x); };
            o[0] = clamp((y + cr_r * v + 32768) >> 16); o[1] = clamp((y - cb_g * u - cr_g * v + 32768) >> 16); o[2] = clamp((y + cb_b * u + 32768) >> 16);
        };

        if (fmt >= kA8B8G8R8 && fmt <= kR8G8B8X8) {
            Surface s; s.block_linear = bl; s.gob_h = gob_h; s.row_bytes = luma_w * 4; s.rows = luma_h; s.pitch = (luma_w * 4 + 15) & ~15u;
            s.size = Surface::needed(bl, gob_h, s.row_bytes, s.rows, s.pitch);
            s.mem = nv_device_ptr(p_, addr(0x1C8), s.size);
            if (!s.mem) { std::fprintf(stderr, "[vic] output surface (%zu bytes) is not mapped\n", s.size); return; }
            std::vector<uint8_t> img(size_t(s.row_bytes) * s.rows, 0);
            // byte positions of R, G, B, A inside a pixel
            int pr = 0, pg = 1, pb = 2, pa = 3;
            switch (fmt) {
            case kA8B8G8R8: case kX8B8G8R8: break;
            case kA8R8G8B8: case kX8R8G8B8: pr = 2; pb = 0; break;
            case kB8G8R8A8: case kB8G8R8X8: pr = 1; pg = 2; pb = 3; pa = 0; break;       // bytes A R G B... (memory order of a big-endian name)
            case kR8G8B8A8: case kR8G8B8X8: pr = 3; pg = 2; pb = 1; pa = 0; break;
            default: break;
            }
            for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
                int Y, U, V; sample(int(x), int(y), Y, U, V);
                uint8_t px[3]; rgb(Y, U, V, px);
                uint8_t* o = &img[(size_t(y) * luma_w + x) * 4];
                o[pr] = px[0]; o[pg] = px[1]; o[pb] = px[2]; o[pa] = 255;
            }
            s.store(img.data());
        } else if (fmt == kY8_V8U8_N420 || fmt == kY8_U8V8_N420) {
            Surface sy; sy.block_linear = bl; sy.gob_h = gob_h; sy.row_bytes = luma_w; sy.rows = luma_h; sy.pitch = (luma_w + 15) & ~15u;
            Surface sc; sc.block_linear = bl; sc.gob_h = gob_h; sc.row_bytes = chroma_w * 2; sc.rows = chroma_h; sc.pitch = (chroma_w * 2 + 15) & ~15u;
            sy.size = Surface::needed(bl, gob_h, sy.row_bytes, sy.rows, sy.pitch); sc.size = Surface::needed(bl, gob_h, sc.row_bytes, sc.rows, sc.pitch);
            sy.mem = nv_device_ptr(p_, addr(0x1C8), sy.size); sc.mem = nv_device_ptr(p_, addr(0x1C9), sc.size);
            if (!sy.mem || !sc.mem) { std::fprintf(stderr, "[vic] output planes are not mapped\n"); return; }
            std::vector<uint8_t> ly(size_t(luma_w) * luma_h, 16), lc(size_t(chroma_w) * 2 * chroma_h, 128);
            const bool vu = fmt == kY8_V8U8_N420;                                       // V8U8 names the 16-bit word: U comes first in memory
            for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) { int Y, U, V; sample(int(x), int(y), Y, U, V); ly[size_t(y) * luma_w + x] = uint8_t(Y); }
            for (uint32_t y = 0; y < std::min(chroma_h, (h + 1) / 2); y++) for (uint32_t x = 0; x < std::min(chroma_w, (w + 1) / 2); x++) {
                int Y, U, V; sample(int(x * 2), int(y * 2), Y, U, V);
                uint8_t* o = &lc[(size_t(y) * chroma_w + x) * 2]; o[0] = uint8_t(vu ? U : V); o[1] = uint8_t(vu ? V : U);
            }
            sy.store(ly.data()); sc.store(lc.data());
        } else {
            if (!warned_fmt_++) std::fprintf(stderr, "[vic] output pixel format %u is not supported\n", fmt);
            return;
        }
        wrote_ = true;
    }
    Process& p_;
    uint32_t r_[0x500] = {};
    bool wrote_ = false; int warned_fmt_ = 0;
};
}
std::unique_ptr<VideoEngine> make_vic_engine(Process& p) { return std::make_unique<Vic>(p); }
}
