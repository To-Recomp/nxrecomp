// Host back ends the services talk to: controller input and audio output. Implementations that need
// SDL live in runtime/src/host_sdl.cpp (built when SDL2 is available); without it the null back ends
// are used (no input, audio consumed in real time and discarded).
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace nxrt {

// NpadButton bit positions (switchbrew "HID Shared Memory").
enum NpadButton : uint64_t {
    NPAD_A = 1ull << 0, NPAD_B = 1ull << 1, NPAD_X = 1ull << 2, NPAD_Y = 1ull << 3,
    NPAD_StickL = 1ull << 4, NPAD_StickR = 1ull << 5, NPAD_L = 1ull << 6, NPAD_R = 1ull << 7,
    NPAD_ZL = 1ull << 8, NPAD_ZR = 1ull << 9, NPAD_Plus = 1ull << 10, NPAD_Minus = 1ull << 11,
    NPAD_Left = 1ull << 12, NPAD_Up = 1ull << 13, NPAD_Right = 1ull << 14, NPAD_Down = 1ull << 15,
};

struct PadState {
    bool connected = false;
    uint64_t buttons = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;      // -32767..32767, y positive = up
};

class HostInput {
public:
    virtual ~HostInput() = default;
    // Sample player 1's pad. Called ~60 times per second from a service thread.
    virtual PadState poll() = 0;
};

// An audio output stream: the backend calls `pull` (from its own thread) whenever it needs
// `frames` interleaved signed 16-bit frames; the callback must fill the whole buffer (silence if empty).
using AudioPull = std::function<void(int16_t* out, uint32_t frames)>;
class AudioSink {
public:
    virtual ~AudioSink() = default;
    virtual void start() = 0;
    virtual void stop() = 0;
};

class HostBackend {
public:
    virtual ~HostBackend() = default;
    virtual std::unique_ptr<HostInput> make_input() = 0;
    virtual std::unique_ptr<AudioSink> make_audio(uint32_t rate, uint32_t channels, AudioPull pull) = 0;
};

// Backend that talks to nothing: no pad, audio is pulled at the stream's rate by a timer thread and dropped.
std::unique_ptr<HostBackend> make_null_backend(double time_scale = 1.0);   // time_scale: the audio clock runs that many times faster
// SDL2 backend; returns null when the library was built without SDL.
std::unique_ptr<HostBackend> make_sdl_backend();

} // namespace nxrt
