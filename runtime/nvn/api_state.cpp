// Builders and state objects: plain data in guest memory (layouts in guest_layout.hpp); no host objects involved.
#include "nvn_state.hpp"
#include <cstring>

namespace nxrt::nvn {
namespace {

template <class S, class T, T S::*M> void set_i(Ctx& c) { gp<S>(c, c.x[0])->*M = T(c.x[1]); }
template <class S, class T, T S::*M> void get_i(Ctx& c) { c.x[0] = uint64_t(int64_t(gp<S>(c, c.x[0])->*M)); }
template <class S, class T, T S::*M> void set_f(Ctx& c) { gp<S>(c, c.x[0])->*M = F(c, 0); }
template <class S, class T, T S::*M> void get_f(Ctx& c) { retf(c, gp<S>(c, c.x[0])->*M); }
#define SETI(NAME, S, M) t.add("nvn" NAME, &set_i<S, decltype(S::M), &S::M>)
#define GETI(NAME, S, M) t.add("nvn" NAME, &get_i<S, decltype(S::M), &S::M>)
#define SETF(NAME, S, M) t.add("nvn" NAME, &set_f<S, decltype(S::M), &S::M>)
#define GETF(NAME, S, M) t.add("nvn" NAME, &get_f<S, decltype(S::M), &S::M>)
#define FN(NAME) t.add("nvn" NAME, +[](Ctx& c)

template <class T> void zero(Ctx& c, uint64_t a, size_t n = sizeof(T)) { std::memset(hp(c, a), 0, n); (void)sizeof(T); }
template <class T> T* out(Ctx& c, int i) { return c.x[i] ? gp<T>(c, c.x[i]) : nullptr; }

// ---- blend state: target_overlap = target | overlap << 3 ; eq = rgb | a << 3 | premul << 6 | normdst << 7 ----
void blend_defaults(BlendStateData* b) { *b = {}; b->src_rgb = NVN_BLEND_FUNC_ONE; b->src_a = NVN_BLEND_FUNC_ONE; b->dst_rgb = NVN_BLEND_FUNC_ZERO; b->dst_a = NVN_BLEND_FUNC_ZERO; b->eq = NVN_BLEND_EQUATION_ADD | (NVN_BLEND_EQUATION_ADD << 3); }

void register_builders(FnTable& t) {
    // device builder
    FN("DeviceBuilderSetDefaults") { gp<DeviceBuilderData>(c, c.x[0])->flags = 0; });
    SETI("DeviceBuilderSetFlags", DeviceBuilderData, flags); GETI("DeviceBuilderGetFlags", DeviceBuilderData, flags);
    // queue builder
    FN("QueueBuilderSetDefaults") {
        auto* b = gp<QueueBuilderData>(c, c.x[0]); uint64_t dev = b->device; *b = {}; b->device = dev;
        b->cmd_size = 65536; b->compute_size = 262144; b->control_size = 16384; b->flush_threshold = 4096; b->priority = 1; });
    SETI("QueueBuilderSetDevice", QueueBuilderData, device); GETI("QueueBuilderGetDevice", QueueBuilderData, device);
    SETI("QueueBuilderSetFlags", QueueBuilderData, flags); GETI("QueueBuilderGetFlags", QueueBuilderData, flags);
    SETI("QueueBuilderSetCommandMemorySize", QueueBuilderData, cmd_size); GETI("QueueBuilderGetCommandMemorySize", QueueBuilderData, cmd_size);
    SETI("QueueBuilderSetComputeMemorySize", QueueBuilderData, compute_size); GETI("QueueBuilderGetComputeMemorySize", QueueBuilderData, compute_size);
    SETI("QueueBuilderSetControlMemorySize", QueueBuilderData, control_size); GETI("QueueBuilderGetControlMemorySize", QueueBuilderData, control_size);
    SETI("QueueBuilderSetCommandFlushThreshold", QueueBuilderData, flush_threshold); GETI("QueueBuilderGetCommandFlushThreshold", QueueBuilderData, flush_threshold);
    SETI("QueueBuilderSetQueuePriority", QueueBuilderData, priority); GETI("QueueBuilderGetQueuePriority", QueueBuilderData, priority);
    FN("QueueBuilderSetQueueMemory") { auto* b = gp<QueueBuilderData>(c, c.x[0]); b->memory = c.x[1]; b->memory_size = c.x[2]; });
    GETI("QueueBuilderGetQueueMemory", QueueBuilderData, memory); GETI("QueueBuilderGetMemory", QueueBuilderData, memory);
    GETI("QueueBuilderGetMemorySize", QueueBuilderData, memory_size);
    FN("QueueBuilderGetQueueMemorySize") {
        auto* b = gp<QueueBuilderData>(c, c.x[0]);
        c.x[0] = (b->cmd_size + b->compute_size + b->control_size + 0xFFF) & ~uint64_t(0xFFF); });
    // memory pool builder
    FN("MemoryPoolBuilderSetDefaults") { auto* b = gp<MemoryPoolBuilderData>(c, c.x[0]); uint64_t d = b->device; *b = {}; b->device = d; b->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED; });
    SETI("MemoryPoolBuilderSetDevice", MemoryPoolBuilderData, device); GETI("MemoryPoolBuilderGetDevice", MemoryPoolBuilderData, device);
    FN("MemoryPoolBuilderSetStorage") { auto* b = gp<MemoryPoolBuilderData>(c, c.x[0]); b->memory = c.x[1]; b->size = c.x[2]; });
    SETI("MemoryPoolBuilderSetFlags", MemoryPoolBuilderData, flags); GETI("MemoryPoolBuilderGetFlags", MemoryPoolBuilderData, flags);
    GETI("MemoryPoolBuilderGetMemory", MemoryPoolBuilderData, memory); GETI("MemoryPoolBuilderGetSize", MemoryPoolBuilderData, size);
    // buffer builder
    FN("BufferBuilderSetDefaults") { auto* b = gp<BufferBuilderData>(c, c.x[0]); uint64_t d = b->device; *b = {}; b->device = d; });
    SETI("BufferBuilderSetDevice", BufferBuilderData, device); GETI("BufferBuilderGetDevice", BufferBuilderData, device);
    FN("BufferBuilderSetStorage") { auto* b = gp<BufferBuilderData>(c, c.x[0]); b->pool = c.x[1]; b->offset = int64_t(c.x[2]); b->size = c.x[3]; });
    GETI("BufferBuilderGetMemoryPool", BufferBuilderData, pool); GETI("BufferBuilderGetMemoryOffset", BufferBuilderData, offset); GETI("BufferBuilderGetSize", BufferBuilderData, size);
    // event builder
    FN("EventBuilderSetDefaults") { zero<EventBuilderData>(c, c.x[0]); });
    FN("EventBuilderSetStorage") { auto* b = gp<EventBuilderData>(c, c.x[0]); b->pool = c.x[1]; b->offset = int64_t(c.x[2]); });
    GETI("EventBuilderGetMemoryPool", EventBuilderData, pool); GETI("EventBuilderGetMemoryOffset", EventBuilderData, offset);
    FN("EventBuilderGetStorage") { auto* b = gp<EventBuilderData>(c, c.x[0]); c.x[0] = b->pool; c.x[1] = uint64_t(b->offset); });
    // window builder
    FN("WindowBuilderSetDefaults") { auto* b = gp<WindowBuilderData>(c, c.x[0]); uint64_t d = b->device; *b = {}; b->device = d; b->present_interval = 1; });
    SETI("WindowBuilderSetDevice", WindowBuilderData, device); GETI("WindowBuilderGetDevice", WindowBuilderData, device);
    SETI("WindowBuilderSetNativeWindow", WindowBuilderData, native); GETI("WindowBuilderGetNativeWindow", WindowBuilderData, native);
    SETI("WindowBuilderSetPresentInterval", WindowBuilderData, present_interval); GETI("WindowBuilderGetPresentInterval", WindowBuilderData, present_interval);
    FN("WindowBuilderSetTextures") {
        auto* b = gp<WindowBuilderData>(c, c.x[0]); int n = I(c, 1);
        if (n < 1 || n > 4) nvn_fatal(c, "nvnWindowBuilderSetTextures with %d textures (1..4 supported)", n);
        b->num_textures = n; b->num_active = n;
        for (int i = 0; i < n; i++) b->textures[i] = *gp<uint64_t>(c, c.x[2] + 8u * uint64_t(i)); });
    FN("WindowBuilderSetNumActiveTextures") { gp<WindowBuilderData>(c, c.x[0])->num_active = I(c, 1); });
    GETI("WindowBuilderGetNumActiveTextures", WindowBuilderData, num_active); GETI("WindowBuilderGetNumTextures", WindowBuilderData, num_textures);
    FN("WindowBuilderGetTexture") { auto* b = gp<WindowBuilderData>(c, c.x[0]); int i = I(c, 1); c.x[0] = (i >= 0 && i < b->num_textures) ? b->textures[i] : 0; });
    // texture builder
    FN("TextureBuilderSetDefaults") {
        auto* b = gp<TextureBuilderData>(c, c.x[0]); uint64_t d = b->device; *b = {}; b->device = d;
        b->target = NVN_TEXTURE_TARGET_2D; b->width = b->height = b->depth = b->levels = 1; b->swizzle[0] = 2; b->swizzle[1] = 3; b->swizzle[2] = 4; b->swizzle[3] = 5; });
    SETI("TextureBuilderSetDevice", TextureBuilderData, device); GETI("TextureBuilderGetDevice", TextureBuilderData, device);
    SETI("TextureBuilderSetFlags", TextureBuilderData, flags); GETI("TextureBuilderGetFlags", TextureBuilderData, flags);
    SETI("TextureBuilderSetTarget", TextureBuilderData, target); GETI("TextureBuilderGetTarget", TextureBuilderData, target);
    SETI("TextureBuilderSetWidth", TextureBuilderData, width); GETI("TextureBuilderGetWidth", TextureBuilderData, width);
    SETI("TextureBuilderSetHeight", TextureBuilderData, height); GETI("TextureBuilderGetHeight", TextureBuilderData, height);
    SETI("TextureBuilderSetDepth", TextureBuilderData, depth); GETI("TextureBuilderGetDepth", TextureBuilderData, depth);
    SETI("TextureBuilderSetLevels", TextureBuilderData, levels); GETI("TextureBuilderGetLevels", TextureBuilderData, levels);
    SETI("TextureBuilderSetFormat", TextureBuilderData, format); GETI("TextureBuilderGetFormat", TextureBuilderData, format);
    SETI("TextureBuilderSetSamples", TextureBuilderData, samples); GETI("TextureBuilderGetSamples", TextureBuilderData, samples);
    SETI("TextureBuilderSetDepthStencilMode", TextureBuilderData, ds_mode); GETI("TextureBuilderGetDepthStencilMode", TextureBuilderData, ds_mode);
    SETI("TextureBuilderSetStride", TextureBuilderData, stride); GETI("TextureBuilderGetStride", TextureBuilderData, stride);
    SETI("TextureBuilderSetGLTextureName", TextureBuilderData, gl_name); GETI("TextureBuilderGetGLTextureName", TextureBuilderData, gl_name);
    SETI("TextureBuilderSetPackagedTextureData", TextureBuilderData, packaged); GETI("TextureBuilderGetPackagedTextureData", TextureBuilderData, packaged);
    FN("TextureBuilderSetSize1D") { auto* b = gp<TextureBuilderData>(c, c.x[0]); b->target = NVN_TEXTURE_TARGET_1D; b->width = I(c, 1); });
    FN("TextureBuilderSetSize2D") { auto* b = gp<TextureBuilderData>(c, c.x[0]); b->target = NVN_TEXTURE_TARGET_2D; b->width = I(c, 1); b->height = I(c, 2); });
    FN("TextureBuilderSetSize3D") { auto* b = gp<TextureBuilderData>(c, c.x[0]); b->target = NVN_TEXTURE_TARGET_3D; b->width = I(c, 1); b->height = I(c, 2); b->depth = I(c, 3); });
    FN("TextureBuilderSetSwizzle") { auto* b = gp<TextureBuilderData>(c, c.x[0]); for (int i = 0; i < 4; i++) b->swizzle[i] = uint8_t(c.x[1 + i]); });
    FN("TextureBuilderGetSwizzle") { auto* b = gp<TextureBuilderData>(c, c.x[0]); for (int i = 0; i < 4; i++) *gp<uint32_t>(c, c.x[1 + i]) = b->swizzle[i]; });
    FN("TextureBuilderSetStorage") { auto* b = gp<TextureBuilderData>(c, c.x[0]); b->pool = c.x[1]; b->offset = int64_t(c.x[2]); });
    GETI("TextureBuilderGetMemoryPool", TextureBuilderData, pool); GETI("TextureBuilderGetMemoryOffset", TextureBuilderData, offset);
    FN("TextureBuilderSetPackagedTextureLayout") { std::memcpy(gp<TextureBuilderData>(c, c.x[0])->packaged_layout, hp(c, c.x[1]), 8); });
    FN("TextureBuilderGetPackagedTextureLayout") { std::memcpy(hp(c, c.x[1]), gp<TextureBuilderData>(c, c.x[0])->packaged_layout, 8); });
    // sampler builder
    FN("SamplerBuilderSetDefaults") {
        auto* b = gp<SamplerBuilderData>(c, c.x[0]); uint64_t d = b->device; *b = {}; b->device = d;
        b->wrap[0] = b->wrap[1] = b->wrap[2] = NVN_WRAP_MODE_REPEAT; b->lod_max = 1000.0f; b->compare_func = NVN_COMPARE_FUNC_LESS; b->max_aniso = 1.0f; });
    SETI("SamplerBuilderSetDevice", SamplerBuilderData, device); GETI("SamplerBuilderGetDevice", SamplerBuilderData, device);
    FN("SamplerBuilderSetMinMagFilter") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); b->min_filter = U(c, 1); b->mag_filter = U(c, 2); });
    FN("SamplerBuilderGetMinMagFilter") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); *gp<uint32_t>(c, c.x[1]) = b->min_filter; *gp<uint32_t>(c, c.x[2]) = b->mag_filter; });
    FN("SamplerBuilderSetWrapMode") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); for (int i = 0; i < 3; i++) b->wrap[i] = U(c, 1 + i); });
    FN("SamplerBuilderGetWrapMode") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); for (int i = 0; i < 3; i++) *gp<uint32_t>(c, c.x[1 + i]) = b->wrap[i]; });
    FN("SamplerBuilderSetLodClamp") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); b->lod_min = F(c, 0); b->lod_max = F(c, 1); });
    FN("SamplerBuilderGetLodClamp") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); *gp<float>(c, c.x[1]) = b->lod_min; *gp<float>(c, c.x[2]) = b->lod_max; });
    SETF("SamplerBuilderSetLodBias", SamplerBuilderData, lod_bias); GETF("SamplerBuilderGetLodBias", SamplerBuilderData, lod_bias);
    SETF("SamplerBuilderSetLodSnap", SamplerBuilderData, lod_snap); GETF("SamplerBuilderGetLodSnap", SamplerBuilderData, lod_snap);
    SETF("SamplerBuilderSetMaxAnisotropy", SamplerBuilderData, max_aniso); GETF("SamplerBuilderGetMaxAnisotropy", SamplerBuilderData, max_aniso);
    SETI("SamplerBuilderSetReductionFilter", SamplerBuilderData, reduction); GETI("SamplerBuilderGetReductionFilter", SamplerBuilderData, reduction);
    FN("SamplerBuilderSetCompare") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); b->compare_mode = U(c, 1); b->compare_func = U(c, 2); });
    FN("SamplerBuilderGetCompare") { auto* b = gp<SamplerBuilderData>(c, c.x[0]); *gp<uint32_t>(c, c.x[1]) = b->compare_mode; *gp<uint32_t>(c, c.x[2]) = b->compare_func; });
    for (const char* sfx : {"", "i", "ui"}) { (void)sfx; }
    FN("SamplerBuilderSetBorderColor") { std::memcpy(gp<SamplerBuilderData>(c, c.x[0])->border, hp(c, c.x[1]), 16); });
    FN("SamplerBuilderSetBorderColori") { std::memcpy(gp<SamplerBuilderData>(c, c.x[0])->border, hp(c, c.x[1]), 16); });
    FN("SamplerBuilderSetBorderColorui") { std::memcpy(gp<SamplerBuilderData>(c, c.x[0])->border, hp(c, c.x[1]), 16); });
    FN("SamplerBuilderGetBorderColor") { std::memcpy(hp(c, c.x[1]), gp<SamplerBuilderData>(c, c.x[0])->border, 16); });
    FN("SamplerBuilderGetBorderColori") { std::memcpy(hp(c, c.x[1]), gp<SamplerBuilderData>(c, c.x[0])->border, 16); });
    FN("SamplerBuilderGetBorderColorui") { std::memcpy(hp(c, c.x[1]), gp<SamplerBuilderData>(c, c.x[0])->border, 16); });
}

