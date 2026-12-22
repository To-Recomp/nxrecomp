// SDL2 back end: audio output devices and player-1 input (game controller, keyboard fallback).
// Keyboard state needs a focused SDL window and an event pump, both owned by the window code (the
// display side); without one the keyboard reads as released and only controllers work.
#define SDL_MAIN_HANDLED
#include "nxrt/host.hpp"
#include <SDL.h>
#include <cstdio>
#include <mutex>

namespace nxrt {
namespace {

struct SdlInit {
    SdlInit() { ok = SDL_InitSubSystem(SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) == 0; if (!ok) std::fprintf(stderr, "[host] SDL init failed: %s\n", SDL_GetError()); }
    ~SdlInit() { SDL_QuitSubSystem(SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK); }
    bool ok = false;
};

class SdlInput : public HostInput {
public:
    explicit SdlInput(std::shared_ptr<SdlInit> i) : init_(std::move(i)) {}
    ~SdlInput() override { if (pad_) SDL_GameControllerClose(pad_); }
    PadState poll() override {
        PadState s;
        if (!init_->ok) return s;
        SDL_GameControllerUpdate();
        if (!pad_ || !SDL_GameControllerGetAttached(pad_)) {
            if (pad_) { SDL_GameControllerClose(pad_); pad_ = nullptr; }
            for (int i = 0; i < SDL_NumJoysticks(); i++)
                if (SDL_IsGameController(i)) { pad_ = SDL_GameControllerOpen(i); if (pad_) break; }
        }
        if (pad_) {
            s.connected = true;
            // Nintendo layout: the pad's east button is A, south is B, west is Y, north is X (positional).
            auto b = [&](SDL_GameControllerButton btn, uint64_t bit) { if (SDL_GameControllerGetButton(pad_, btn)) s.buttons |= bit; };
            b(SDL_CONTROLLER_BUTTON_B, NPAD_A); b(SDL_CONTROLLER_BUTTON_A, NPAD_B);
            b(SDL_CONTROLLER_BUTTON_Y, NPAD_X); b(SDL_CONTROLLER_BUTTON_X, NPAD_Y);
            b(SDL_CONTROLLER_BUTTON_LEFTSTICK, NPAD_StickL); b(SDL_CONTROLLER_BUTTON_RIGHTSTICK, NPAD_StickR);
            b(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, NPAD_L); b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, NPAD_R);
            b(SDL_CONTROLLER_BUTTON_START, NPAD_Plus); b(SDL_CONTROLLER_BUTTON_BACK, NPAD_Minus);
            b(SDL_CONTROLLER_BUTTON_DPAD_LEFT, NPAD_Left); b(SDL_CONTROLLER_BUTTON_DPAD_UP, NPAD_Up);
            b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, NPAD_Right); b(SDL_CONTROLLER_BUTTON_DPAD_DOWN, NPAD_Down);
            if (SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) s.buttons |= NPAD_ZL;
            if (SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) s.buttons |= NPAD_ZR;
            auto ax = [&](SDL_GameControllerAxis a, bool invert) { int v = SDL_GameControllerGetAxis(pad_, a); if (v < -32767) v = -32767; return invert ? -v : v; };
            s.lx = ax(SDL_CONTROLLER_AXIS_LEFTX, false);  s.ly = ax(SDL_CONTROLLER_AXIS_LEFTY, true);
            s.rx = ax(SDL_CONTROLLER_AXIS_RIGHTX, false); s.ry = ax(SDL_CONTROLLER_AXIS_RIGHTY, true);
            return s;
        }
        // keyboard fallback: arrows = d-pad, WASD = left stick, K/J/I/U = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter/Backspace = +/-
        const Uint8* k = SDL_GetKeyboardState(nullptr);
        if (!k) return s;
        auto key = [&](SDL_Scancode sc, uint64_t bit) { if (k[sc]) { s.buttons |= bit; s.connected = true; } };
        key(SDL_SCANCODE_K, NPAD_A); key(SDL_SCANCODE_J, NPAD_B); key(SDL_SCANCODE_I, NPAD_X); key(SDL_SCANCODE_U, NPAD_Y);
        key(SDL_SCANCODE_Q, NPAD_L); key(SDL_SCANCODE_E, NPAD_R); key(SDL_SCANCODE_1, NPAD_ZL); key(SDL_SCANCODE_3, NPAD_ZR);
        key(SDL_SCANCODE_RETURN, NPAD_Plus); key(SDL_SCANCODE_BACKSPACE, NPAD_Minus);
        key(SDL_SCANCODE_LEFT, NPAD_Left); key(SDL_SCANCODE_UP, NPAD_Up); key(SDL_SCANCODE_RIGHT, NPAD_Right); key(SDL_SCANCODE_DOWN, NPAD_Down);
        if (k[SDL_SCANCODE_A]) s.lx -= 32767; if (k[SDL_SCANCODE_D]) s.lx += 32767;
        if (k[SDL_SCANCODE_W]) s.ly += 32767; if (k[SDL_SCANCODE_S]) s.ly -= 32767;
        if (s.lx || s.ly) s.connected = true;
        // a keyboard player is always "connected" so the game does not wait for a controller
        s.connected = true;
        return s;
    }
private:
    std::shared_ptr<SdlInit> init_;
    SDL_GameController* pad_ = nullptr;
};

class SdlAudio : public AudioSink {
public:
    SdlAudio(std::shared_ptr<SdlInit> i, uint32_t rate, uint32_t ch, AudioPull pull) : init_(std::move(i)), pull_(std::move(pull)), ch_(ch) {
        SDL_AudioSpec want{}, have{};
        want.freq = int(rate); want.format = AUDIO_S16SYS; want.channels = Uint8(ch); want.samples = 1024;
        want.callback = &SdlAudio::cb; want.userdata = this;
        dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);     // SDL converts to what the hardware wants
        if (!dev_) std::fprintf(stderr, "[host] SDL audio device failed: %s\n", SDL_GetError());
    }
    ~SdlAudio() override { if (dev_) SDL_CloseAudioDevice(dev_); }
    void start() override { if (dev_) SDL_PauseAudioDevice(dev_, 0); }
    void stop() override { if (dev_) SDL_PauseAudioDevice(dev_, 1); }
private:
    static void cb(void* u, Uint8* stream, int len) {
        auto* s = static_cast<SdlAudio*>(u);
        s->pull_(reinterpret_cast<int16_t*>(stream), uint32_t(len) / (2 * s->ch_));
    }
    std::shared_ptr<SdlInit> init_; AudioPull pull_; uint32_t ch_; SDL_AudioDeviceID dev_ = 0;
};

class SdlBackend : public HostBackend {
public:
    SdlBackend() : init_(std::make_shared<SdlInit>()) {}
    std::unique_ptr<HostInput> make_input() override { return std::make_unique<SdlInput>(init_); }
    std::unique_ptr<AudioSink> make_audio(uint32_t rate, uint32_t ch, AudioPull pull) override {
        if (!init_->ok) return make_null_backend()->make_audio(rate, ch, std::move(pull));
        return std::make_unique<SdlAudio>(init_, rate, ch, std::move(pull));
    }
private:
    std::shared_ptr<SdlInit> init_;
};

} // namespace

std::unique_ptr<HostBackend> make_sdl_backend() { return std::make_unique<SdlBackend>(); }

} // namespace nxrt
