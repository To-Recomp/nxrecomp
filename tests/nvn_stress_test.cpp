// Acquire / submit / fence / present cycles from a render thread while a second guest thread waits on the same fences (two waiters per sync):
// every fence must be signalled by the GPU worker, no wakeup may get lost, and every presented frame must reach the presenter.
// Skips (exit 77) when no OpenGL 4.5 context exists.
#include "nvn_harness.hpp"
#include <atomic>
#include <thread>

using namespace nvt;

int main() {
    std::string why;
    if (!gpu_available(why)) { std::printf("SKIP: %s\n", why.c_str()); return 77; }
    Guest g(nullptr);
    Rig r(g, 0x400000);
    uint64_t dev = r.dev, queue = r.queue, cb = r.cb;
    uint64_t t1 = r.texture(NVN_TEXTURE_TARGET_2D, 32, 32, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY);
    uint64_t t2 = r.texture(NVN_TEXTURE_TARGET_2D, 32, 32, 1, NVN_FORMAT_RGBA8, 1, NVN_TEXTURE_FLAGS_DISPLAY);
    uint64_t wb = g.alloc(kSizeWindowBuilder), win = g.alloc(kSizeWindow), arr = g.alloc(16);
    g.P<uint64_t>(arr)[0] = t1; g.P<uint64_t>(arr)[1] = t2;
    g.call("nvnWindowBuilderSetDevice", {wb, dev}); g.call("nvnWindowBuilderSetDefaults", {wb});
    g.call("nvnWindowBuilderSetTextures", {wb, 2, arr}); g.call("nvnWindowBuilderSetPresentInterval", {wb, 0});
    CHECK_EQ(g.call("nvnWindowInitialize", {win, wb}), 1ull);
    uint64_t acq = g.alloc(kSizeSync), fence[2] = {g.alloc(kSizeSync), g.alloc(kSizeSync)}, idx = g.alloc(8), clr = g.alloc(16);
    g.call("nvnSyncInitialize", {acq, dev}); g.call("nvnSyncInitialize", {fence[0], dev}); g.call("nvnSyncInitialize", {fence[1], dev});
    constexpr int kFrames = 1500;
    std::atomic<int> current{-1}, waits{0}, done{0};
    // second guest thread: waits for each fence the render thread publishes
    Ctx c2{}; c2.mem = g.c.mem; c2.rt = g.c.rt;
    std::thread waiter([&] {
        int seen = 0;
        while (!done.load()) {
            int cur = current.load();
            if (cur < 0 || cur == seen) { std::this_thread::yield(); continue; }
            seen = cur;
            std::memset(c2.x, 0, sizeof c2.x); c2.x[0] = fence[cur & 1]; c2.x[1] = 10000000000ull;
            nxrt_dispatch(c2, g.n->proc_address("nvnSyncWait"));
            waits++;
        }
    });
    float c4[4] = {0.25f, 0.5f, 0.75f, 1.0f}; std::memcpy(g.h(clr), c4, 16);
    for (int f = 0; f < kFrames; f++) {
        CHECK_EQ(g.call("nvnWindowAcquireTexture", {win, acq, idx}), 0ull);
        g.call("nvnSyncWait", {acq, ~0ull});
        int i = *g.P<int>(idx);
        uint64_t a1 = g.alloc(8, 8); *g.P<uint64_t>(a1) = i == 0 ? t1 : t2;
        g.call("nvnCommandBufferBeginRecording", {cb});
        g.call("nvnCommandBufferSetRenderTargets", {cb, 1, a1, 0, 0, 0});
        g.call("nvnCommandBufferClearColor", {cb, 0, clr, 0xF});
        uint64_t hnd = g.call("nvnCommandBufferEndRecording", {cb});
        uint64_t hp = g.alloc(8, 8); *g.P<uint64_t>(hp) = hnd;
        g.call("nvnQueueSubmitCommands", {queue, 1, hp});
        g.call("nvnQueueFenceSync", {queue, fence[f & 1], 0, 0});
        current = f;
        g.call("nvnQueuePresentTexture", {queue, win, uint64_t(i)});
        // the fence of the previous use of this slot must be signalled by now (waits at most 10 s: a lost wakeup fails the test instead of hanging it)
        uint64_t res = g.call("nvnSyncWait", {fence[(f + 1) & 1], 10000000000ull});
        CHECK(res == NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED || res == NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED);
        if (g_failures) break;
    }
    g.call("nvnQueueFinish", {queue});
    done = 1; waiter.join();
    CHECK_EQ(g.frames, kFrames);
    CHECK(waits.load() > 0);
    CHECK(near4(px(g.frame_px, 32, 5, 5), {64, 128, 191, 255}, 1));
    TEST_MAIN_END();
}
