// A window for the presented frames, on its own thread (SDL2). It owns no OpenGL context shared with the NVN back end: frames arrive as RGBA8 and are
// copied to an SDL texture, so SDL's renderer cannot disturb the GPU thread's context. Without SDL `make_window_presenter` returns null.
#include "nxrt/nvn.hpp"

#if defined(NXRT_HAVE_SDL)
#include <SDL.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace nxrt::nvn {
namespace {
class WindowPresenter final : public Presenter {
public:
    explicit WindowPresenter(std::function<void()> on_close) : on_close_(std::move(on_close)), thread_([this] { run(); }) {}
    ~WindowPresenter() override {
        { std::lock_guard<std::mutex> l(m_); quit_ = true; }
        cv_.notify_all();
        thread_.join();
    }
    void present(const Frame& f) override {
        std::lock_guard<std::mutex> l(m_);
        w_ = f.width; h_ = f.height;
        pixels_.assign(f.rgba, f.rgba + size_t(f.width) * f.height * 4);
        fresh_ = true;
        cv_.notify_one();
    }

private:
    void run() {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) { std::fprintf(stderr, "[nvn] SDL video init failed: %s (no window)\n", SDL_GetError()); return; }
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        SDL_Window* win = SDL_CreateWindow("nxrecomp", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720, SDL_WINDOW_RESIZABLE);
        SDL_Renderer* ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : nullptr;
        if (win && !ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
        if (!ren) { std::fprintf(stderr, "[nvn] cannot create a window: %s\n", SDL_GetError()); if (win) SDL_DestroyWindow(win); SDL_QuitSubSystem(SDL_INIT_VIDEO); return; }
        SDL_Texture* tex = nullptr;
        uint32_t tw = 0, th = 0;
        std::vector<uint8_t> local;
        for (;;) {
            bool have = false;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait_for(l, std::chrono::milliseconds(8), [&] { return fresh_ || quit_; });
                if (quit_) break;
                if (fresh_) { local.swap(pixels_); tw = w_; th = h_; fresh_ = false; have = true; }
            }
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                if (e.type == SDL_QUIT || (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE)) { if (on_close_) on_close_(); }
                else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F11) {
                    SDL_SetWindowFullscreen(win, (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
            }
            if (!have) continue;
            int cw = 0, ch = 0;
            if (tex) SDL_QueryTexture(tex, nullptr, nullptr, &cw, &ch);
            if (!tex || uint32_t(cw) != tw || uint32_t(ch) != th) {
                if (tex) SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, int(tw), int(th));    // bytes R,G,B,A in memory
                if (!tex) { std::fprintf(stderr, "[nvn] cannot create the frame texture: %s\n", SDL_GetError()); break; }
            }
            SDL_UpdateTexture(tex, nullptr, local.data(), int(tw) * 4);
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, nullptr, nullptr);
            SDL_RenderPresent(ren);
        }
        if (tex) SDL_DestroyTexture(tex);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }

    std::function<void()> on_close_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<uint8_t> pixels_;
    uint32_t w_ = 0, h_ = 0;
    bool fresh_ = false, quit_ = false;
    std::thread thread_;                       // last: starts running once everything above exists
};
}   // namespace

std::shared_ptr<Presenter> make_window_presenter(std::function<void()> on_close) { return std::make_shared<WindowPresenter>(std::move(on_close)); }
}   // namespace nxrt::nvn
#else
namespace nxrt::nvn {
std::shared_ptr<Presenter> make_window_presenter(std::function<void()>) { return nullptr; }
}   // namespace nxrt::nvn
#endif