void register_views(FnTable& t) {
    FN("TextureViewSetDefaults") { zero<TextureViewData>(c, c.x[0]); });
    FN("TextureViewSetLevels") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 1; v->level_min = I(c, 1); v->level_count = I(c, 2); });
    FN("TextureViewSetLayers") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 2; v->layer_min = I(c, 1); v->layer_count = I(c, 2); });
    FN("TextureViewSetFormat") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 4; v->format = U(c, 1); });
    FN("TextureViewSetSwizzle") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 8; for (int i = 0; i < 4; i++) v->swizzle[i] = uint8_t(c.x[1 + i]); });
    FN("TextureViewSetDepthStencilMode") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 16; v->ds_mode = U(c, 1); });
    FN("TextureViewSetTarget") { auto* v = gp<TextureViewData>(c, c.x[0]); v->set_mask |= 32; v->target = U(c, 1); });
    FN("TextureViewGetLevels") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 1; if (s) { *gp<int32_t>(c, c.x[1]) = v->level_min; *gp<int32_t>(c, c.x[2]) = v->level_count; } c.x[0] = s; });
    FN("TextureViewGetLayers") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 2; if (s) { *gp<int32_t>(c, c.x[1]) = v->layer_min; *gp<int32_t>(c, c.x[2]) = v->layer_count; } c.x[0] = s; });
    FN("TextureViewGetFormat") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 4; if (s) *gp<uint32_t>(c, c.x[1]) = v->format; c.x[0] = s; });
    FN("TextureViewGetSwizzle") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 8; if (s) for (int i = 0; i < 4; i++) *gp<uint32_t>(c, c.x[1 + i]) = v->swizzle[i]; c.x[0] = s; });
    FN("TextureViewGetDepthStencilMode") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 16; if (s) *gp<uint32_t>(c, c.x[1]) = v->ds_mode; c.x[0] = s; });
    FN("TextureViewGetTarget") { auto* v = gp<TextureViewData>(c, c.x[0]); bool s = v->set_mask & 32; if (s) *gp<uint32_t>(c, c.x[1]) = v->target; c.x[0] = s; });
    FN("TextureViewCompare") { c.x[0] = std::memcmp(hp(c, c.x[0]), hp(c, c.x[1]), sizeof(TextureViewData)) == 0; });
}

