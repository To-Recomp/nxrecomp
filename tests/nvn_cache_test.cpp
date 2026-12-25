// The worker's draw-state caches and queue fences (docs/PERF.md). Both would fail silently as wrong pixels or a hang, so each case is built to be
// wrong when the mechanism is wrong. Expected pixels are computed by hand. Skips (exit 77) when no OpenGL 4.5 context exists.
#include "nvn_harness.hpp"

using namespace nvt;

namespace {
constexpr uint64_t kVS = 1, kFS_UBO = 2;
bool test_compiler(const uint8_t*, const ShaderSource& s, StageGlsl& out, std::string& err) {
    static const char* vs = "#version 450\nout gl_PerVertex { vec4 gl_Position; };\nlayout(location=0) in vec2 pos;\nvoid main(){ gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char* fs_ubo = "#version 450\nlayout(std140, binding=16) uniform U { vec4 color; };\nlayout(location=0) out vec4 o;\nvoid main(){ o = color; }\n";
    if (s.data == kVS) { out.stage = NVN_SHADER_STAGE_VERTEX; out.source = vs; return true; }
    if (s.data == kFS_UBO) { out.stage = NVN_SHADER_STAGE_FRAGMENT; out.source = fs_ubo; out.ubo_vec4[0] = 1; return true; }
    err = "unknown test shader"; return false;
}
constexpr int W = 32, H = 32;
}

