// Host-side model of the NVN objects. Guest memory holds only a small handle ({id, tag}) per NVN object plus the plain
// data of builders and state objects (layouts in guest_layout.hpp); everything else lives here.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "nvn_enums.hpp"
#include "nxrt/nvn.hpp"

namespace nxrt::nvn {

struct HostObj { virtual ~HostObj() = default; };

// ---- texture formats ----------------------------------------------------------------------------------------------------------------
enum class Kind : uint8_t { Float, UNorm, SNorm, UInt, SInt, Depth, Stencil, DepthStencil };
struct FormatInfo {
    uint32_t nvn = 0;
    const char* name = nullptr;
    uint32_t gl_internal = 0, gl_format = 0, gl_type = 0;   // gl_type 0 for compressed formats
    uint8_t  bytes = 0;                                       // bytes per texel (per block for compressed formats)
    uint8_t  block_w = 1, block_h = 1;
    uint8_t  components = 0;
    Kind     kind = Kind::UNorm;
    bool     compressed = false, srgb = false;
    bool     supported = false;                               // has a GL equivalent (otherwise: abort naming the format when used)
    bool     is_depth() const { return kind == Kind::Depth || kind == Kind::DepthStencil; }
    bool     is_color() const { return !is_depth() && kind != Kind::Stencil; }
};
// Never null: an unknown NVN format yields an entry with supported == false.
const FormatInfo& format_info(uint32_t nvn_format);

// ---- texture layout (block-linear "GOB" tiling) ---------------------------------------------------------------------------------
struct TexDesc {
    uint32_t target = NVN_TEXTURE_TARGET_2D, format = 0, flags = 0;
    int32_t width = 1, height = 1, depth = 1, levels = 1, samples = 0;
    uint8_t swizzle[4] = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A};
    uint32_t ds_mode = 0;
    int64_t stride = 0;                                       // linear textures
    int layers() const;                                       // array layers (6 per cube face set), 1 for non-array
    bool is_array_like() const;
};
struct LevelLayout { uint64_t offset = 0, size = 0; uint32_t w = 0, h = 0, d = 0, row_pitch = 0; uint32_t gob_h = 1, gob_d = 1; };
struct TexLayout {
    std::vector<LevelLayout> levels;
    uint64_t layer_stride = 0, total = 0, alignment = 0x1000;
};
// Storage of a texture as NVN lays it out in a memory pool: levels one after another, each in blocks of gobs (64 bytes x 8 rows,
// block height from the level's height), layers aligned to the block size.
TexLayout compute_layout(const TexDesc& d);
// Block-linear de-swizzle of one level (and the inverse) between pool memory and tightly packed rows (width_in_blocks*bytes).
void deswizzle_level(const LevelLayout& l, uint32_t bytes_per_block, uint32_t wblocks, uint32_t hblocks, uint32_t depth, const uint8_t* tiled, uint8_t* linear);
void swizzle_level(const LevelLayout& l, uint32_t bytes_per_block, uint32_t wblocks, uint32_t hblocks, uint32_t depth, const uint8_t* linear, uint8_t* tiled);

// ---- sampler / view ----------------------------------------------------------------------------------------------------------------------
struct SamplerDesc {
    uint32_t min_filter = NVN_MIN_FILTER_NEAREST, mag_filter = NVN_MAG_FILTER_NEAREST;
    uint32_t wrap[3] = {NVN_WRAP_MODE_CLAMP, NVN_WRAP_MODE_CLAMP, NVN_WRAP_MODE_CLAMP};
    float lod_min = 0, lod_max = 1000, lod_bias = 0, lod_snap = 0, max_aniso = 1;
    uint32_t compare_mode = NVN_COMPARE_MODE_NONE, compare_func = NVN_COMPARE_FUNC_LESS, reduction = NVN_SAMPLER_REDUCTION_AVERAGE;
    uint32_t border[4] = {0, 0, 0, 0};                        // raw bits (float/int/uint view of the same 16 bytes)
    bool operator==(const SamplerDesc& o) const;
};
struct ViewDesc {
    uint32_t set_mask = 0;                                    // bit per field present: 1 levels, 2 layers, 4 format, 8 swizzle, 16 dsmode, 32 target
    int32_t level_min = 0, level_count = 0, layer_min = 0, layer_count = 0;
    uint32_t format = 0, ds_mode = 0, target = 0;
    uint8_t swizzle[4] = {2, 3, 4, 5};
};

// ---- pools, buffers, textures --------------------------------------------------------------------------------------------------------------
// GPU virtual addresses of memory pools are the guest addresses of their storage (identity mapping); virtual pools get ranges
// above kVirtualBase and a page table (see Gpu::resolve).
struct MemPool : HostObj { uint64_t addr = 0, size = 0; uint32_t flags = 0; bool virt = false; };
struct BufferObj : HostObj { std::shared_ptr<MemPool> pool; int64_t offset = 0; uint64_t size = 0; uint64_t va() const { return pool->addr + uint64_t(offset); } };

struct TextureObj : HostObj {
    TexDesc d;
    TexLayout layout;
    std::shared_ptr<MemPool> pool; int64_t offset = 0;
    uint64_t packaged = 0;                                    // guest address of packaged (block-linear) texel data
    uint8_t packaged_layout[8] = {};
    uint64_t va() const { return pool ? pool->addr + uint64_t(offset) : 0; }
    uint64_t id = 0;
    // ---- owned by the GPU thread ----
    uint32_t gl = 0;                                          // GL texture object (0 until first use)
    bool host_authoritative = false;                          // GPU wrote it: guest memory is stale
    uint64_t guest_sig = 0;                                   // sampled signature of the guest memory the host copy was built from
    uint64_t sig_epoch = ~0ull;
    bool uploaded = false;
    uint64_t checked_list = ~0ull;                            // submitted-list counter at the last guest-storage check
    ~TextureObj();
};
struct RtSet : HostObj { std::vector<std::pair<std::shared_ptr<TextureObj>, ViewDesc>> v; };
struct SamplerObj : HostObj { SamplerDesc d; };
struct TexPool : HostObj { std::shared_ptr<MemPool> pool; int64_t offset = 0; int size = 0; std::vector<std::shared_ptr<TextureObj>> tex; std::vector<ViewDesc> views; std::mutex m; };
struct SamplerPoolObj : HostObj { std::shared_ptr<MemPool> pool; int64_t offset = 0; int size = 0; std::vector<SamplerDesc> samp; std::vector<bool> valid; std::mutex m; };

struct SyncObj : HostObj {
    std::mutex m; std::condition_variable cv; bool signaled = false;
    uint32_t fences = 0;                                        // QueueFenceSync / acquire signals requested so far
    void signal() { { std::lock_guard<std::mutex> lk(m); signaled = true; } cv.notify_all(); }
    void reset() { std::lock_guard<std::mutex> lk(m); signaled = false; }
};
struct EventObj : HostObj { std::shared_ptr<MemPool> pool; int64_t offset = 0; uint64_t va() const { return pool->addr + uint64_t(offset); } };

struct ProgramObj : HostObj {
    struct Stage { uint64_t data = 0; uint64_t control = 0; uint32_t stage = 0; };
    std::vector<Stage> stages;
    std::vector<StageGlsl> glsl;                              // translated at nvnProgramSetShaders
    uint32_t stage_bits = 0;                                  // GL_*_SHADER_BIT of the stages present
    uint32_t gl_program = 0;                                  // GPU thread
    bool linked = false;
    ~ProgramObj();
};

} // namespace nxrt::nvn