void register_states(FnTable& t) {
    // blend
    FN("BlendStateSetDefaults") { blend_defaults(gp<BlendStateData>(c, c.x[0])); });
    FN("BlendStateSetBlendTarget") { auto* b = gp<BlendStateData>(c, c.x[0]); b->target_overlap = uint8_t((b->target_overlap & ~7) | (c.x[1] & 7)); });
    FN("BlendStateGetBlendTarget") { c.x[0] = gp<BlendStateData>(c, c.x[0])->target_overlap & 7; });
    FN("BlendStateSetBlendFunc") { auto* b = gp<BlendStateData>(c, c.x[0]); b->src_rgb = uint8_t(c.x[1]); b->dst_rgb = uint8_t(c.x[2]); b->src_a = uint8_t(c.x[3]); b->dst_a = uint8_t(c.x[4]); });
    FN("BlendStateGetBlendFunc") { auto* b = gp<BlendStateData>(c, c.x[0]); *gp<uint32_t>(c, c.x[1]) = b->src_rgb; *gp<uint32_t>(c, c.x[2]) = b->dst_rgb; *gp<uint32_t>(c, c.x[3]) = b->src_a; *gp<uint32_t>(c, c.x[4]) = b->dst_a; });
    FN("BlendStateSetBlendEquation") { auto* b = gp<BlendStateData>(c, c.x[0]); b->eq = uint8_t((b->eq & 0xC0) | (c.x[1] & 7) | ((c.x[2] & 7) << 3)); });
    FN("BlendStateGetBlendEquation") { auto* b = gp<BlendStateData>(c, c.x[0]); *gp<uint32_t>(c, c.x[1]) = b->eq & 7; *gp<uint32_t>(c, c.x[2]) = (b->eq >> 3) & 7; });
    FN("BlendStateSetAdvancedMode") { gp<BlendStateData>(c, c.x[0])->adv_mode = uint8_t(c.x[1]); });
    FN("BlendStateGetAdvancedMode") { c.x[0] = gp<BlendStateData>(c, c.x[0])->adv_mode; });
    FN("BlendStateSetAdvancedOverlap") { auto* b = gp<BlendStateData>(c, c.x[0]); b->target_overlap = uint8_t((b->target_overlap & 7) | ((c.x[1] & 3) << 3)); });
    FN("BlendStateGetAdvancedOverlap") { c.x[0] = (gp<BlendStateData>(c, c.x[0])->target_overlap >> 3) & 3; });
    FN("BlendStateSetAdvancedPremultipliedSrc") { auto* b = gp<BlendStateData>(c, c.x[0]); b->eq = uint8_t((b->eq & ~0x40) | ((c.x[1] & 1) << 6)); });
    FN("BlendStateGetAdvancedPremultipliedSrc") { c.x[0] = (gp<BlendStateData>(c, c.x[0])->eq >> 6) & 1; });
    FN("BlendStateSetAdvancedNormalizedDst") { auto* b = gp<BlendStateData>(c, c.x[0]); b->eq = uint8_t((b->eq & ~0x80) | ((c.x[1] & 1) << 7)); });
    FN("BlendStateGetAdvancedNormalizedDst") { c.x[0] = (gp<BlendStateData>(c, c.x[0])->eq >> 7) & 1; });
    // color
    FN("ColorStateSetDefaults") { *gp<ColorStateData>(c, c.x[0]) = {0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS, 0}; });
    FN("ColorStateSetBlendEnable") { auto* s = gp<ColorStateData>(c, c.x[0]); int i = I(c, 1) & 7; s->blend_enable = uint8_t((s->blend_enable & ~(1 << i)) | ((c.x[2] & 1) << i)); });
    FN("ColorStateGetBlendEnable") { c.x[0] = (gp<ColorStateData>(c, c.x[0])->blend_enable >> (I(c, 1) & 7)) & 1; });
    FN("ColorStateSetLogicOp") { gp<ColorStateData>(c, c.x[0])->logic_op = uint8_t(c.x[1]); });
    FN("ColorStateGetLogicOp") { c.x[0] = gp<ColorStateData>(c, c.x[0])->logic_op; });
    FN("ColorStateSetAlphaTest") { gp<ColorStateData>(c, c.x[0])->alpha_func = uint8_t(c.x[1]); });
    FN("ColorStateGetAlphaTest") { c.x[0] = gp<ColorStateData>(c, c.x[0])->alpha_func; });
    // channel mask
    FN("ChannelMaskStateSetDefaults") { gp<ChannelMaskData>(c, c.x[0])->mask = 0xFFFFFFFFu; });
    FN("ChannelMaskStateSetChannelMask") {
        auto* s = gp<ChannelMaskData>(c, c.x[0]); int i = I(c, 1) & 7;
        uint32_t m = uint32_t((c.x[2] & 1) | ((c.x[3] & 1) << 1) | ((c.x[4] & 1) << 2) | ((c.x[5] & 1) << 3));
        s->mask = (s->mask & ~(0xFu << (4 * i))) | (m << (4 * i)); });
    FN("ChannelMaskStateGetChannelMask") {
        uint32_t m = (gp<ChannelMaskData>(c, c.x[0])->mask >> (4 * (I(c, 1) & 7))) & 0xF;
        for (int k = 0; k < 4; k++) *hp(c, c.x[2 + k]) = uint8_t((m >> k) & 1); });
    // depth/stencil: flags 1 depth test, 2 depth write, 4 stencil test; face a = func | fail << 4, b = dfail | dpass << 4
    FN("DepthStencilStateSetDefaults") { *gp<DepthStencilData>(c, c.x[0]) = {2, NVN_DEPTH_FUNC_LESS, 0, 0, 0, 0, {0, 0}}; auto* d = gp<DepthStencilData>(c, c.x[0]);
        d->front_a = d->back_a = uint8_t(NVN_STENCIL_FUNC_ALWAYS | (NVN_STENCIL_OP_KEEP << 4)); d->front_b = d->back_b = uint8_t(NVN_STENCIL_OP_KEEP | (NVN_STENCIL_OP_KEEP << 4)); });
    FN("DepthStencilStateSetDepthTestEnable") { auto* d = gp<DepthStencilData>(c, c.x[0]); d->flags = uint8_t((d->flags & ~1) | (c.x[1] & 1)); });
    FN("DepthStencilStateGetDepthTestEnable") { c.x[0] = gp<DepthStencilData>(c, c.x[0])->flags & 1; });
    FN("DepthStencilStateSetDepthWriteEnable") { auto* d = gp<DepthStencilData>(c, c.x[0]); d->flags = uint8_t((d->flags & ~2) | ((c.x[1] & 1) << 1)); });
    FN("DepthStencilStateGetDepthWriteEnable") { c.x[0] = (gp<DepthStencilData>(c, c.x[0])->flags >> 1) & 1; });
    FN("DepthStencilStateSetStencilTestEnable") { auto* d = gp<DepthStencilData>(c, c.x[0]); d->flags = uint8_t((d->flags & ~4) | ((c.x[1] & 1) << 2)); });
    FN("DepthStencilStateGetStencilTestEnable") { c.x[0] = (gp<DepthStencilData>(c, c.x[0])->flags >> 2) & 1; });
    FN("DepthStencilStateSetDepthFunc") { gp<DepthStencilData>(c, c.x[0])->depth_func = uint8_t(c.x[1]); });
    FN("DepthStencilStateGetDepthFunc") { c.x[0] = gp<DepthStencilData>(c, c.x[0])->depth_func; });
    FN("DepthStencilStateSetStencilFunc") {
        auto* d = gp<DepthStencilData>(c, c.x[0]); uint32_t f = U(c, 1), fn = U(c, 2) & 15;
        if (f & NVN_FACE_FRONT) d->front_a = uint8_t((d->front_a & 0xF0) | fn);
        if (f & NVN_FACE_BACK) d->back_a = uint8_t((d->back_a & 0xF0) | fn); });
    FN("DepthStencilStateGetStencilFunc") { auto* d = gp<DepthStencilData>(c, c.x[0]); c.x[0] = ((U(c, 1) == NVN_FACE_BACK) ? d->back_a : d->front_a) & 15; });
    FN("DepthStencilStateSetStencilOp") {
        auto* d = gp<DepthStencilData>(c, c.x[0]); uint32_t f = U(c, 1);
        uint8_t fail = uint8_t(c.x[2] & 15), dfail = uint8_t(c.x[3] & 15), dpass = uint8_t(c.x[4] & 15);
        if (f & NVN_FACE_FRONT) { d->front_a = uint8_t((d->front_a & 15) | (fail << 4)); d->front_b = uint8_t(dfail | (dpass << 4)); }
        if (f & NVN_FACE_BACK) { d->back_a = uint8_t((d->back_a & 15) | (fail << 4)); d->back_b = uint8_t(dfail | (dpass << 4)); } });
    FN("DepthStencilStateGetStencilOp") {
        auto* d = gp<DepthStencilData>(c, c.x[0]); bool back = U(c, 1) == NVN_FACE_BACK;
        uint8_t a = back ? d->back_a : d->front_a, b = back ? d->back_b : d->front_b;
        *gp<uint32_t>(c, c.x[2]) = a >> 4; *gp<uint32_t>(c, c.x[3]) = b & 15; *gp<uint32_t>(c, c.x[4]) = b >> 4; });
    // polygon
    FN("PolygonStateSetDefaults") { *gp<PolygonData>(c, c.x[0]) = {NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0}; });
    SETI("PolygonStateSetCullFace", PolygonData, cull); GETI("PolygonStateGetCullFace", PolygonData, cull);
    SETI("PolygonStateSetFrontFace", PolygonData, front_face); GETI("PolygonStateGetFrontFace", PolygonData, front_face);
    SETI("PolygonStateSetPolygonMode", PolygonData, mode); GETI("PolygonStateGetPolygonMode", PolygonData, mode);
    SETI("PolygonStateSetPolygonOffsetEnables", PolygonData, offset_enables); GETI("PolygonStateGetPolygonOffsetEnables", PolygonData, offset_enables);
    // vertex attrib / stream
    FN("VertexAttribStateSetDefaults") { *gp<VertexAttribData>(c, c.x[0]) = {}; });
    FN("VertexAttribStateSetFormat") { auto* a = gp<VertexAttribData>(c, c.x[0]); a->format = uint8_t(c.x[1]); a->offset = uint16_t(c.x[2]); });
    FN("VertexAttribStateGetFormat") { auto* a = gp<VertexAttribData>(c, c.x[0]); *gp<uint32_t>(c, c.x[1]) = a->format; *gp<int64_t>(c, c.x[2]) = a->offset; });
    SETI("VertexAttribStateSetStreamIndex", VertexAttribData, stream); GETI("VertexAttribStateGetStreamIndex", VertexAttribData, stream);
    FN("VertexStreamStateSetDefaults") { *gp<VertexStreamData>(c, c.x[0]) = {}; });
    SETI("VertexStreamStateSetStride", VertexStreamData, stride); GETI("VertexStreamStateGetStride", VertexStreamData, stride);
    SETI("VertexStreamStateSetDivisor", VertexStreamData, divisor); GETI("VertexStreamStateGetDivisor", VertexStreamData, divisor);
    // multisample
    FN("MultisampleStateSetDefaults") { zero<MultisampleData>(c, c.x[0]); });
    auto flag = [](Ctx& c, uint8_t bit) { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~bit) | (c.x[1] & 1 ? bit : 0)); };
    (void)flag;
    FN("MultisampleStateSetMultisampleEnable") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~1) | (c.x[1] & 1)); });
    FN("MultisampleStateGetMultisampleEnable") { c.x[0] = gp<MultisampleData>(c, c.x[0])->flags & 1; });
    FN("MultisampleStateSetAlphaToCoverageEnable") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~2) | ((c.x[1] & 1) << 1)); });
    FN("MultisampleStateGetAlphaToCoverageEnable") { c.x[0] = (gp<MultisampleData>(c, c.x[0])->flags >> 1) & 1; });
    FN("MultisampleStateSetAlphaToCoverageDither") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~4) | ((c.x[1] & 1) << 2)); });
    FN("MultisampleStateGetAlphaToCoverageDither") { c.x[0] = (gp<MultisampleData>(c, c.x[0])->flags >> 2) & 1; });
    FN("MultisampleStateSetCoverageToColorEnable") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~8) | ((c.x[1] & 1) << 3)); });
    FN("MultisampleStateGetCoverageToColorEnable") { c.x[0] = (gp<MultisampleData>(c, c.x[0])->flags >> 3) & 1; });
    FN("MultisampleStateSetSampleLocationsEnable") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~16) | ((c.x[1] & 1) << 4)); });
    FN("MultisampleStateGetSampleLocationsEnable") { c.x[0] = (gp<MultisampleData>(c, c.x[0])->flags >> 4) & 1; });
    FN("MultisampleStateSetSampleLocationsGridEnable") { auto* m = gp<MultisampleData>(c, c.x[0]); m->flags = uint8_t((m->flags & ~32) | ((c.x[1] & 1) << 5)); });
    FN("MultisampleStateGetSampleLocationsGridEnable") { c.x[0] = (gp<MultisampleData>(c, c.x[0])->flags >> 5) & 1; });
    SETI("MultisampleStateSetSamples", MultisampleData, samples); GETI("MultisampleStateGetSamples", MultisampleData, samples);
    SETI("MultisampleStateSetRasterSamples", MultisampleData, raster_samples); GETI("MultisampleStateGetRasterSamples", MultisampleData, raster_samples);
    SETI("MultisampleStateSetCoverageModulationMode", MultisampleData, cov_mod); GETI("MultisampleStateGetCoverageModulationMode", MultisampleData, cov_mod);
    SETI("MultisampleStateSetCoverageToColorOutput", MultisampleData, cov_color_output); GETI("MultisampleStateGetCoverageToColorOutput", MultisampleData, cov_color_output);
    FN("MultisampleStateGetSampleLocationsGrid") { auto* m = gp<MultisampleData>(c, c.x[0]); *gp<int32_t>(c, c.x[1]) = m->grid_w; *gp<int32_t>(c, c.x[2]) = m->grid_h; });
}

} // namespace

void register_state_fns(FnTable& t) { register_builders(t); register_views(t); register_states(t); }

ViewDesc read_view(Ctx& c, uint64_t addr) {
    ViewDesc v;
    if (!addr) return v;
    const auto* d = gp<TextureViewData>(c, addr);
    v.set_mask = d->set_mask; v.level_min = d->level_min; v.level_count = d->level_count; v.layer_min = d->layer_min; v.layer_count = d->layer_count;
    v.format = d->format; v.target = d->target; v.ds_mode = d->ds_mode; std::memcpy(v.swizzle, d->swizzle, 4);
    return v;
}

} // namespace nxrt::nvn
