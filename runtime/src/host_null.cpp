#include "nxrt/host.hpp"
#include <chrono>
#include <thread>
#include <vector>

namespace nxrt {
namespace {
class NullInput : public HostInput { public: PadState poll() override { return PadState{}; } };

class NullAudio : public AudioSink {
public:
    NullAudio(uint32_t rate, uint32_t ch, AudioPull pull, double scale) : rate_(rate), ch_(ch), pull_(std::move(pull)), scale_(scale) {}
    ~NullAudio() override { stop(); }
    void start() override {
        if (run_.exchange(true)) return;
        th_ = std::thread([this] {
            const uint32_t frames = rate_ / 100;                    // 10 ms chunks
            std::vector<int16_t> buf(size_t(frames) * ch_);
            auto next = std::chrono::steady_clock::now();
            while (run_) {
                pull_(buf.data(), frames);
                next += std::chrono::nanoseconds(uint64_t(double(frames) * 1e9 / rate_ / scale_));
                std::this_thread::sleep_until(next);
            }
        });
    }
    void stop() override { if (run_.exchange(false) && th_.joinable()) th_.join(); }
private:
    uint32_t rate_, ch_; AudioPull pull_; double scale_; std::atomic<bool> run_{false}; std::thread th_;
};

class NullBackend : public HostBackend {
public:
    explicit NullBackend(double scale) : scale_(scale) {}
    std::unique_ptr<HostInput> make_input() override { return std::make_unique<NullInput>(); }
    std::unique_ptr<AudioSink> make_audio(uint32_t rate, uint32_t ch, AudioPull pull) override { return std::make_unique<NullAudio>(rate, ch, std::move(pull), scale_); }
private:
    double scale_;
};
}
std::unique_ptr<HostBackend> make_null_backend(double time_scale) { return std::make_unique<NullBackend>(time_scale); }
#ifndef NXRT_HAVE_SDL
std::unique_ptr<HostBackend> make_sdl_backend() { return nullptr; }
#endif
} // namespace nxrt
