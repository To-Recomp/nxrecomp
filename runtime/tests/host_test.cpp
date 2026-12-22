// Host back ends: the null back end (always) and the SDL one (when built) pull audio in real time and
// stop pulling when stopped. SDL runs on its dummy audio driver, so no sound device is needed.
#include "check.hpp"
#include "nxrt/host.hpp"
#include <chrono>
#include <cstdlib>
#include <thread>

using namespace nxrt;

static void exercise(HostBackend& be, const char* what) {
    std::atomic<uint64_t> frames{0};
    std::atomic<bool> bad{false};
    auto sink = be.make_audio(48000, 2, [&](int16_t* out, uint32_t n) {
        for (uint32_t i = 0; i < n * 2; i++) out[i] = 0x1234;
        frames += n;
    });
    CHECK(sink != nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(frames.load(), 0ull);                                   // not started: nothing is pulled
    auto t0 = std::chrono::steady_clock::now();
    sink->start();
    while (frames.load() < 4800 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto el = std::chrono::steady_clock::now() - t0;
    if (frames.load() < 4800) std::fprintf(stderr, "%s: only %llu frames pulled in 5 s\n", what, (unsigned long long)frames.load());
    CHECK(frames.load() >= 4800);
    // 4800 frames at 48 kHz take 100 ms of real time (the sink may prefetch a little, so allow 60 ms)
    CHECK(el >= std::chrono::milliseconds(60));
    sink->stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));      // let an in-flight callback finish
    uint64_t at_stop = frames.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_EQ(frames.load(), at_stop);
    (void)bad;
    auto in = be.make_input();
    CHECK(in != nullptr);
    PadState s = in->poll();
    (void)s;
}

int main() {
    auto null = make_null_backend();
    exercise(*null, "null");
    PadState idle = null->make_input()->poll();
    CHECK(!idle.connected); CHECK_EQ(idle.buttons, 0ull);
#ifdef NXRT_HAVE_SDL
#if defined(_WIN32)
    _putenv_s("SDL_AUDIODRIVER", "dummy");
#else
    setenv("SDL_AUDIODRIVER", "dummy", 1);
#endif
    auto sdl = make_sdl_backend();
    CHECK(sdl != nullptr);
    if (sdl) exercise(*sdl, "sdl");
#else
    CHECK(make_sdl_backend() == nullptr);
#endif
    TEST_MAIN_END();
}
