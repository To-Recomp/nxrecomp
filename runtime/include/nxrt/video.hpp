// Video engines behind /dev/nvhost-nvdec and /dev/nvhost-vic: a host1x command stream parser that routes the
// engine method writes (THI_METHOD0/1) to an engine, and the engines themselves (NVDEC: VP9 decoding, VIC: colour
// conversion into the surface the game samples). Buffers are addressed by device addresses handed out by the
// nvhost MAP_CMD_BUFFER ioctl (`nv_device_ptr`).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>
#include "nxrt/kernel.hpp"

namespace nxrt {

class VideoEngine {
public:
    virtual ~VideoEngine() = default;
    // One engine method write: `method` is the register byte offset / 4 (NVDEC execute = 0xC0), `arg` the value.
    virtual void method(uint32_t method, uint32_t arg) = 0;
};

// Parses the words of host1x command buffers (SETCL / INCR / NONINCR / MASK / IMM) and forwards the writes made to an
// engine class. THI registers: 0x00 INCR_SYNCPT (ignored: every fence counts as reached), 0x10 METHOD0, 0x11 METHOD1.
class Host1xStream {
public:
    explicit Host1xStream(VideoEngine* e) : engine_(e) {}
    void push(const uint32_t* words, size_t n);
private:
    void write(uint32_t offset, uint32_t value);
    VideoEngine* engine_;
    uint32_t cls_ = 0, offset_ = 0, count_ = 0, mask_ = 0, method0_ = 0;
    bool incr_ = false;
};

// Host pointer for `n` bytes at device address `dev` (a mapped nvmap handle), or null.
uint8_t* nv_device_ptr(Process& p, uint64_t dev, size_t n);
// A device address changes with every MAP_CMD_BUFFER; (nvmap handle, offset) names the same memory across submissions. 0 if unmapped.
uint64_t nv_surface_key(Process& p, uint64_t dev);

// A decoded picture: 8-bit 4:2:0 planes without padding (chroma planes are (w+1)/2 x (h+1)/2).
struct DecodedFrame {
    int width = 0, height = 0;
    std::vector<uint8_t> y, u, v;
};
// The picture NVDEC decoded into the surface `luma` (a nv_surface_key) (flushes a frame the decoder still holds back), or null.
std::shared_ptr<const DecodedFrame> video_take_frame(Process& p, uint64_t luma);

std::unique_ptr<VideoEngine> make_nvdec_engine(Process& p);
std::unique_ptr<VideoEngine> make_vic_engine(Process& p);
// Whether a VP9 decoding library (libvpx) could be loaded; the NVDEC engine decodes only if so.
bool video_decoder_available();

} // namespace nxrt
