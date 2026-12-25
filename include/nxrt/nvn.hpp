// NVN (the Switch's graphics API) provided by the run-time. The game's own NVN driver (in its `sdk` module) talks to the GPU
// through nvdrv; this layer replaces it: `nvnBootstrapLoader` is overridden by a host function that hands out host
// implementations of every NVN entry point, rendered with OpenGL 4.5.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nxrt {
class Process;
struct GeneratedProgram;
namespace nvn {

// One finished frame (what the game presented), tightly packed RGBA8, first row at the top.
struct Frame {
    uint32_t width = 0, height = 0;
    const uint8_t* rgba = nullptr;
    uint64_t number = 0;                       // 0-based index of the presented frame
};
// Called on the GPU thread for every presented frame; must return quickly (copy the pixels).
class Presenter {
public:
    virtual ~Presenter() = default;
    virtual void present(const Frame& f) = 0;
    // Whether frame `number` is wanted at all; when no presenter wants it the pixels are not even read back from the GPU.
    virtual bool wants(uint64_t number) { (void)number; return true; }
};

// A window (SDL2, own thread) showing the presented frames; `on_close` runs when the user closes it. Null when the run-time was built without SDL.
std::shared_ptr<Presenter> make_window_presenter(std::function<void()> on_close);

constexpr uint32_t kDriverUboBinding = 35;       // {vec4 alpha reference, uvec4 {NVN alpha function}}: fixed-function state the hardware applies after the shader

// A shader stage translated to GLSL 4.5 (separable program conventions, see docs/NVN.md).
struct TextureBinding {
    uint32_t index = 0;                        // NVN texture binding index (nvnCommandBufferBindTexture / BindSeparateTexture)
    uint32_t sampler_index = 0;                // NVN separate-sampler binding index (0 and 'index' when the handle is combined)
};
struct StageGlsl {
    uint32_t stage = 0;                        // NVNshaderStage
    std::string source;
    uint32_t ubo_vec4[16] = {};                // vec4 count of each declared uniform block (0 = not declared); binding = stage * 16 + index
    std::vector<TextureBinding> textures;      // sampler k of the stage uses GL texture unit stage * 16 + k
    bool alpha_test = false;                   // fragment stage reads the alpha-test state from the driver uniform block (binding kDriverUboBinding)
};
// Turns the shader data the game passed to nvnProgramSetShaders into GLSL. `data` is the GPU address (== guest address) of the
// compiled shader, `control` the guest address of its control section. Returns false with `error` when the shader cannot be
// translated (the run-time then aborts naming the shader).
struct ShaderSource { uint64_t data = 0, control = 0; };
using ShaderCompiler = std::function<bool(const uint8_t* guest_mem, const ShaderSource&, StageGlsl& out, std::string& error)>;

struct Config {
    std::shared_ptr<Presenter> presenter;
    // Replaces the built-in Maxwell shader translation (tests, tools). Default: translate_maxwell.
    ShaderCompiler shader_compiler;
    // Write the first presented frame at or after this time (seconds since the device was created) as PNG; 0 disables.
    double screenshot_after = 0;
    std::string screenshot_file;
    bool log = false;                          // trace every NVN call that is not a plain getter/setter
    int present_interval = 0;                  // --present-interval N: present every N display refreshes whatever the game asks (0: as asked)
    double profile_seconds = 0;                // --profile SEC: print the per-phase frame time report every SEC seconds (docs/PERF.md)
    // Test accelerators (nx-run --time-scale / --no-present / --pad-clock frames / --poke).
    double time_scale = 1.0;                   // present pacing runs this many times faster
    int screenshot_burst = 1;                  // --screenshot-burst N: write N consecutive frames each time a screenshot is due (the file name needs %d)
    bool screenshot_by_frame = false;          // screenshot_after is a frame number (and periodic ones are numbered by frame), not seconds
    std::function<void(uint64_t)> on_frame;    // called on the GPU thread after frame `n` (0-based) was presented or skipped
};

// Registers the NVN host functions with `p` and overrides the guest's `nvnBootstrapLoader` export. Call before the process runs.
// Returns false (with `err`) when the program has no nvnBootstrapLoader export or no OpenGL 4.5 context can be created later is
// only detected at nvnDeviceInitialize (reported as a fatal error naming the cause).
bool install(Process& p, const GeneratedProgram& prog, Config cfg, std::string& err);

// Whether an OpenGL 4.5 core context can be created on this machine (tests print SKIP when it cannot).
bool gpu_available(std::string& why);

} // namespace nvn
} // namespace nxrt
