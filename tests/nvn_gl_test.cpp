// NVN end to end through the guest-callable function table: objects, command recording, playback on an OpenGL context and
// read-back. Expected pixel values are computed by hand (see each case). Skips (exit 77) when no OpenGL 4.5 context exists.
#include "nvn_harness.hpp"

using namespace nvt;

namespace {

constexpr uint64_t kVS = 1, kFS_UBO = 2, kFS_TEX = 3, kVS_TEX = 4, kVS_Z = 5;
bool test_compiler(const uint8_t*, const ShaderSource& s, StageGlsl& out, std::string& err) {
    static const char* vs = "#version 450\nout gl_PerVertex { vec4 gl_Position; };\nlayout(location=0) in vec2 pos;\nvoid main(){ gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char* fs_ubo = "#version 450\nlayout(std140, binding=16) uniform U { vec4 color; };\nlayout(location=0) out vec4 o;\nvoid main(){ o = color; }\n";
    static const char* vs_tex = "#version 450\nout gl_PerVertex { vec4 gl_Position; };\nlayout(location=0) in vec2 pos;\nlayout(location=1) in vec2 uv;\nlayout(location=0) out vec2 vuv;\nvoid main(){ vuv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char* fs_tex = "#version 450\nlayout(binding=16) uniform sampler2D t;\nlayout(location=0) in vec2 vuv;\nlayout(location=0) out vec4 o;\nvoid main(){ o = texture(t, vuv); }\n";
    static const char* vs_z = "#version 450\nout gl_PerVertex { vec4 gl_Position; };\nlayout(location=0) in vec3 pos;\nvoid main(){ gl_Position = vec4(pos, 1.0); }\n";
    switch (s.data) {
    case kVS_Z: out.stage = NVN_SHADER_STAGE_VERTEX; out.source = vs_z; return true;
    case kVS: out.stage = NVN_SHADER_STAGE_VERTEX; out.source = vs; return true;
    case kVS_TEX: out.stage = NVN_SHADER_STAGE_VERTEX; out.source = vs_tex; return true;
    case kFS_UBO: out.stage = NVN_SHADER_STAGE_FRAGMENT; out.source = fs_ubo; out.ubo_vec4[0] = 1; return true;
    case kFS_TEX: out.stage = NVN_SHADER_STAGE_FRAGMENT; out.source = fs_tex; out.textures.push_back({0, 0xFFFFFFFFu}); return true;
    }
    err = "unknown test shader"; return false;
}

// ---- pure tests (no GL) -------------------------------------------------------------------------------------------------------------------
void test_layout() {
    // gob address swizzle: hand-computed from the Tegra X1 gob pattern
    LevelLayout l; l.gob_h = 1; l.row_pitch = 64;
    std::vector<uint8_t> lin(64 * 8), tiled(512, 0xEE), back(64 * 8);
    for (int i = 0; i < 64 * 8; i++) lin[size_t(i)] = uint8_t(i * 7 + i / 64);
    swizzle_level(l, 1, 64, 8, 1, lin.data(), tiled.data());
    CHECK_EQ(tiled[256], lin[32]);                 // (x=32,y=0) -> 256
    CHECK_EQ(tiled[64], lin[2 * 64]);              // (0,2) -> 64
    CHECK_EQ(tiled[32], lin[16]);                  // (16,0) -> 32
    CHECK_EQ(tiled[16], lin[64]);                  // (0,1) -> 16
    CHECK_EQ(tiled[256 + 192 + 32 + 16 + 15], lin[7 * 64 + 63]);   // (63,7) -> 511
    deswizzle_level(l, 1, 64, 8, 1, tiled.data(), back.data());
    CHECK(lin == back);
    // 256x256 RGBA8: 1024-byte rows, 32 rows of gobs -> block height 16 -> exactly 256 KiB
    TexDesc d; d.width = 256; d.height = 256; d.format = NVN_FORMAT_RGBA8;
    TexLayout L = compute_layout(d);
    CHECK_EQ(L.total, 262144ull);
    CHECK_EQ(L.levels.size(), 1u);
    // BC1 64x64: 16x16 blocks of 8 bytes = 128-byte rows (2 gobs wide), 16 block rows = 2 gob rows
    TexDesc b; b.width = 64; b.height = 64; b.format = NVN_FORMAT_RGBA_DXT1;
    TexLayout LB = compute_layout(b);
    CHECK_EQ(LB.levels[0].row_pitch, 128u);
    CHECK_EQ(LB.total, 0x1000ull);                 // 128 x 16 bytes of payload rounded to the 4 KiB storage alignment
    // block height of the levels: hand-checked on the game's BC3 textures (decoded with every block height, only the listed one gives the picture)
    struct { uint32_t w, h, bh; } bhs[] = {{116, 40, 1}, {124, 40, 1}, {300, 44, 2}, {76, 76, 2}, {256, 64, 2}, {128, 128, 4}, {192, 192, 8}, {300, 300, 8}};
    for (auto& e : bhs) { TexDesc t; t.width = int(e.w); t.height = int(e.h); t.format = NVN_FORMAT_RGBA_DXT5; CHECK_EQ(compute_layout(t).levels[0].gob_h, e.bh); }
    // linear 100x10 RGBA8 with an explicit 512-byte stride
    TexDesc lin_d; lin_d.width = 100; lin_d.height = 10; lin_d.format = NVN_FORMAT_RGBA8; lin_d.flags = NVN_TEXTURE_FLAGS_LINEAR; lin_d.stride = 512;
    CHECK_EQ(compute_layout(lin_d).levels[0].size, 5120ull);
    // format table
    CHECK_EQ(format_info(NVN_FORMAT_RGBA8).bytes, 4);
    CHECK_EQ(format_info(NVN_FORMAT_RGBA_DXT5).bytes, 16);
    CHECK_EQ(format_info(NVN_FORMAT_RGBA_ASTC_10x6).block_w, 10);
    CHECK_EQ(format_info(NVN_FORMAT_RGBA_ASTC_10x6).block_h, 6);
    CHECK(!format_info(NVN_FORMAT_RGBA32_UI2F).supported);
}

} // namespace

