// Layouts of the plain-data NVN objects the guest keeps in its own memory. NVN declares them opaque (byte arrays of fixed size),
// so any layout that fits is valid as long as every function agrees; sizes are those of the public NVN headers.
#pragma once
#include <cstdint>

namespace nxrt::nvn {

constexpr uint32_t kSizeDevice = 0x3000, kSizeDeviceBuilder = 0x40, kSizeQueue = 0x2000, kSizeQueueBuilder = 0x40, kSizeWindow = 384,
    kSizeWindowBuilder = 0x40, kSizeTexture = 0xC0, kSizeTextureView = 0x10, kSizeTextureBuilder = 0x80, kSizeCommandBuffer = 0xA0,
    kSizeSync = 0x40, kSizeProgram = 0xC0, kSizeMemoryPool = 0x100, kSizeMemoryPoolBuilder = 0x40, kSizeTexturePool = 0x20,
    kSizeSamplerPool = 0x20, kSizeSamplerBuilder = 0x40, kSizeSampler = 0x30, kSizeBufferBuilder = 0x40, kSizeBuffer = 0x30,
    kSizeEvent = 0x40, kSizeEventBuilder = 0x20;

// Every object with host state starts with this handle.
struct Handle { uint32_t id; uint32_t tag; };
constexpr uint32_t kTagBase = 0x4e564e00;      // 'NVN\0' + type
enum Tag : uint32_t { T_Device = 1, T_Queue, T_Window, T_Texture, T_CommandBuffer, T_Sync, T_Program, T_MemoryPool, T_TexturePool, T_SamplerPool,
                      T_Sampler, T_Buffer, T_Event };

struct DeviceBuilderData { uint32_t flags; };
struct QueueBuilderData { uint64_t device; uint32_t flags, priority; uint64_t cmd_size, compute_size, control_size, memory, memory_size, flush_threshold; };
static_assert(sizeof(QueueBuilderData) <= kSizeQueueBuilder);
struct MemoryPoolBuilderData { uint64_t device, memory, size; uint32_t flags; };
struct BufferBuilderData { uint64_t device, pool; int64_t offset; uint64_t size; };
struct EventBuilderData { uint64_t pool; int64_t offset; };
struct WindowBuilderData { uint64_t device, native; int32_t num_textures, num_active, present_interval; uint32_t pad; uint64_t textures[4]; };
static_assert(sizeof(WindowBuilderData) <= kSizeWindowBuilder);
struct TextureBuilderData {
    uint64_t device; uint32_t flags, target; int32_t width, height, depth, levels; uint32_t format; int32_t samples;
    uint8_t swizzle[4]; uint32_t ds_mode; uint64_t pool; int64_t offset; int64_t stride; uint64_t packaged; uint32_t gl_name, pad; uint8_t packaged_layout[8];
};
static_assert(sizeof(TextureBuilderData) <= kSizeTextureBuilder);
// The sampler builder of Symphonia Remastered 1.3.1 lives in a 0x40-byte local right below the saved frame pointer and return address: whatever
// the header says, nothing beyond 0x40 bytes may be written (the enums are small numbers, one byte each).
struct SamplerBuilderData {
    uint64_t device; float lod_min, lod_max, lod_bias, lod_snap, max_aniso; uint32_t border[4];
    uint8_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
};
static_assert(sizeof(SamplerBuilderData) <= kSizeSamplerBuilder);
// NVNtextureView is 16 bytes (Unity keeps it in a 16-byte stack slot next to the 24-byte copy region); the fields are packed to fit
struct TextureViewData { uint8_t set_mask, ds_mode, target, pad; uint16_t format; int16_t layer_min, layer_count; uint8_t level_min, level_count; uint8_t swizzle[4]; };
static_assert(sizeof(TextureViewData) == kSizeTextureView);
struct CopyRegion { int32_t x, y, z, w, h, d; };

// ---- state objects ----------------------------------------------------------------------------------------------------------------------
struct BlendStateData { uint8_t target_overlap, src_rgb, dst_rgb, src_a, dst_a, eq, adv_mode, pad; };   // target:3 | overlap:2<<3 ; eq: rgb:3 | a:3<<3 | premul<<6 | normdst<<7
struct ColorStateData { uint8_t blend_enable, logic_op, alpha_func, pad; };
struct ChannelMaskData { uint32_t mask; };                                                                  // 4 bits per target
struct DepthStencilData { uint8_t flags, depth_func, front_a, front_b, back_a, back_b, pad[2]; };            // flags: 1 depth test, 2 depth write, 4 stencil test; a: func | fail<<4, b: dfail | dpass<<4
struct PolygonData { uint8_t cull, front_face, mode, offset_enables; };
struct VertexAttribData { uint8_t format, stream; uint16_t offset; };
struct VertexStreamData { uint32_t stride, divisor; };
struct MultisampleData { uint8_t samples, raster_samples, flags, cov_mod, cov_color_output, grid_w, grid_h, pad; uint8_t reserved[16]; };   // flags: 1 enable, 2 a2c, 4 a2c dither, 8 cov2color, 16 locs, 32 grid
static_assert(sizeof(BlendStateData) == 8 && sizeof(DepthStencilData) == 8 && sizeof(VertexStreamData) == 8 && sizeof(VertexAttribData) == 4 && sizeof(ColorStateData) == 4 && sizeof(PolygonData) == 4);
static_assert(sizeof(MultisampleData) == 24);

} // namespace nxrt::nvn
