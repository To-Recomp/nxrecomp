// NVN texture formats and the block-linear texture layout.
#include "model.hpp"
#include "gl_api.hpp"
#include <algorithm>
#include <array>
#include <cstring>

namespace nxrt::nvn {
using namespace gl;

namespace {

constexpr uint32_t GL_RGB9_E5 = 0x8C3D, GL_UNSIGNED_INT_5_9_9_9_REV = 0x8C3E, GL_COMPRESSED_RGB_S3TC_DXT1_EXT = 0x83F0, GL_BGRA_ = 0x80E1;

struct Table {
    std::array<FormatInfo, 0xA3> t{};
    void row(uint32_t nvn, const char* name, uint32_t gi, uint32_t gf, uint32_t gt, uint8_t bytes, uint8_t comps, Kind k, bool srgb = false) {
        FormatInfo& f = t[nvn];
        f = {nvn, name, gi, gf, gt, bytes, 1, 1, comps, k, false, srgb, true};
    }
    void comp(uint32_t nvn, const char* name, uint32_t gi, uint8_t bytes, uint8_t bw, uint8_t bh, bool srgb = false, Kind k = Kind::UNorm) {
        t[nvn] = {nvn, name, gi, 0, 0, bytes, bw, bh, 4, k, true, srgb, true};
    }
    Table() {
        for (uint32_t i = 0; i < t.size(); i++) { t[i].nvn = i; t[i].name = "unknown"; }
        t[0].name = "NONE";
#define R(n, gi, gf, gt, by, co, k) row(NVN_FORMAT_##n, #n, gi, gf, gt, by, co, Kind::k)
        R(R8, GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, 1, UNorm);        R(R8SN, GL_R8_SNORM, GL_RED, GL_BYTE, 1, 1, SNorm);
        R(R8UI, GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE, 1, 1, UInt); R(R8I, GL_R8I, GL_RED_INTEGER, GL_BYTE, 1, 1, SInt);
        R(R16F, GL_R16F, GL_RED, GL_HALF_FLOAT, 2, 1, Float);       R(R16, GL_R16, GL_RED, GL_UNSIGNED_SHORT, 2, 1, UNorm);
        R(R16SN, GL_R16_SNORM, GL_RED, GL_SHORT, 2, 1, SNorm);      R(R16UI, GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, 2, 1, UInt);
        R(R16I, GL_R16I, GL_RED_INTEGER, GL_SHORT, 2, 1, SInt);     R(R32F, GL_R32F, GL_RED, GL_FLOAT, 4, 1, Float);
        R(R32UI, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, 4, 1, UInt); R(R32I, GL_R32I, GL_RED_INTEGER, GL_INT, 4, 1, SInt);
        R(RG8, GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, 2, UNorm);       R(RG8SN, GL_RG8_SNORM, GL_RG, GL_BYTE, 2, 2, SNorm);
        R(RG8UI, GL_RG8UI, GL_RG_INTEGER, GL_UNSIGNED_BYTE, 2, 2, UInt); R(RG8I, GL_RG8I, GL_RG_INTEGER, GL_BYTE, 2, 2, SInt);
        R(RG16F, GL_RG16F, GL_RG, GL_HALF_FLOAT, 4, 2, Float);      R(RG16, GL_RG16, GL_RG, GL_UNSIGNED_SHORT, 4, 2, UNorm);
        R(RG16SN, GL_RG16_SNORM, GL_RG, GL_SHORT, 4, 2, SNorm);     R(RG16UI, GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT, 4, 2, UInt);
        R(RG16I, GL_RG16I, GL_RG_INTEGER, GL_SHORT, 4, 2, SInt);    R(RG32F, GL_RG32F, GL_RG, GL_FLOAT, 8, 2, Float);
        R(RG32UI, GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT, 8, 2, UInt); R(RG32I, GL_RG32I, GL_RG_INTEGER, GL_INT, 8, 2, SInt);
        R(RGB8, GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, 3, 3, UNorm);    R(RGB8SN, GL_RGB8_SNORM, GL_RGB, GL_BYTE, 3, 3, SNorm);
        R(RGB8UI, GL_RGB8UI, GL_RGB_INTEGER, GL_UNSIGNED_BYTE, 3, 3, UInt); R(RGB8I, GL_RGB8I, GL_RGB_INTEGER, GL_BYTE, 3, 3, SInt);
        R(RGB16F, GL_RGB16F, GL_RGB, GL_HALF_FLOAT, 6, 3, Float);   R(RGB16, GL_RGB16, GL_RGB, GL_UNSIGNED_SHORT, 6, 3, UNorm);
        R(RGB16SN, GL_RGB16_SNORM, GL_RGB, GL_SHORT, 6, 3, SNorm);  R(RGB16UI, GL_RGB16UI, GL_RGB_INTEGER, GL_UNSIGNED_SHORT, 6, 3, UInt);
        R(RGB16I, GL_RGB16I, GL_RGB_INTEGER, GL_SHORT, 6, 3, SInt); R(RGB32F, GL_RGB32F, GL_RGB, GL_FLOAT, 12, 3, Float);
        R(RGB32UI, GL_RGB32UI, GL_RGB_INTEGER, GL_UNSIGNED_INT, 12, 3, UInt); R(RGB32I, GL_RGB32I, GL_RGB_INTEGER, GL_INT, 12, 3, SInt);
        R(RGBA8, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 4, UNorm); R(RGBA8SN, GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, 4, 4, SNorm);
        R(RGBA8UI, GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4, 4, UInt); R(RGBA8I, GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, 4, 4, SInt);
        R(RGBA16F, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8, 4, Float); R(RGBA16, GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT, 8, 4, UNorm);
        R(RGBA16SN, GL_RGBA16_SNORM, GL_RGBA, GL_SHORT, 8, 4, SNorm); R(RGBA16UI, GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, 8, 4, UInt);
        R(RGBA16I, GL_RGBA16I, GL_RGBA_INTEGER, GL_SHORT, 8, 4, SInt); R(RGBA32F, GL_RGBA32F, GL_RGBA, GL_FLOAT, 16, 4, Float);
        R(RGBA32UI, GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16, 4, UInt); R(RGBA32I, GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, 16, 4, SInt);
        R(STENCIL8, GL_STENCIL_INDEX8, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, 1, 1, Stencil);
        R(DEPTH16, GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, 2, 1, Depth);
        R(DEPTH24, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, 4, 1, Depth);
        R(DEPTH32F, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 4, 1, Depth);
        R(DEPTH24_STENCIL8, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 4, 2, DepthStencil);
        R(DEPTH32F_STENCIL8, GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 8, 2, DepthStencil);
        R(RGBA4, GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2, 4, UNorm); R(RGB5A1, GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2, 4, UNorm);
        R(RGB565, GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2, 3, UNorm);
        R(RGB10A2, GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4, 4, UNorm);
        R(RGB10A2UI, GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, 4, 4, UInt);
        R(R11G11B10F, GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, 4, 3, Float);
        R(RGB9E5F, GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV, 4, 3, Float);
#undef R
        row(NVN_FORMAT_RGBA8_SRGB, "RGBA8_SRGB", GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm, true);
        row(NVN_FORMAT_RGBX8_SRGB, "RGBX8_SRGB", GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm, true);
        row(NVN_FORMAT_BGRA8, "BGRA8", GL_RGBA8, GL_BGRA_, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm);
        row(NVN_FORMAT_BGRX8, "BGRX8", GL_RGBA8, GL_BGRA_, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm);
        row(NVN_FORMAT_BGRA8_SRGB, "BGRA8_SRGB", GL_SRGB8_ALPHA8, GL_BGRA_, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm, true);
        row(NVN_FORMAT_BGRX8_SRGB, "BGRX8_SRGB", GL_SRGB8_ALPHA8, GL_BGRA_, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm, true);
        row(NVN_FORMAT_RGBX8, "RGBX8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 4, Kind::UNorm);
        comp(NVN_FORMAT_RGB_DXT1, "RGB_DXT1", GL_COMPRESSED_RGB_S3TC_DXT1_EXT, 8, 4, 4);
        comp(NVN_FORMAT_RGBA_DXT1, "RGBA_DXT1", GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 4, 4);
        comp(NVN_FORMAT_RGBA_DXT3, "RGBA_DXT3", GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 16, 4, 4);
        comp(NVN_FORMAT_RGBA_DXT5, "RGBA_DXT5", GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 16, 4, 4);
        comp(NVN_FORMAT_RGB_DXT1_SRGB, "RGB_DXT1_SRGB", GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, 8, 4, 4, true);
        comp(NVN_FORMAT_RGBA_DXT1_SRGB, "RGBA_DXT1_SRGB", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT, 8, 4, 4, true);
        comp(NVN_FORMAT_RGBA_DXT3_SRGB, "RGBA_DXT3_SRGB", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT, 16, 4, 4, true);
        comp(NVN_FORMAT_RGBA_DXT5_SRGB, "RGBA_DXT5_SRGB", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, 16, 4, 4, true);
        comp(NVN_FORMAT_RGTC1_UNORM, "RGTC1_UNORM", GL_COMPRESSED_RED_RGTC1, 8, 4, 4);
        comp(NVN_FORMAT_RGTC1_SNORM, "RGTC1_SNORM", GL_COMPRESSED_SIGNED_RED_RGTC1, 8, 4, 4, false, Kind::SNorm);
        comp(NVN_FORMAT_RGTC2_UNORM, "RGTC2_UNORM", GL_COMPRESSED_RG_RGTC2, 16, 4, 4);
        comp(NVN_FORMAT_RGTC2_SNORM, "RGTC2_SNORM", GL_COMPRESSED_SIGNED_RG_RGTC2, 16, 4, 4, false, Kind::SNorm);
        comp(NVN_FORMAT_BPTC_UNORM, "BPTC_UNORM", GL_COMPRESSED_RGBA_BPTC_UNORM, 16, 4, 4);
        comp(NVN_FORMAT_BPTC_UNORM_SRGB, "BPTC_UNORM_SRGB", GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, 16, 4, 4, true);
        comp(NVN_FORMAT_BPTC_SFLOAT, "BPTC_SFLOAT", GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT, 16, 4, 4, false, Kind::Float);
        comp(NVN_FORMAT_BPTC_UFLOAT, "BPTC_UFLOAT", GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT, 16, 4, 4, false, Kind::Float);
        static const uint8_t astc[14][2] = {{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
        for (uint32_t i = 0; i < 14; i++) {
            comp(NVN_FORMAT_RGBA_ASTC_4x4 + i, "ASTC", GL_COMPRESSED_RGBA_ASTC_4x4_KHR + i, 16, astc[i][0], astc[i][1]);
            comp(NVN_FORMAT_RGBA_ASTC_4x4_SRGB + i, "ASTC_SRGB", GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR + i, 16, astc[i][0], astc[i][1], true);
        }
    }
};
const Table& table() { static const Table t; return t; }

uint32_t ceil_div(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
uint64_t align_to(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// Gobs per block for a level of `hb` block rows: the largest of 1..16 that a level of that height still fills. A level is cut to half the block height while 1.5 x its
// rows fit in half a block (3 * hb <= 16 * bh): 10 rows -> 1, 11..21 -> 2, 22..42 -> 4, 43..85 -> 8, more -> 16. Measured on the game's own textures, by
// de-swizzling them with every block height: BC3 116x40 (10 rows) is 1, 300x44 (11) and 76x76 (19) are 2, 192x192 (48) and 300x300 (75) are 8.
uint32_t block_height(uint32_t hb) {
    uint32_t bh = 16;
    while (bh > 1 && 3 * hb <= bh * 16) bh >>= 1;
    return bh;
}
// Byte offset inside one 64x8 gob (Maxwell/Tegra X1 address swizzle).
inline uint32_t gob_offset(uint32_t x, uint32_t y) {
    return ((x & 63) >> 5) * 256 + ((y & 7) >> 1) * 64 + ((x & 31) >> 4) * 32 + (y & 1) * 16 + (x & 15);
}

} // namespace

const FormatInfo& format_info(uint32_t f) {
    const Table& t = table();
    if (f < t.t.size()) return t.t[f];
    static const FormatInfo unknown{0, "unknown", 0, 0, 0, 0, 1, 1, 0, Kind::UNorm, false, false, false};
    return unknown;
}

int TexDesc::layers() const {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D_ARRAY: case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return std::max(depth, 1);
    case NVN_TEXTURE_TARGET_CUBEMAP: return 6;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return 6 * std::max(depth, 1);
    default: return 1;
    }
}
bool TexDesc::is_array_like() const { return layers() > 1 || target == NVN_TEXTURE_TARGET_1D_ARRAY || target == NVN_TEXTURE_TARGET_2D_ARRAY; }

bool SamplerDesc::operator==(const SamplerDesc& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }

TexLayout compute_layout(const TexDesc& d) {
    const FormatInfo& fi = format_info(d.format);
    TexLayout L;
    uint32_t nlev = uint32_t(std::max(d.levels, 1));
    bool volume = d.target == NVN_TEXTURE_TARGET_3D;
    uint64_t off = 0;
    uint32_t bh0 = 1;
    for (uint32_t i = 0; i < nlev; i++) {
        LevelLayout l;
        l.w = std::max(1, d.width >> i); l.h = std::max(1, d.height >> i); l.d = volume ? std::max(1, d.depth >> i) : 1;
        uint32_t wb = ceil_div(l.w, fi.block_w), hb = ceil_div(l.h, fi.block_h);
        if (d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) {
            uint64_t pitch = d.stride ? uint64_t(d.stride) : align_to(uint64_t(wb) * fi.bytes, 32);
            l.row_pitch = uint32_t(pitch); l.gob_h = 0; l.size = pitch * hb * l.d;
        } else {
            l.gob_h = block_height(hb);
            l.row_pitch = uint32_t(align_to(uint64_t(wb) * fi.bytes, 64));
            uint64_t blocks_y = ceil_div(hb, 8 * l.gob_h);
            uint64_t slice = uint64_t(l.row_pitch / 64) * blocks_y * 512 * l.gob_h;
            l.size = slice * l.d;
            off = align_to(off, uint64_t(512) * l.gob_h);
        }
        if (i == 0) bh0 = l.gob_h ? l.gob_h : 1;
        l.offset = off;
        off += l.size;
        L.levels.push_back(l);
    }
    int layers = d.layers();
    uint64_t blk = (d.flags & NVN_TEXTURE_FLAGS_LINEAR) ? 0x20 : uint64_t(512) * bh0;
    L.layer_stride = align_to(off, blk);
    L.total = align_to(L.layer_stride * uint64_t(layers), 0x1000);
    L.alignment = 0x1000;
    return L;
}

void swizzle_level(const LevelLayout& l, uint32_t bpb, uint32_t wb, uint32_t hb, uint32_t depth, const uint8_t* lin, uint8_t* tiled) {
    uint32_t bh = l.gob_h, rowb = wb * bpb;
    if (bh == 0) {                                       // pitch-linear level
        for (uint32_t z = 0; z < depth; z++) for (uint32_t y = 0; y < hb; y++)
            std::memcpy(tiled + (uint64_t(z) * hb + y) * l.row_pitch, lin + (uint64_t(z) * hb + y) * rowb, rowb);
        return;
    }
    uint64_t blocks_y = ceil_div(hb, 8 * bh);
    uint64_t slice = uint64_t(l.row_pitch / 64) * blocks_y * 512 * bh;
    for (uint32_t z = 0; z < depth; z++)
        for (uint32_t y = 0; y < hb; y++) {
            uint64_t base = z * slice + uint64_t(y / (8 * bh)) * (l.row_pitch / 64) * 512 * bh + ((y / 8) % bh) * 512;
            const uint8_t* src = lin + (uint64_t(z) * hb + y) * rowb;
            uint32_t x = 0;
            for (; x + 16 <= rowb; x += 16) std::memcpy(tiled + base + uint64_t(x / 64) * 512 * bh + gob_offset(x, y), src + x, 16);     // 16 bytes are contiguous in a gob
            for (; x < rowb; x++) tiled[base + uint64_t(x / 64) * 512 * bh + gob_offset(x, y)] = src[x];
        }
}
void deswizzle_level(const LevelLayout& l, uint32_t bpb, uint32_t wb, uint32_t hb, uint32_t depth, const uint8_t* tiled, uint8_t* lin) {
    uint32_t bh = l.gob_h, rowb = wb * bpb;
    if (bh == 0) {                                       // pitch-linear level
        for (uint32_t z = 0; z < depth; z++) for (uint32_t y = 0; y < hb; y++)
            std::memcpy(lin + (uint64_t(z) * hb + y) * rowb, tiled + (uint64_t(z) * hb + y) * l.row_pitch, rowb);
        return;
    }
    uint64_t blocks_y = ceil_div(hb, 8 * bh);
    uint64_t slice = uint64_t(l.row_pitch / 64) * blocks_y * 512 * bh;
    for (uint32_t z = 0; z < depth; z++)
        for (uint32_t y = 0; y < hb; y++) {
            uint64_t base = z * slice + uint64_t(y / (8 * bh)) * (l.row_pitch / 64) * 512 * bh + ((y / 8) % bh) * 512;
            uint8_t* dst = lin + (uint64_t(z) * hb + y) * rowb;
            uint32_t x = 0;
            for (; x + 16 <= rowb; x += 16) std::memcpy(dst + x, tiled + base + uint64_t(x / 64) * 512 * bh + gob_offset(x, y), 16);
            for (; x < rowb; x++) dst[x] = tiled[base + uint64_t(x / 64) * 512 * bh + gob_offset(x, y)];
        }
}

} // namespace nxrt::nvn