int main() {
    test_layout();
    std::string why;
    if (!gpu_available(why)) { std::printf("SKIP: no OpenGL 4.5 context (%s)\n", why.c_str()); return g_failures ? 1 : 77; }

    Guest g(test_compiler);
    // ---- loader -------------------------------------------------------------------------------------------------------------------------------
    uint64_t gp_name = g.str("nvnDeviceGetProcAddress");
    g.c.x[0] = gp_name; g.c.x[1] = 0;
    nxrt_dispatch(g.c, 0x1000);                                         // the override of the guest's nvnBootstrapLoader
    uint64_t getproc = g.c.x[0];
    CHECK(getproc != 0);
    g.c.x[0] = 0; g.c.x[1] = g.str("nvnDeviceInitialize"); nxrt_dispatch(g.c, getproc);
    CHECK_EQ(g.c.x[0], g.n->proc_address("nvnDeviceInitialize"));
    g.c.x[0] = 0; g.c.x[1] = g.str("nvnNoSuchThing"); nxrt_dispatch(g.c, getproc);
    CHECK_EQ(g.c.x[0], 0ull);

    uint64_t dev = g.alloc(kSizeDevice), db = g.alloc(kSizeDeviceBuilder);
    g.call("nvnDeviceBuilderSetDefaults", {db});
    CHECK_EQ(g.call("nvnDeviceInitialize", {dev, db}), 1ull);
    uint64_t out = g.alloc(16);
    g.call("nvnDeviceGetInteger", {dev, 0, out}); CHECK_EQ(*g.P<int>(out), 55);
    g.call("nvnDeviceGetInteger", {dev, 1, out}); CHECK_EQ(*g.P<int>(out), 15);
    g.call("nvnDeviceGetInteger", {dev, 4, out}); CHECK_EQ(*g.P<int>(out), 256);          // uniform buffer alignment
    g.call("nvnDeviceGetInteger", {dev, 0x3A, out}); CHECK_EQ(*g.P<int>(out), 65536);      // memory pool page size
    g.call("nvnDeviceSetWindowOriginMode", {dev, NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT});
    CHECK_EQ(g.call("nvnDeviceGetWindowOriginMode", {dev}), 1ull);
    CHECK_EQ(g.call("nvnDeviceGetTextureHandle", {dev, 7, 3}), (3ull << 20) | 7);

    // ---- builders round trip ----------------------------------------------------------------------------------------------------------------
    uint64_t tb = g.alloc(kSizeTextureBuilder);
    g.call("nvnTextureBuilderSetDevice", {tb, dev}); g.call("nvnTextureBuilderSetDefaults", {tb});
    g.call("nvnTextureBuilderSetSize2D", {tb, 64, 32}); g.call("nvnTextureBuilderSetFormat", {tb, NVN_FORMAT_RGBA8}); g.call("nvnTextureBuilderSetLevels", {tb, 3});
    CHECK_EQ(g.call("nvnTextureBuilderGetWidth", {tb}), 64ull); CHECK_EQ(g.call("nvnTextureBuilderGetHeight", {tb}), 32ull);
    CHECK_EQ(g.call("nvnTextureBuilderGetLevels", {tb}), 3ull); CHECK_EQ(g.call("nvnTextureBuilderGetTarget", {tb}), uint64_t(NVN_TEXTURE_TARGET_2D));
    uint64_t sb = g.alloc(kSizeSamplerBuilder);
    g.call("nvnSamplerBuilderSetDefaults", {sb});
    g.call("nvnSamplerBuilderSetLodClamp", {sb}, {0.5f, 7.0f});
    uint64_t lo = g.alloc(16);
    g.call("nvnSamplerBuilderGetLodClamp", {sb, lo, lo + 4});
    CHECK(*g.P<float>(lo) == 0.5f); CHECK(*g.P<float>(lo + 4) == 7.0f);
    {   // the title keeps a sampler builder in a 0x40-byte local with its saved frame pointer right behind it: no sampler builder function may write beyond 0x40 bytes
        CHECK_EQ(kSizeSamplerBuilder, 0x40u);
        uint64_t gb = g.alloc(0x100); std::memset(g.h(gb), 0xAA, 0x100);
        g.call("nvnSamplerBuilderSetDefaults", {gb});
        g.call("nvnSamplerBuilderSetMinMagFilter", {gb, NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR, NVN_MAG_FILTER_LINEAR});
        g.call("nvnSamplerBuilderSetWrapMode", {gb, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_MIRRORED_REPEAT, NVN_WRAP_MODE_CLAMP_TO_BORDER});
        g.call("nvnSamplerBuilderSetLodClamp", {gb}, {1.5f, 9.0f});
        g.call("nvnSamplerBuilderSetLodBias", {gb}, {-0.25f}); g.call("nvnSamplerBuilderSetLodSnap", {gb}, {0.75f}); g.call("nvnSamplerBuilderSetMaxAnisotropy", {gb}, {8.0f});
        g.call("nvnSamplerBuilderSetCompare", {gb, NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE, NVN_COMPARE_FUNC_GEQUAL});
        g.call("nvnSamplerBuilderSetReductionFilter", {gb, NVN_SAMPLER_REDUCTION_MAX});
        uint64_t bc = g.alloc(16); float col[4] = {0.1f, 0.2f, 0.3f, 0.4f}; std::memcpy(g.h(bc), col, 16);
        g.call("nvnSamplerBuilderSetBorderColor", {gb, bc});
        for (int i = 0x40; i < 0x100; i++) CHECK_EQ(g.h(gb)[i], 0xAAu);
        uint64_t o = g.alloc(32);
        g.call("nvnSamplerBuilderGetMinMagFilter", {gb, o, o + 4});
        CHECK_EQ(g.P<uint32_t>(o)[0], NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR); CHECK_EQ(g.P<uint32_t>(o)[1], NVN_MAG_FILTER_LINEAR);
        g.call("nvnSamplerBuilderGetWrapMode", {gb, o + 8, o + 12, o + 16});
        CHECK_EQ(g.P<uint32_t>(o)[2], NVN_WRAP_MODE_CLAMP_TO_EDGE); CHECK_EQ(g.P<uint32_t>(o)[3], NVN_WRAP_MODE_MIRRORED_REPEAT); CHECK_EQ(g.P<uint32_t>(o)[4], NVN_WRAP_MODE_CLAMP_TO_BORDER);
        g.call("nvnSamplerBuilderGetCompare", {gb, o + 20, o + 24});
        CHECK_EQ(g.P<uint32_t>(o)[5], NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE); CHECK_EQ(g.P<uint32_t>(o)[6], NVN_COMPARE_FUNC_GEQUAL);
        uint64_t rb = g.alloc(16); g.call("nvnSamplerBuilderGetBorderColor", {gb, rb});
        CHECK(std::memcmp(g.h(rb), col, 16) == 0);
        CHECK_EQ(g.call("nvnSamplerBuilderGetReductionFilter", {gb}), uint64_t(NVN_SAMPLER_REDUCTION_MAX));
    }
    uint64_t bs = g.alloc(8);
    g.call("nvnBlendStateSetDefaults", {bs}); g.call("nvnBlendStateSetBlendTarget", {bs, 2});
    g.call("nvnBlendStateSetBlendFunc", {bs, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO});
    uint64_t f4 = g.alloc(16);
    g.call("nvnBlendStateGetBlendFunc", {bs, f4, f4 + 4, f4 + 8, f4 + 12});
    CHECK_EQ(g.P<uint32_t>(f4)[0], NVN_BLEND_FUNC_SRC_ALPHA); CHECK_EQ(g.P<uint32_t>(f4)[1], NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA);
    CHECK_EQ(g.P<uint32_t>(f4)[2], NVN_BLEND_FUNC_ONE); CHECK_EQ(g.P<uint32_t>(f4)[3], NVN_BLEND_FUNC_ZERO);
    CHECK_EQ(g.call("nvnBlendStateGetBlendTarget", {bs}), 2ull);


    // ---- rendering ---------------------------------------------------------------------------------------------------------------------------
    uint64_t mpb = g.alloc(kSizeMemoryPoolBuilder), pool = g.alloc(kSizeMemoryPool);
    uint64_t pmem = g.alloc(0x400000), poff = 0;
    g.call("nvnMemoryPoolBuilderSetDevice", {mpb, dev}); g.call("nvnMemoryPoolBuilderSetDefaults", {mpb});
    g.call("nvnMemoryPoolBuilderSetStorage", {mpb, pmem, 0x400000});
    CHECK_EQ(g.call("nvnMemoryPoolInitialize", {pool, mpb}), 1ull);
    CHECK_EQ(g.call("nvnMemoryPoolGetBufferAddress", {pool}), pmem);
    auto pool_alloc = [&](uint64_t size) { uint64_t o = poff; poff += (size + 0xFFF) & ~0xFFFull; return o; };
    auto make_texture = [&](uint32_t target, int w, int h, int d, uint32_t fmt, int levels = 1, uint32_t flags = 0) {
        uint64_t b = g.alloc(kSizeTextureBuilder), t = g.alloc(kSizeTexture);
        g.call("nvnTextureBuilderSetDevice", {b, dev}); g.call("nvnTextureBuilderSetDefaults", {b});
        g.call("nvnTextureBuilderSetTarget", {b, target}); g.call("nvnTextureBuilderSetWidth", {b, uint64_t(w)}); g.call("nvnTextureBuilderSetHeight", {b, uint64_t(h)});
        g.call("nvnTextureBuilderSetDepth", {b, uint64_t(d)}); g.call("nvnTextureBuilderSetFormat", {b, fmt}); g.call("nvnTextureBuilderSetLevels", {b, uint64_t(levels)});
        g.call("nvnTextureBuilderSetFlags", {b, flags});
        uint64_t sz = g.call("nvnTextureBuilderGetStorageSize", {b});
        g.call("nvnTextureBuilderSetStorage", {b, pool, pool_alloc(sz)});
        CHECK_EQ(g.call("nvnTextureInitialize", {t, b}), 1ull);
        return t;
    };
    auto make_buffer = [&](const void* data, uint64_t size) {
        uint64_t b = g.alloc(kSizeBufferBuilder), buf = g.alloc(kSizeBuffer), off = pool_alloc(size);
        g.call("nvnBufferBuilderSetDevice", {b, dev}); g.call("nvnBufferBuilderSetDefaults", {b}); g.call("nvnBufferBuilderSetStorage", {b, pool, off, size});
        CHECK_EQ(g.call("nvnBufferInitialize", {buf, b}), 1ull);
        uint64_t m = g.call("nvnBufferMap", {buf});
        CHECK_EQ(m, pmem + off); CHECK_EQ(g.call("nvnBufferGetAddress", {buf}), pmem + off);
        std::memcpy(g.h(m), data, size);
        return buf;
    };
    auto make_program = [&](uint64_t vs, uint64_t fs) {
        uint64_t pr = g.alloc(kSizeProgram), sd = g.alloc(32);
        CHECK_EQ(g.call("nvnProgramInitialize", {pr, dev}), 1ull);
        g.P<uint64_t>(sd)[0] = vs; g.P<uint64_t>(sd)[1] = 0x77; g.P<uint64_t>(sd)[2] = fs; g.P<uint64_t>(sd)[3] = 0x77;
        CHECK_EQ(g.call("nvnProgramSetShaders", {pr, 2, sd}), 1ull);
        return pr;
    };
    uint64_t cb = g.alloc(kSizeCommandBuffer), queue = g.alloc(kSizeQueue), qb = g.alloc(kSizeQueueBuilder);
    g.call("nvnQueueBuilderSetDevice", {qb, dev}); g.call("nvnQueueBuilderSetDefaults", {qb});
    CHECK_EQ(g.call("nvnQueueInitialize", {queue, qb}), 1ull);
    CHECK_EQ(g.call("nvnCommandBufferInitialize", {cb, dev}), 1ull);
    auto submit = [&](uint64_t handle) {
        uint64_t hp = g.alloc(8); *g.P<uint64_t>(hp) = handle;
        g.call("nvnQueueSubmitCommands", {queue, 1, hp}); g.call("nvnQueueFinish", {queue});
    };
    auto read_px = [&](uint64_t tex, int w, int h) {
        uint64_t reg = g.alloc(24), dst = g.alloc(uint64_t(w) * uint64_t(h) * 4);
        int32_t r[6] = {0, 0, 0, w, h, 1}; std::memcpy(g.h(reg), r, 24);
        g.call("nvnTextureReadTexels", {tex, 0, reg, dst});
        return std::vector<uint8_t>(g.h(dst), g.h(dst) + size_t(w) * size_t(h) * 4);
    };
    auto px = [&](const std::vector<uint8_t>& v, int w, int x, int y) { const uint8_t* p = &v[(size_t(y) * size_t(w) + size_t(x)) * 4]; return std::array<int, 4>{p[0], p[1], p[2], p[3]}; };
    auto near4 = [&](std::array<int, 4> a, std::array<int, 4> b) { for (int i = 0; i < 4; i++) if (std::abs(a[i] - b[i]) > 1) return false; return true; };
    auto set_rt = [&](uint64_t tex) {
        uint64_t arr = g.alloc(8); *g.P<uint64_t>(arr) = tex;
        g.call("nvnCommandBufferSetRenderTargets", {cb, 1, arr, 0, 0, 0});
    };

    {   // A title makes thousands of buffers per frame and rarely finalizes them: they must not pile up as host objects.
        uint64_t bb = g.alloc(kSizeBufferBuilder);
        g.call("nvnBufferBuilderSetDevice", {bb, dev}); g.call("nvnBufferBuilderSetDefaults", {bb}); g.call("nvnBufferBuilderSetStorage", {bb, pool, 0x2000, 256});
        const size_t before = g.n->live_objects();
        uint64_t slots = g.alloc(1000 * kSizeBuffer, 8), last = 0;
        for (int i = 0; i < 1000; i++) { last = slots + uint64_t(i) * kSizeBuffer; CHECK_EQ(g.call("nvnBufferInitialize", {last, bb}), 1ull); }
        CHECK_EQ(g.n->live_objects(), before);
        CHECK_EQ(g.call("nvnBufferGetAddress", {last}), pmem + 0x2000); CHECK_EQ(g.call("nvnBufferGetSize", {last}), 256ull); CHECK_EQ(g.call("nvnBufferGetMemoryOffset", {last}), 0x2000ull);
        CHECK_EQ(g.call("nvnBufferGetMemoryPool", {last}), pool);
    }
    constexpr int W = 64, H = 64;
    uint64_t rt = make_texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_RGBA8, 1, 0);
    {   // clear: 0.2,0.4,0.6,1.0 -> 51,102,153,255 (x255 is exact)
        uint64_t col = g.alloc(16); float cf[4] = {0.2f, 0.4f, 0.6f, 1.0f}; std::memcpy(g.h(col), cf, 16);
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferClearColor", {cb, 0, col, 0xF});
        uint64_t hnd = g.call("nvnCommandBufferEndRecording", {cb});
        submit(hnd);
        auto v = read_px(rt, W, H);
        CHECK(near4(px(v, W, 0, 0), {51, 102, 153, 255}));
        CHECK(near4(px(v, W, 63, 63), {51, 102, 153, 255}));
        CHECK(near4(px(v, W, 17, 40), {51, 102, 153, 255}));
        // scissored clear (8,8,16,16) with a different colour touches only the rectangle
        float c2[4] = {1.0f, 0.0f, 0.0f, 1.0f}; std::memcpy(g.h(col), c2, 16);
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {cb, 8, 8, 16, 16});
        g.call("nvnCommandBufferClearColor", {cb, 0, col, 0xF});
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        v = read_px(rt, W, H);
        CHECK(near4(px(v, W, 8, 8), {255, 0, 0, 255})); CHECK(near4(px(v, W, 23, 23), {255, 0, 0, 255}));
        CHECK(near4(px(v, W, 7, 8), {51, 102, 153, 255})); CHECK(near4(px(v, W, 24, 23), {51, 102, 153, 255})); CHECK(near4(px(v, W, 12, 24), {51, 102, 153, 255}));
    }
    // ---- triangle with a uniform colour, vertex attrib/stream state, blending ----
    {
        float verts[] = {-1, -1, 3, -1, -1, 3};                     // one triangle covering the whole viewport
        uint64_t vb = make_buffer(verts, sizeof verts);
        float color[4] = {1.0f, 0.0f, 0.2f, 1.0f};                  // -> 255,0,51,255
        uint64_t ub = make_buffer(color, 16);
        uint64_t prog = make_program(kVS, kFS_UBO);
        uint64_t attr = g.alloc(4), stream = g.alloc(8), ds = g.alloc(8), vp = g.alloc(4);
        (void)vp;
        g.call("nvnVertexAttribStateSetDefaults", {attr}); g.call("nvnVertexAttribStateSetFormat", {attr, NVN_FORMAT_RG32F, 0}); g.call("nvnVertexAttribStateSetStreamIndex", {attr, 0});
        g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, 8});
        g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 0}); g.call("nvnDepthStencilStateSetDepthWriteEnable", {ds, 0});
        uint64_t clr = g.alloc(16); float z[4] = {0, 1, 0, 1}; std::memcpy(g.h(clr), z, 16);
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferSetViewport", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {cb, 1, attr}); g.call("nvnCommandBufferBindVertexStreamState", {cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {cb, prog, 3});
        g.call("nvnCommandBufferBindVertexBuffer", {cb, 0, g.call("nvnBufferGetAddress", {vb}), sizeof verts});
        g.call("nvnCommandBufferBindUniformBuffer", {cb, NVN_SHADER_STAGE_FRAGMENT, 0, g.call("nvnBufferGetAddress", {ub}), 16});
        g.call("nvnCommandBufferDrawArrays", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        auto v = read_px(rt, W, H);
        CHECK(near4(px(v, W, 0, 0), {255, 0, 51, 255})); CHECK(near4(px(v, W, 63, 63), {255, 0, 51, 255})); CHECK(near4(px(v, W, 31, 5), {255, 0, 51, 255}));

        // second pass: same triangle, alpha 0.2 red over the green clear with SRC_ALPHA / ONE_MINUS_SRC_ALPHA: 0.2*255=51 red, 0.8*255=204 green
        float color2[4] = {1.0f, 0.0f, 0.0f, 0.2f}; std::memcpy(g.h(g.call("nvnBufferMap", {ub})), color2, 16);
        uint64_t bst = g.alloc(8), cst = g.alloc(4);
        g.call("nvnBlendStateSetDefaults", {bst}); g.call("nvnBlendStateSetBlendTarget", {bst, 0});
        g.call("nvnBlendStateSetBlendFunc", {bst, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO});
        g.call("nvnColorStateSetDefaults", {cst}); g.call("nvnColorStateSetBlendEnable", {cst, 0, 1});
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {cb, ds}); g.call("nvnCommandBufferBindBlendState", {cb, bst}); g.call("nvnCommandBufferBindColorState", {cb, cst});
        g.call("nvnCommandBufferBindVertexAttribState", {cb, 1, attr}); g.call("nvnCommandBufferBindVertexStreamState", {cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {cb, prog, 3});
        g.call("nvnCommandBufferBindVertexBuffer", {cb, 0, g.call("nvnBufferGetAddress", {vb}), sizeof verts});
        g.call("nvnCommandBufferBindUniformBuffer", {cb, NVN_SHADER_STAGE_FRAGMENT, 0, g.call("nvnBufferGetAddress", {ub}), 16});
        g.call("nvnCommandBufferDrawArrays", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        v = read_px(rt, W, H);
        CHECK(near4(px(v, W, 10, 10), {51, 204, 0, 51}));    // alpha: ONE / ZERO keeps the source alpha 0.2

        // third pass: the colour is rewritten inside the command stream between two draws of the same uniform buffer address (Unity does this for every
        // object): the second draw must see the new bytes, not the upload cached for the first
        float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1}; std::memcpy(g.h(g.call("nvnBufferMap", {ub})), red, 16);
        uint64_t upd = g.alloc(16); std::memcpy(g.h(upd), blue, 16);
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {cb, 1, attr}); g.call("nvnCommandBufferBindVertexStreamState", {cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {cb, prog, 3});
        g.call("nvnCommandBufferBindVertexBuffer", {cb, 0, g.call("nvnBufferGetAddress", {vb}), sizeof verts});
        g.call("nvnCommandBufferBindUniformBuffer", {cb, NVN_SHADER_STAGE_FRAGMENT, 0, g.call("nvnBufferGetAddress", {ub}), 16});
        g.call("nvnCommandBufferDrawArrays", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        g.call("nvnCommandBufferUpdateUniformBuffer", {cb, g.call("nvnBufferGetAddress", {ub}), 16, 0, 16, upd});
        g.call("nvnCommandBufferDrawArrays", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        v = read_px(rt, W, H);
        CHECK(near4(px(v, W, 10, 10), {0, 0, 255, 255}));
    }
    // ---- depth test with the default depth range [0, 1] (no SetDepthRange call): a far triangle drawn first must not hide a near one drawn after it ----
    {
        // NDC z = +0.5 (far, window depth 0.75) green, then z = -0.5 (near, 0.25) red, then z = +0.5 blue again: depth LESS keeps red.
        auto tri = [](float z) { return std::array<float, 9>{-1, -1, z, 3, -1, z, -1, 3, z}; };
        auto far_t = tri(0.5f), near_t = tri(-0.5f);
        uint64_t vb_far = make_buffer(far_t.data(), 36), vb_near = make_buffer(near_t.data(), 36);
        float green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
        uint64_t ub_g = make_buffer(green, 16), ub_r = make_buffer(red, 16), ub_b = make_buffer(blue, 16);
        uint64_t zrt = make_texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_RGBA8, 1, 0);
        uint64_t zd = make_texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_DEPTH24_STENCIL8, 1, 0);
        uint64_t prog = make_program(kVS_Z, kFS_UBO);
        uint64_t attr = g.alloc(4), stream = g.alloc(8), ds = g.alloc(8);
        g.call("nvnVertexAttribStateSetDefaults", {attr}); g.call("nvnVertexAttribStateSetFormat", {attr, NVN_FORMAT_RGB32F, 0}); g.call("nvnVertexAttribStateSetStreamIndex", {attr, 0});
        g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, 12});
        g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 1}); g.call("nvnDepthStencilStateSetDepthWriteEnable", {ds, 1});
        g.call("nvnDepthStencilStateSetDepthFunc", {ds, NVN_DEPTH_FUNC_LESS});
        uint64_t clr = g.alloc(16); float z0[4] = {0, 0, 0, 1}; std::memcpy(g.h(clr), z0, 16);
        uint64_t arr = g.alloc(8); *g.P<uint64_t>(arr) = zrt;
        g.call("nvnCommandBufferBeginRecording", {cb});
        g.call("nvnCommandBufferSetRenderTargets", {cb, 1, arr, 0, zd, 0});
        g.call("nvnCommandBufferSetScissor", {cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        g.call("nvnCommandBufferClearDepthStencil", {cb, 1, 3}, {1.0f});
        g.call("nvnCommandBufferBindDepthStencilState", {cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {cb, 1, attr}); g.call("nvnCommandBufferBindVertexStreamState", {cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {cb, prog, 3});
        auto draw = [&](uint64_t vb, uint64_t ub) {
            g.call("nvnCommandBufferBindVertexBuffer", {cb, 0, g.call("nvnBufferGetAddress", {vb}), 36});
            g.call("nvnCommandBufferBindUniformBuffer", {cb, NVN_SHADER_STAGE_FRAGMENT, 0, g.call("nvnBufferGetAddress", {ub}), 16});
            g.call("nvnCommandBufferDrawArrays", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        };
        draw(vb_far, ub_g); draw(vb_near, ub_r); draw(vb_far, ub_b);
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        auto v = read_px(zrt, W, H);
        CHECK(near4(px(v, W, 20, 20), {255, 0, 0, 255}));
    }
    // ---- indexed draw with base vertex into the lower-left quarter, textured through texture/sampler pools ----
    {
        // 4 vertices (pos, uv); indices 0,1,2 / 2,1,3 with base vertex 1 over a vertex buffer that has one unused leading vertex
        float verts[] = {9, 9, 9, 9,   -1, -1, 0, 0,   0, -1, 1, 0,   -1, 0, 0, 1,   0, 0, 1, 1};     // quad covering x,y in [-1,0] (the lower-left quarter in NDC)
        uint16_t idx[] = {0, 1, 2, 2, 1, 3};
        uint64_t vb = make_buffer(verts, sizeof verts), ib = make_buffer(idx, sizeof idx);
        uint64_t tex = make_texture(NVN_TEXTURE_TARGET_3D, 2, 2, 1, NVN_FORMAT_RGBA8, 1, 0);     // Unity: a 3D texture of depth 1 that 2D shader instructions sample (it is a 2D texture here)
        uint8_t texels[16] = {255, 0, 0, 255,  0, 255, 0, 255,  0, 0, 255, 255,  255, 255, 255, 255};   // (0,0) red, (1,0) green, (0,1) blue, (1,1) white
        uint64_t td = g.alloc(16); std::memcpy(g.h(td), texels, 16);
        uint64_t reg = g.alloc(24); int32_t r[6] = {0, 0, 0, 2, 2, 1}; std::memcpy(g.h(reg), r, 24);
        g.call("nvnTextureWriteTexels", {tex, 0, reg, td});
        uint64_t sbld = g.alloc(kSizeSamplerBuilder), samp = g.alloc(kSizeSampler);
        g.call("nvnSamplerBuilderSetDevice", {sbld, dev}); g.call("nvnSamplerBuilderSetDefaults", {sbld});
        g.call("nvnSamplerBuilderSetMinMagFilter", {sbld, NVN_MIN_FILTER_NEAREST, NVN_MAG_FILTER_NEAREST});
        g.call("nvnSamplerBuilderSetWrapMode", {sbld, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE});
        CHECK_EQ(g.call("nvnSamplerInitialize", {samp, sbld}), 1ull);
        uint64_t tpool = g.alloc(kSizeTexturePool), spool = g.alloc(kSizeSamplerPool);
        CHECK_EQ(g.call("nvnTexturePoolInitialize", {tpool, pool, pool_alloc(0x1000), 256}), 1ull);
        CHECK_EQ(g.call("nvnSamplerPoolInitialize", {spool, pool, pool_alloc(0x1000), 32}), 1ull);
        g.call("nvnTexturePoolRegisterTexture", {tpool, 5, tex, 0}); g.call("nvnSamplerPoolRegisterSampler", {spool, 3, samp});
        uint64_t handle = g.call("nvnDeviceGetTextureHandle", {dev, 5, 3});
        uint64_t prog = make_program(kVS_TEX, kFS_TEX);
        uint64_t attrs = g.alloc(8), stream = g.alloc(8), ds = g.alloc(8);
        g.call("nvnVertexAttribStateSetDefaults", {attrs}); g.call("nvnVertexAttribStateSetFormat", {attrs, NVN_FORMAT_RG32F, 0}); g.call("nvnVertexAttribStateSetStreamIndex", {attrs, 0});
        g.call("nvnVertexAttribStateSetDefaults", {attrs + 4}); g.call("nvnVertexAttribStateSetFormat", {attrs + 4, NVN_FORMAT_RG32F, 8}); g.call("nvnVertexAttribStateSetStreamIndex", {attrs + 4, 0});
        g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, 16});
        g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 0});
        uint64_t clr = g.alloc(16); float z[4] = {0, 0, 0, 1}; std::memcpy(g.h(clr), z, 16);
        g.call("nvnCommandBufferBeginRecording", {cb});
        set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {cb, 2, attrs}); g.call("nvnCommandBufferBindVertexStreamState", {cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {cb, prog, 3});
        g.call("nvnCommandBufferBindVertexBuffer", {cb, 0, g.call("nvnBufferGetAddress", {vb}), sizeof verts});
        g.call("nvnCommandBufferSetTexturePool", {cb, tpool}); g.call("nvnCommandBufferSetSamplerPool", {cb, spool});
        g.call("nvnCommandBufferBindTexture", {cb, NVN_SHADER_STAGE_FRAGMENT, 0, handle});
        g.call("nvnCommandBufferDrawElementsBaseVertex", {cb, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, g.call("nvnBufferGetAddress", {ib}), 1});
        submit(g.call("nvnCommandBufferEndRecording", {cb}));
        auto v = read_px(rt, W, H);
        // Upper-left origin: window y = 0 is row 0 and NDC y = +1 maps to it, so the quad (NDC y in [-1,0]) fills rows 32..63 with v = 0 at row 63.
        CHECK(near4(px(v, W, 4, 60), {255, 0, 0, 255}));         // u < 0.5, v < 0.5 -> texel (0,0)
        CHECK(near4(px(v, W, 28, 60), {0, 255, 0, 255}));        // u > 0.5, v < 0.5 -> texel (1,0)
        CHECK(near4(px(v, W, 4, 36), {0, 0, 255, 255}));         // u < 0.5, v > 0.5 -> texel (0,1)
        CHECK(near4(px(v, W, 28, 36), {255, 255, 255, 255}));    // texel (1,1)
        CHECK(near4(px(v, W, 40, 40), {0, 0, 0, 255}));          // right half untouched
        CHECK(near4(px(v, W, 4, 4), {0, 0, 0, 255}));            // top half untouched
    }
    // ---- window: acquire, render, present; the presenter receives the frame ----
    {
        uint64_t t1 = make_texture(NVN_TEXTURE_TARGET_2D, 16, 8, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY);
        uint64_t t2 = make_texture(NVN_TEXTURE_TARGET_2D, 16, 8, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY);
        uint64_t wb = g.alloc(kSizeWindowBuilder), win = g.alloc(kSizeWindow), arr = g.alloc(16);
        g.P<uint64_t>(arr)[0] = t1; g.P<uint64_t>(arr)[1] = t2;
        g.call("nvnWindowBuilderSetDevice", {wb, dev}); g.call("nvnWindowBuilderSetDefaults", {wb});
        g.call("nvnWindowBuilderSetTextures", {wb, 2, arr}); g.call("nvnWindowBuilderSetPresentInterval", {wb, 1});
        CHECK_EQ(g.call("nvnWindowBuilderGetNumTextures", {wb}), 2ull);
        CHECK_EQ(g.call("nvnWindowInitialize", {win, wb}), 1ull);
        CHECK_EQ(g.call("nvnWindowGetNumTextures", {win}), 2ull);
        uint64_t sync = g.alloc(kSizeSync), idx = g.alloc(8);
        g.call("nvnSyncInitialize", {sync, dev});
        uint64_t clr = g.alloc(16);
        for (int frame = 0; frame < 3; frame++) {
            CHECK_EQ(g.call("nvnWindowAcquireTexture", {win, sync, idx}), 0ull);
            int i = *g.P<int>(idx);
            CHECK_EQ(i, frame % 2);
            CHECK_EQ(g.call("nvnSyncWait", {sync, 1000000000ull}) <= 1, true);
            float c4[4] = {frame == 0 ? 1.0f : 0.0f, frame == 1 ? 1.0f : 0.0f, frame == 2 ? 1.0f : 0.0f, 1.0f}; std::memcpy(g.h(clr), c4, 16);
            uint64_t arr1 = g.alloc(8); *g.P<uint64_t>(arr1) = i == 0 ? t1 : t2;
            g.call("nvnCommandBufferBeginRecording", {cb});
            g.call("nvnCommandBufferSetRenderTargets", {cb, 1, arr1, 0, 0, 0});
            g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
            uint64_t hnd = g.call("nvnCommandBufferEndRecording", {cb});
            uint64_t hp = g.alloc(8); *g.P<uint64_t>(hp) = hnd;
            g.call("nvnQueueSubmitCommands", {queue, 1, hp});
            g.call("nvnQueuePresentTexture", {queue, win, uint64_t(i)});
        }
        g.call("nvnQueueFinish", {queue});
        CHECK_EQ(g.frames, 3);
        CHECK_EQ(g.fw, 16u); CHECK_EQ(g.fh, 8u);
        CHECK(near4(px(g.frame_px, 16, 3, 3), {0, 0, 255, 255}));    // the last presented frame was blue
    }
    // ---- packaged texture: block-linear data in a memory pool, de-swizzled on first use ----
    {
        // 16x16 RGBA8: 64-byte rows = one gob wide. Texel (x=3, y=2) lives at gob offset ((3*4 & 63) >> 5) * 256 + ((2 & 7) >> 1) * 64 + ((12 & 31) >> 4) * 32 + (2 & 1) * 16 + (12 & 15) = 76.
        uint64_t data = pmem + 0x300000;
        std::memset(g.h(data), 0, 0x1000);
        uint8_t red[4] = {255, 0, 0, 255}; std::memcpy(g.h(data + 76), red, 4);
        uint64_t b = g.alloc(kSizeTextureBuilder), t = g.alloc(kSizeTexture);
        g.call("nvnTextureBuilderSetDevice", {b, dev}); g.call("nvnTextureBuilderSetDefaults", {b});
        g.call("nvnTextureBuilderSetSize2D", {b, 16, 16}); g.call("nvnTextureBuilderSetFormat", {b, NVN_FORMAT_RGBA8});
        g.call("nvnTextureBuilderSetStorage", {b, pool, 0x300000}); g.call("nvnTextureBuilderSetPackagedTextureData", {b, data});
        CHECK_EQ(g.call("nvnTextureInitialize", {t, b}), 1ull);
        auto v = read_px(t, 16, 16);
        CHECK(near4(px(v, 16, 3, 2), {255, 0, 0, 255}));
        CHECK(near4(px(v, 16, 2, 3), {0, 0, 0, 0}));
        CHECK(near4(px(v, 16, 0, 0), {0, 0, 0, 0}));
    }
    return g_failures ? 1 : (std::puts("ok"), 0);
}