int main() {
    std::string why;
    if (!gpu_available(why)) { std::printf("SKIP: no OpenGL 4.5 context (%s)\n", why.c_str()); return 77; }
    Guest g(test_compiler);
    Rig r(g);
    uint64_t rt = r.texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_RGBA8);
    float tri[] = {-1, -1, 3, -1, -1, 3};                                  // one triangle covering the viewport
    uint64_t vb = r.buffer(tri, sizeof tri);
    uint64_t pr = g.alloc(kSizeProgram), sd = g.alloc(32);
    CHECK_EQ(g.call("nvnProgramInitialize", {pr, r.dev}), 1ull);
    g.P<uint64_t>(sd)[0] = kVS; g.P<uint64_t>(sd)[1] = 0x77; g.P<uint64_t>(sd)[2] = kFS_UBO; g.P<uint64_t>(sd)[3] = 0x77;
    CHECK_EQ(g.call("nvnProgramSetShaders", {pr, 2, sd}), 1ull);
    float green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1};
    uint64_t ub_green = r.buffer(green, 16), ub_red = r.buffer(red, 16);
    uint64_t attr = g.alloc(4), stream = g.alloc(8), ds = g.alloc(8);
    g.call("nvnVertexAttribStateSetDefaults", {attr}); g.call("nvnVertexAttribStateSetFormat", {attr, NVN_FORMAT_RG32F, 0}); g.call("nvnVertexAttribStateSetStreamIndex", {attr, 0});
    g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, 8});
    g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 0}); g.call("nvnDepthStencilStateSetDepthWriteEnable", {ds, 0});
    auto bind_all = [&](uint64_t ubo) {
        g.call("nvnCommandBufferSetScissor", {r.cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {r.cb, 0, 0, W, H});
        g.call("nvnCommandBufferBindDepthStencilState", {r.cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {r.cb, 1, attr}); g.call("nvnCommandBufferBindVertexStreamState", {r.cb, 1, stream});
        g.call("nvnCommandBufferBindProgram", {r.cb, pr, 3});
        g.call("nvnCommandBufferBindVertexBuffer", {r.cb, 0, r.addr(vb), sizeof tri});
        g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ubo), 16});
    };
    uint64_t col = g.alloc(16);
    auto clear = [&](float cr, float cg, float cb_, uint32_t mask) { float c[4] = {cr, cg, cb_, 1}; std::memcpy(g.h(col), c, 16); g.call("nvnCommandBufferClearColor", {r.cb, 0, col, mask}); };

    {   // A clear leaves its channel mask in the GL context. The draw after it has exactly the NVN state of the draw before it (all channels), so a worker that
        // skips re-applying "unchanged" state would draw green with only the red channel writable: the pixel would stay (255, 0, 0).
        g.call("nvnCommandBufferBeginRecording", {r.cb});
        r.set_rt(rt);
        clear(0, 0, 0, 0xF);
        bind_all(ub_red);
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});     // first draw: red everywhere
        clear(1, 1, 1, 0x1);                                                                    // red channel only: the target is now (255, 0, 0)
        bind_all(ub_green);
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});     // same state as the first draw: green with every channel writable
        r.submit(g.call("nvnCommandBufferEndRecording", {r.cb}));
        auto v = r.read(rt, W, H);
        CHECK(near4(px(v, W, 3, 3), {0, 255, 0, 255})); CHECK(near4(px(v, W, 30, 29), {0, 255, 0, 255}));
    }
    {   // The same uniform buffer binding rewritten between two submits (new bytes at the same address): the second submit must show them.
        g.call("nvnCommandBufferBeginRecording", {r.cb});
        r.set_rt(rt); clear(0, 0, 0, 0xF); bind_all(ub_green);
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        uint64_t h1 = g.call("nvnCommandBufferEndRecording", {r.cb});
        r.submit(h1);
        CHECK(near4(px(r.read(rt, W, H), W, 5, 5), {0, 255, 0, 255}));
        std::memcpy(g.h(g.call("nvnBufferMap", {ub_green})), red, 16);
        r.submit(h1);
        CHECK(near4(px(r.read(rt, W, H), W, 5, 5), {255, 0, 0, 255}));
        std::memcpy(g.h(g.call("nvnBufferMap", {ub_green})), green, 16);
    }
    {   // Queue fences complete without blocking the worker. A fence recorded in a list and waited for by the same queue later in that list can only be satisfied
    // by the worker polling GL itself: a worker that sleeps on the sync would hang here until the 30 s timeout.
        uint64_t sy = g.alloc(kSizeSync), sy2 = g.alloc(kSizeSync);
        CHECK_EQ(g.call("nvnSyncInitialize", {sy, r.dev}), 1ull); CHECK_EQ(g.call("nvnSyncInitialize", {sy2, r.dev}), 1ull);
        g.call("nvnCommandBufferBeginRecording", {r.cb});
        r.set_rt(rt); clear(0, 0, 1, 0xF);
        g.call("nvnCommandBufferFenceSync", {r.cb, sy, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0});
        g.call("nvnCommandBufferWaitSync", {r.cb, sy});
        bind_all(ub_green);
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        uint64_t h = g.call("nvnCommandBufferEndRecording", {r.cb});
        uint64_t hp = g.alloc(8); *g.P<uint64_t>(hp) = h;
        auto t0 = std::chrono::steady_clock::now();
        g.call("nvnQueueSubmitCommands", {r.queue, 1, hp});
        g.call("nvnQueueFenceSync", {r.queue, sy2, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0});
        CHECK_EQ(g.call("nvnSyncWait", {sy2, 5000000000ull}), uint64_t(NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED));
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(4));
        CHECK_EQ(g.call("nvnSyncWait", {sy, 0}), uint64_t(NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED));
        g.call("nvnQueueFinish", {r.queue});
        CHECK(near4(px(r.read(rt, W, H), W, 9, 9), {0, 255, 0, 255}));        // the draw behind the fence ran
    }
    {   // Presents are shown by the display thread on the present interval (2 refreshes = 33.3 ms): five frames take at least four intervals, the first is shown at
        // once, and every frame reaches the presenter. Without pacing they would all be shown within a few milliseconds.
        uint64_t t1 = r.texture(NVN_TEXTURE_TARGET_2D, 16, 8, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY), t2 = r.texture(NVN_TEXTURE_TARGET_2D, 16, 8, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY);
        uint64_t wb = g.alloc(kSizeWindowBuilder), win = g.alloc(kSizeWindow), arr = g.alloc(16), sync = g.alloc(kSizeSync), idx = g.alloc(8);
        g.P<uint64_t>(arr)[0] = t1; g.P<uint64_t>(arr)[1] = t2;
        g.call("nvnWindowBuilderSetDevice", {wb, r.dev}); g.call("nvnWindowBuilderSetDefaults", {wb});
        g.call("nvnWindowBuilderSetTextures", {wb, 2, arr}); g.call("nvnWindowBuilderSetPresentInterval", {wb, 2});
        CHECK_EQ(g.call("nvnWindowInitialize", {win, wb}), 1ull);
        g.call("nvnSyncInitialize", {sync, r.dev});
        const int before = g.frames;
        auto t0 = std::chrono::steady_clock::now();
        for (int f = 0; f < 5; f++) {
            CHECK_EQ(g.call("nvnWindowAcquireTexture", {win, sync, idx}), 0ull);
            g.call("nvnQueuePresentTexture", {r.queue, win, uint64_t(*g.P<int>(idx))});
        }
        auto issued = std::chrono::steady_clock::now() - t0;
        g.call("nvnQueueFinish", {r.queue});
        auto total = std::chrono::steady_clock::now() - t0;
        CHECK_EQ(g.frames - before, 5);
        CHECK(total >= std::chrono::milliseconds(125));          // 4 intervals of 33.3 ms
        CHECK(total < std::chrono::milliseconds(1500));
        CHECK(issued < total);                                    // the guest ran ahead of the screen (two textures in flight) instead of sleeping per frame
    }
    TEST_MAIN_END();
}
