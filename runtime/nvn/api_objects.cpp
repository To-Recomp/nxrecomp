// Device, queue, window, memory pools, buffers, textures, samplers, pools, programs, syncs and events.
#include <chrono>
#include <cstring>
#include <cstdio>
#include "gpu.hpp"
#include "nvn_state.hpp"

namespace nxrt::nvn {
namespace {

#define FN(NAME) t.add("nvn" NAME, +[](Ctx& c)

// NVNdeviceInfo values of a Tegra X1 running NVN 55.15 (measured on hardware; see docs/NVN.md).
const int kDeviceInfo[] = {55,15,14,65536,256,8,16,4,16,32,16,4,4,4,16,32,32,256,256,4,8,512,256,2,256,4096,131072,16,1536,1024,64,1536,65535,65535,65535,8,1048576,4096,16,4096,1,1,1,262144,15,2048,1,1,14,5,1,8,8,4,32,128,32,128,65536,1,4,16384,134217728,2048,16384,16384,1,1,1,1,5,1,1,1,1,1,1,16,1024,32,4096,65536,65536,256,16384,262144,4096,1,4,2,0,4096,16384,4096,128,32,65535,1,32,256,16,65535,65535,256,16383};

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// Guest-side layout after the Handle (8 bytes) of the objects that expose their storage: {pool pointer, offset, size/extra}.
struct StorageRef { Handle h; uint64_t pool; int64_t offset; uint64_t extra; uint64_t va; };

StorageRef* buffer_at(Ctx& c, uint64_t addr, const char* what) {
    if (!addr) nvn_fatal(c, "%s: null NVN object pointer", what);
    auto* r = gp<StorageRef>(c, addr);
    if (r->h.tag != kTagBase + T_Buffer) nvn_fatal(c, "%s: object at 0x%" PRIx64 " is not an initialized NVN buffer", what, addr);
    return r;
}

Gpu& gpu_of(Ctx& c) {
    Nvn& n = nvn_of(c);
    if (!n.gpu) nvn_fatal(c, "NVN call before nvnDeviceInitialize");
    return *n.gpu;
}
// Counts the time a guest thread spends blocked in an NVN call as "blocked" in the --profile report.
struct GuestBlock {
    Profiler* p; std::chrono::steady_clock::time_point t;
    explicit GuestBlock(Gpu& g) : p(g.profiler()) { if (p) t = std::chrono::steady_clock::now(); }
    ~GuestBlock() { if (p) p->guest_blocked(std::chrono::steady_clock::now() - t); }
};

TexDesc desc_of(const TextureBuilderData& b) {
    TexDesc d;
    d.target = b.target; d.format = b.format; d.flags = b.flags; d.width = b.width; d.height = b.height; d.depth = b.depth; d.levels = b.levels;
    d.samples = b.samples; std::memcpy(d.swizzle, b.swizzle, 4); d.ds_mode = b.ds_mode; d.stride = b.stride;
    return d;
}
SamplerDesc desc_of(const SamplerBuilderData& b) {
    SamplerDesc d;
    d.min_filter = b.min_filter; d.mag_filter = b.mag_filter; for (int i = 0; i < 3; i++) d.wrap[i] = b.wrap[i];
    d.lod_min = b.lod_min; d.lod_max = b.lod_max; d.lod_bias = b.lod_bias; d.lod_snap = b.lod_snap; d.max_aniso = b.max_aniso;
    d.compare_mode = b.compare_mode; d.compare_func = b.compare_func; d.reduction = b.reduction; std::memcpy(d.border, b.border, 16);
    return d;
}

void texels(Ctx& c, bool write, bool strided) {
    auto o = obj_at<TextureObj>(c, c.x[0], T_Texture, write ? "nvnTextureWriteTexels" : "nvnTextureReadTexels");
    if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] Texture%sTexels\n", write ? "Write" : "Read");
    ViewDesc v = read_view(c, c.x[1]);
    CopyRegion r = *gp<CopyRegion>(c, c.x[2]);
    if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn]   region {%d %d %d %d %d %d} view set_mask 0x%x\n", r.x, r.y, r.z, r.w, r.h, r.d, unsigned(v.set_mask));
    uint64_t data = c.x[3], rs = strided ? c.x[4] : 0, is = strided ? c.x[5] : 0;
    Gpu& g = gpu_of(c); uint8_t* mem = c.mem;
    g.post([&g, o, v, r, data, rs, is, write, mem] { if (write) g.write_texels(*o, v, r, mem + data, rs, is); else g.read_texels(*o, v, r, mem + data, rs, is); });
    g.finish();
}

void register_device(FnTable& t) {
    FN("DeviceInitialize") {
        Nvn& n = nvn_of(c);
        auto* b = gp<DeviceBuilderData>(c, c.x[1]);
        auto d = std::make_shared<DeviceObj>(); d->flags = b->flags;
        if (n.gpu) nvn_fatal(c, "nvnDeviceInitialize: a second device is not supported");
        n.device = make_obj(c, c.x[0], T_Device, d);
        n.gpu = std::make_unique<Gpu>(n);
        std::string err;
        if (!n.gpu->start(err)) nvn_fatal(c, "cannot create the OpenGL 4.5 context the NVN back end needs: %s", err.c_str());
        c.x[0] = 1; });
    FN("DeviceFinalize") {
        Nvn& n = nvn_of(c);
        if (n.gpu) n.gpu->finish();
        release_obj(c, c.x[0], T_Device, "nvnDeviceFinalize"); n.device.reset(); n.gpu.reset(); });
    FN("DeviceSetDebugLabel") {});
    FN("DeviceGetInteger") {
        uint32_t w = U(c, 1); int* o = gp<int>(c, c.x[2]);
        constexpr uint32_t n = sizeof(kDeviceInfo) / sizeof(int);
        if (w >= n) { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] nvnDeviceGetInteger(0x%x): unknown item, 0\n", w); *o = 0; return; }
        *o = kDeviceInfo[w]; });
    FN("DeviceGetCurrentTimestampInNanoseconds") { c.x[0] = now_ns(); });
    FN("DeviceGetTimestampInNanoseconds") { c.x[0] = *gp<uint64_t>(c, c.x[1] + 8); });
    FN("DeviceSetIntermediateShaderCache") {});
    FN("DeviceGetTextureHandle") { c.x[0] = (uint64_t(U(c, 2)) << 20) | (U(c, 1) & 0xFFFFF); });
    FN("DeviceGetTexelFetchHandle") { c.x[0] = U(c, 1) & 0xFFFFF; });
    FN("DeviceGetImageHandle") { c.x[0] = U(c, 1) & 0xFFFFF; });
    FN("DeviceGetSeparateTextureHandle") { c.x[0] = U(c, 1) & 0xFFFFF; });
    FN("DeviceGetSeparateSamplerHandle") { c.x[0] = uint64_t(U(c, 1) & 0xFFFFF) << 20; });
    FN("DeviceInstallDebugCallback") {});
    FN("DeviceGenerateDebugDomainId") { c.x[0] = nvn_of(c).next_debug_domain++; });
    FN("DeviceSetWindowOriginMode") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] DeviceSetWindowOriginMode(%u)\n", U(c, 1)); nvn_of(c).device->window_origin = U(c, 1); });
    FN("DeviceGetWindowOriginMode") { c.x[0] = nvn_of(c).device->window_origin; });
    FN("DeviceSetDepthMode") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] DeviceSetDepthMode(%u)\n", U(c, 1)); nvn_of(c).device->depth_mode = U(c, 1); });
    FN("DeviceGetDepthMode") { c.x[0] = nvn_of(c).device->depth_mode; });
    FN("DeviceRegisterFastClearColor") { c.x[0] = 1; });
    FN("DeviceRegisterFastClearColori") { c.x[0] = 1; });
    FN("DeviceRegisterFastClearColorui") { c.x[0] = 1; });
    FN("DeviceRegisterFastClearDepth") { c.x[0] = 1; });
    FN("DeviceFinalizeCommandHandle") { Nvn& n = nvn_of(c); std::lock_guard<std::mutex> lk(n.hm); n.lists.erase(c.x[1]); });
    FN("DeviceWalkDebugDatabase") {});
    FN("DeviceIsExternalDebuggerAttached") { c.x[0] = 0; });
    FN("DeviceSetAutomaticCheckpointsByDebugGroup") {});
    FN("DeviceSetAutomaticCheckpointsEnable") {});
    FN("DeviceSetAutomaticCheckpointsMask") {});
    FN("DeviceSetAutomaticCheckpointsSamplingInterval") {});
    FN("DeviceSetCheckpointCallStacksEnable") {});
    FN("DeviceSetCheckpointMaxCallStacksDepth") {});

    // ---- queue ----
    FN("QueueInitialize") { make_obj(c, c.x[0], T_Queue, std::make_shared<QueueObj>()); c.x[0] = 1; });
    FN("QueueFinalize") { gpu_of(c).finish(); release_obj(c, c.x[0], T_Queue, "nvnQueueFinalize"); });
    FN("QueueSetDebugLabel") {});
    FN("QueueSubmitCommands") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] QueueSubmitCommands(%d lists)\n", int(c.x[1]));
        obj_at<QueueObj>(c, c.x[0], T_Queue, "nvnQueueSubmitCommands");
        Gpu& g = gpu_of(c); int n = I(c, 1);
        auto cl = std::make_shared<CmdList>(); Cmd cmd; cmd.op = Op::CallCommands;
        for (int i = 0; i < n; i++) cmd.v.push_back(*gp<uint64_t>(c, c.x[2] + 8u * uint64_t(i)));
        cl->push_back(std::move(cmd));
        g.post([&g, cl] { g.submit(cl); }); });
    FN("QueueFlush") {});
    FN("QueueFinish") { GuestBlock gb(gpu_of(c)); gpu_of(c).finish(); });
    FN("QueueFenceSync") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] QueueFenceSync(sync 0x%llx)\n", (unsigned long long)c.x[1]);
        auto s = obj_at<SyncObj>(c, c.x[1], T_Sync, "nvnQueueFenceSync"); s->reset();
        { std::lock_guard<std::mutex> lk(s->m); s->fences++; }
        Gpu& g = gpu_of(c); g.post([&g, s] { g.fence(s); }); });
    FN("QueueWaitSync") {
        auto s = obj_at<SyncObj>(c, c.x[1], T_Sync, "nvnQueueWaitSync"); Gpu& g = gpu_of(c);
        g.post([&g, s] { g.wait_sync(s); });
        c.x[0] = 1; });
    FN("QueuePresentTexture") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] QueuePresentTexture(%d)\n", int(c.x[2]));
        auto w = obj_at<WindowObj>(c, c.x[1], T_Window, "nvnQueuePresentTexture"); int idx = I(c, 2);
        if (idx < 0 || size_t(idx) >= w->tex.size()) nvn_fatal(c, "nvnQueuePresentTexture: texture index %d out of range", idx);
        Gpu& g = gpu_of(c); int interval = w->present_interval;
        if (Profiler* pr = g.profiler()) pr->guest_present(interval);
        if (int o = nvn_of(c).cfg.present_interval) interval = o;
        g.post([&g, w, idx, interval] { g.present(w, idx, interval); }); });
    FN("QueueGetError") { c.x[0] = NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR; });
    FN("QueueGetTotalCommandMemoryUsed") { c.x[0] = 0; });
    FN("QueueGetTotalControlMemoryUsed") { c.x[0] = 0; });
    FN("QueueGetTotalComputeMemoryUsed") { c.x[0] = 0; });
    FN("QueueResetMemoryUsageCounts") {});

    // ---- window ----
    FN("WindowInitialize") {
        auto* b = gp<WindowBuilderData>(c, c.x[1]);
        auto w = std::make_shared<WindowObj>();
        for (int i = 0; i < b->num_textures; i++) w->tex.push_back(obj_at<TextureObj>(c, b->textures[i], T_Texture, "nvnWindowInitialize"));
        if (w->tex.empty()) nvn_fatal(c, "nvnWindowInitialize: the builder has no textures");
        w->num_active = b->num_active > 0 ? b->num_active : int(w->tex.size()); w->present_interval = b->present_interval;
        if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] WindowInitialize: %zu textures, %d active, present interval %d\n", w->tex.size(), w->num_active, w->present_interval);
        make_obj(c, c.x[0], T_Window, w);
        *gp<uint64_t>(c, c.x[0] + 8) = b->native;
        c.x[0] = 1; });
    FN("WindowFinalize") { release_obj(c, c.x[0], T_Window, "nvnWindowFinalize"); });
    FN("WindowSetDebugLabel") {});
    FN("WindowAcquireTexture") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] WindowAcquireTexture(sync 0x%llx)\n", (unsigned long long)c.x[1]);
        auto w = obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowAcquireTexture");
        std::unique_lock<std::mutex> lk(w->m);
        auto t_wait = std::chrono::steady_clock::now();
        bool got = w->cv.wait_for(lk, std::chrono::seconds(30), [&] { return w->in_flight < w->num_active; });
        if (Profiler* pr = gpu_of(c).profiler()) pr->guest_acquire_blocked(std::chrono::steady_clock::now() - t_wait);
        if (!got) nvn_fatal(c, "nvnWindowAcquireTexture: no window texture was ever presented back (30 s)");
        int idx = w->next_acquire; w->next_acquire = (w->next_acquire + 1) % w->num_active; w->in_flight++;
        lk.unlock();
        if (c.x[1]) { auto sy = obj_at<SyncObj>(c, c.x[1], T_Sync, "nvnWindowAcquireTexture"); { std::lock_guard<std::mutex> l2(sy->m); sy->fences++; } sy->signal(); }
        *gp<int32_t>(c, c.x[2]) = idx; c.x[0] = NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS; });
    FN("WindowGetNativeWindow") { c.x[0] = *gp<uint64_t>(c, c.x[0] + 8); });
    FN("WindowGetPresentInterval") { c.x[0] = uint64_t(obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowGetPresentInterval")->present_interval); });
    FN("WindowSetPresentInterval") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] WindowSetPresentInterval(%d)\n", I(c, 1));
        obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowSetPresentInterval")->present_interval = I(c, 1); });
    FN("WindowSetNumActiveTextures") {
        auto w = obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowSetNumActiveTextures"); int n = I(c, 1);
        if (n < 1 || size_t(n) > w->tex.size()) nvn_fatal(c, "nvnWindowSetNumActiveTextures(%d) with %zu textures", n, w->tex.size());
        std::lock_guard<std::mutex> lk(w->m); w->num_active = n; w->next_acquire %= n; });
    FN("WindowGetNumActiveTextures") { c.x[0] = uint64_t(obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowGetNumActiveTextures")->num_active); });
    FN("WindowGetNumTextures") { c.x[0] = obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowGetNumTextures")->tex.size(); });
    FN("WindowSetCrop") { auto w = obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowSetCrop"); for (int i = 0; i < 4; i++) w->crop[i] = I(c, 1 + i); });
    FN("WindowGetCrop") { auto w = obj_at<WindowObj>(c, c.x[0], T_Window, "nvnWindowGetCrop"); for (int i = 0; i < 4; i++) gp<int32_t>(c, c.x[1])[i] = w->crop[i]; });
}

void register_resources(FnTable& t) {
    // ---- memory pool ----
    FN("MemoryPoolInitialize") {
        auto* b = gp<MemoryPoolBuilderData>(c, c.x[1]);
        auto p = std::make_shared<MemPool>(); p->addr = b->memory; p->size = b->size; p->flags = b->flags;
        if (b->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_PHYSICAL)) nvn_fatal(c, "nvnMemoryPoolInitialize: virtual/physical memory pools (flags 0x%x) are not implemented", b->flags);
        if (!p->addr || (p->addr & 0xFFF)) nvn_fatal(c, "nvnMemoryPoolInitialize: storage 0x%llx is null or not 4 KiB aligned", (unsigned long long)p->addr);
        make_obj(c, c.x[0], T_MemoryPool, p); c.x[0] = 1; });
    FN("MemoryPoolFinalize") { release_obj(c, c.x[0], T_MemoryPool, "nvnMemoryPoolFinalize"); });
    FN("MemoryPoolSetDebugLabel") {});
    FN("MemoryPoolMap") { c.x[0] = obj_at<MemPool>(c, c.x[0], T_MemoryPool, "nvnMemoryPoolMap")->addr; });
    FN("MemoryPoolFlushMappedRange") {});
    FN("MemoryPoolInvalidateMappedRange") {});
    FN("MemoryPoolGetBufferAddress") { c.x[0] = obj_at<MemPool>(c, c.x[0], T_MemoryPool, "nvnMemoryPoolGetBufferAddress")->addr; });
    FN("MemoryPoolGetSize") { c.x[0] = obj_at<MemPool>(c, c.x[0], T_MemoryPool, "nvnMemoryPoolGetSize")->size; });
    FN("MemoryPoolGetFlags") { c.x[0] = obj_at<MemPool>(c, c.x[0], T_MemoryPool, "nvnMemoryPoolGetFlags")->flags; });
    // ---- buffer ----
    // A buffer is only a range of its pool and the guest struct holds all of it, so it has no entry in the object registry: a title makes thousands of
    // them per frame and rarely finalizes them, which filled the host memory when each one was a registered object.
    FN("BufferInitialize") {
        auto* b = gp<BufferBuilderData>(c, c.x[1]);
        auto pool = obj_at<MemPool>(c, b->pool, T_MemoryPool, "nvnBufferInitialize");
        if (uint64_t(b->offset) + b->size > pool->size) nvn_fatal(c, "nvnBufferInitialize: buffer [0x%llx,+0x%llx) exceeds its pool of 0x%llx bytes", (unsigned long long)b->offset, (unsigned long long)b->size, (unsigned long long)pool->size);
        auto* r = gp<StorageRef>(c, c.x[0]);
        r->h = {0, kTagBase + T_Buffer}; r->pool = b->pool; r->offset = b->offset; r->extra = b->size; r->va = pool->addr + uint64_t(b->offset);
        c.x[0] = 1; });
    FN("BufferFinalize") { buffer_at(c, c.x[0], "nvnBufferFinalize"); gp<Handle>(c, c.x[0])->tag = 0; });
    FN("BufferSetDebugLabel") {});
    FN("BufferMap") { c.x[0] = buffer_at(c, c.x[0], "nvnBufferMap")->va; });
    FN("BufferGetAddress") { c.x[0] = buffer_at(c, c.x[0], "nvnBufferGetAddress")->va; });
    FN("BufferFlushMappedRange") {});
    FN("BufferInvalidateMappedRange") {});
    FN("BufferGetMemoryPool") { c.x[0] = buffer_at(c, c.x[0], "nvnBufferGetMemoryPool")->pool; });
    FN("BufferGetMemoryOffset") { c.x[0] = uint64_t(buffer_at(c, c.x[0], "nvnBufferGetMemoryOffset")->offset); });
    FN("BufferGetSize") { c.x[0] = buffer_at(c, c.x[0], "nvnBufferGetSize")->extra; });
    FN("BufferGetDebugID") { c.x[0] = buffer_at(c, c.x[0], "nvnBufferGetDebugID")->va; });
    // ---- event ----
    FN("EventInitialize") {
        auto* b = gp<EventBuilderData>(c, c.x[1]);
        auto e = std::make_shared<EventObj>(); e->pool = obj_at<MemPool>(c, b->pool, T_MemoryPool, "nvnEventInitialize"); e->offset = b->offset;
        make_obj(c, c.x[0], T_Event, e);
        auto* r = gp<StorageRef>(c, c.x[0]); r->pool = b->pool; r->offset = b->offset; c.x[0] = 1; });
    FN("EventFinalize") { release_obj(c, c.x[0], T_Event, "nvnEventFinalize"); });
    FN("EventGetValue") { auto e = obj_at<EventObj>(c, c.x[0], T_Event, "nvnEventGetValue"); c.x[0] = *gp<uint32_t>(c, e->va()); });
    FN("EventSignal") {
        auto e = obj_at<EventObj>(c, c.x[0], T_Event, "nvnEventSignal"); uint32_t* p = gp<uint32_t>(c, e->va());
        if (U(c, 1) == NVN_EVENT_SIGNAL_MODE_ADD) *p += U(c, 2); else *p = U(c, 2); });
    FN("EventGetMemoryPool") { obj_at<EventObj>(c, c.x[0], T_Event, "nvnEventGetMemoryPool"); c.x[0] = gp<StorageRef>(c, c.x[0])->pool; });
    FN("EventGetMemoryOffset") { obj_at<EventObj>(c, c.x[0], T_Event, "nvnEventGetMemoryOffset"); c.x[0] = uint64_t(gp<StorageRef>(c, c.x[0])->offset); });
    // ---- sync ----
    FN("SyncInitialize") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] SyncInitialize(0x%llx)\n", (unsigned long long)c.x[0]); auto sy = std::make_shared<SyncObj>(); sy->signaled = true;       // like a fence on an idle syncpoint: waiting on a fresh sync returns at once
        make_obj(c, c.x[0], T_Sync, sy); c.x[0] = 1; });
    FN("SyncFinalize") { release_obj(c, c.x[0], T_Sync, "nvnSyncFinalize"); });
    FN("SyncSetDebugLabel") {});
    FN("SyncWait") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] SyncWait(0x%llx, %lld)\n", (unsigned long long)c.x[0], (long long)c.x[1]);
        auto s = obj_at<SyncObj>(c, c.x[0], T_Sync, "nvnSyncWait"); uint64_t ns = c.x[1];
        GuestBlock gb(gpu_of(c));
        std::unique_lock<std::mutex> lk(s->m);
        if (s->signaled) { c.x[0] = NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED; return; }
        bool ok;
        if (ns == ~0ull) {
            ok = s->cv.wait_for(lk, std::chrono::seconds(20), [&] { return s->signaled; });
            if (!ok) gpu_of(c).dump_recent();
            if (!ok) nvn_fatal(c, "nvnSyncWait(0x%llx, infinite): not signaled after 20 s; fences requested on this sync: %u (0 = it was never passed to nvnQueueFenceSync / nvnWindowAcquireTexture)", (unsigned long long)c.x[0], s->fences);
        }
        else ok = s->cv.wait_for(lk, std::chrono::nanoseconds(ns), [&] { return s->signaled; });
        c.x[0] = ok ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED : NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED; });
}

void register_textures(FnTable& t) {
    FN("TextureBuilderGetStorageSize") { c.x[0] = compute_layout(desc_of(*gp<TextureBuilderData>(c, c.x[0]))).total; });
    FN("TextureBuilderGetStorageAlignment") { c.x[0] = compute_layout(desc_of(*gp<TextureBuilderData>(c, c.x[0]))).alignment; });
    FN("TextureBuilderGetStorageClass") { c.x[0] = 0; });
    FN("TextureBuilderGetRawStorageClass") { c.x[0] = 0; });
    FN("TextureBuilderGetZCullStorageSize") { c.x[0] = 0; });
    FN("TextureBuilderGetSparseTileLayout") { nvn_fatal(c, "sparse textures are not implemented"); });
    FN("TextureInitialize") {
        auto* b = gp<TextureBuilderData>(c, c.x[1]);
        auto o = std::make_shared<TextureObj>();
        o->d = desc_of(*b); if (o->d.levels < 1) o->d.levels = 1;
        // Unity creates its sampled 2D textures as 3D textures of depth 1 and samples them with 2D instructions (hardware reads layer 0). GL requires the sampler type to match
        // the texture target, so a 3D texture of depth 1 is a 2D texture here (same block-linear layout).
        if (o->d.target == NVN_TEXTURE_TARGET_3D && o->d.depth <= 1) o->d.target = NVN_TEXTURE_TARGET_2D;
        o->layout = compute_layout(o->d); o->id = nvn_of(c).next_obj_id++;
        if (b->pool) { o->pool = obj_at<MemPool>(c, b->pool, T_MemoryPool, "nvnTextureInitialize"); o->offset = b->offset; }
        o->packaged = b->packaged; std::memcpy(o->packaged_layout, b->packaged_layout, 8);
        if (b->gl_name) nvn_fatal(c, "nvnTextureBuilderSetGLTextureName (GL interop) is not implemented");
        if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] TextureInitialize %ux%ux%d fmt 0x%x target %u levels %d flags 0x%x packaged %d size %llu storage 0x%llx\n", o->d.width, o->d.height, o->d.depth, o->d.format, o->d.target, o->d.levels, o->d.flags, int(o->packaged), (unsigned long long)o->layout.total, (unsigned long long)o->va());
        make_obj(c, c.x[0], T_Texture, o);
        auto* r = gp<StorageRef>(c, c.x[0]); r->pool = b->pool; r->offset = b->offset; r->extra = o->layout.total; c.x[0] = 1; });
    FN("TextureFinalize") { release_obj(c, c.x[0], T_Texture, "nvnTextureFinalize"); });
    FN("TextureSetDebugLabel") {});
    FN("TextureGetWidth") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetWidth")->d.width); });
    FN("TextureGetHeight") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetHeight")->d.height); });
    FN("TextureGetDepth") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetDepth")->d.depth); });
    FN("TextureGetLevels") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetLevels")->d.levels); });
    FN("TextureGetFormat") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetFormat")->d.format; });
    FN("TextureGetTarget") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetTarget")->d.target; });
    FN("TextureGetFlags") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetFlags")->d.flags; });
    FN("TextureGetSamples") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetSamples")->d.samples); });
    FN("TextureGetDepthStencilMode") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetDepthStencilMode")->d.ds_mode; });
    FN("TextureGetStride") { c.x[0] = uint64_t(obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetStride")->d.stride); });
    FN("TextureGetStorageSize") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetStorageSize")->layout.total; });
    FN("TextureGetStorageClass") { c.x[0] = 0; });
    FN("TextureGetRawStorageClass") { c.x[0] = 0; });
    FN("TextureGetZCullStorageSize") { c.x[0] = 0; });
    FN("TextureGetSparseTileLayout") { nvn_fatal(c, "sparse textures are not implemented"); });
    FN("TextureGetSwizzle") { auto o = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetSwizzle"); for (int i = 0; i < 4; i++) *gp<uint32_t>(c, c.x[1 + i]) = o->d.swizzle[i]; });
    FN("TextureGetTextureAddress") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetTextureAddress")->va(); });
    FN("TextureGetMemoryPool") { obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetMemoryPool"); c.x[0] = gp<StorageRef>(c, c.x[0])->pool; });
    FN("TextureGetMemoryOffset") { obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetMemoryOffset"); c.x[0] = uint64_t(gp<StorageRef>(c, c.x[0])->offset); });
    FN("TextureGetDebugID") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetDebugID")->id; });
    FN("TextureCompare") { c.x[0] = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureCompare")->id == obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnTextureCompare")->id; });
    FN("TextureGetViewOffset") {
        auto o = obj_at<TextureObj>(c, c.x[0], T_Texture, "nvnTextureGetViewOffset"); ViewDesc v = read_view(c, c.x[1]);
        uint64_t off = 0;
        if ((v.set_mask & 1) && size_t(v.level_min) < o->layout.levels.size()) off += o->layout.levels[size_t(v.level_min)].offset;
        if (v.set_mask & 2) off += uint64_t(v.layer_min) * o->layout.layer_stride;
        c.x[0] = off; });
    FN("TextureWriteTexels") { texels(c, true, false); });
    FN("TextureWriteTexelsStrided") { texels(c, true, true); });
    FN("TextureReadTexels") { texels(c, false, false); });
    FN("TextureReadTexelsStrided") { texels(c, false, true); });
    FN("TextureFlushTexels") {});
    FN("TextureInvalidateTexels") {});
    // ---- sampler ----
    FN("SamplerInitialize") {
        auto s = std::make_shared<SamplerObj>(); s->d = desc_of(*gp<SamplerBuilderData>(c, c.x[1]));
        make_obj(c, c.x[0], T_Sampler, s); c.x[0] = 1; });
    FN("SamplerFinalize") { release_obj(c, c.x[0], T_Sampler, "nvnSamplerFinalize"); });
    FN("SamplerSetDebugLabel") {});
    FN("SamplerGetMinMagFilter") { auto s = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetMinMagFilter"); *gp<uint32_t>(c, c.x[1]) = s->d.min_filter; *gp<uint32_t>(c, c.x[2]) = s->d.mag_filter; });
    FN("SamplerGetWrapMode") { auto s = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetWrapMode"); for (int i = 0; i < 3; i++) *gp<uint32_t>(c, c.x[1 + i]) = s->d.wrap[i]; });
    FN("SamplerGetLodClamp") { auto s = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetLodClamp"); *gp<float>(c, c.x[1]) = s->d.lod_min; *gp<float>(c, c.x[2]) = s->d.lod_max; });
    FN("SamplerGetLodBias") { retf(c, obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetLodBias")->d.lod_bias); });
    FN("SamplerGetCompare") { auto s = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetCompare"); *gp<uint32_t>(c, c.x[1]) = s->d.compare_mode; *gp<uint32_t>(c, c.x[2]) = s->d.compare_func; });
    FN("SamplerGetBorderColor") { std::memcpy(hp(c, c.x[1]), obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetBorderColor")->d.border, 16); });
    FN("SamplerGetBorderColori") { std::memcpy(hp(c, c.x[1]), obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetBorderColori")->d.border, 16); });
    FN("SamplerGetBorderColorui") { std::memcpy(hp(c, c.x[1]), obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetBorderColorui")->d.border, 16); });
    FN("SamplerGetMaxAnisotropy") { retf(c, obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetMaxAnisotropy")->d.max_aniso); });
    FN("SamplerGetReductionFilter") { c.x[0] = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerGetReductionFilter")->d.reduction; });
    FN("SamplerCompare") { c.x[0] = obj_at<SamplerObj>(c, c.x[0], T_Sampler, "nvnSamplerCompare")->d == obj_at<SamplerObj>(c, c.x[1], T_Sampler, "nvnSamplerCompare")->d; });
    FN("SamplerGetDebugID") { c.x[0] = gp<Handle>(c, c.x[0])->id; });
    // ---- texture / sampler pools: guest layout {handle, memory pool pointer, offset, size} ----
    FN("TexturePoolInitialize") {
        auto p = std::make_shared<TexPool>(); p->pool = obj_at<MemPool>(c, c.x[1], T_MemoryPool, "nvnTexturePoolInitialize"); p->offset = int64_t(c.x[2]); p->size = I(c, 3);
        p->tex.resize(size_t(p->size)); p->views.resize(size_t(p->size));
        make_obj(c, c.x[0], T_TexturePool, p);
        auto* r = gp<StorageRef>(c, c.x[0]); r->pool = c.x[1]; r->offset = int64_t(c.x[2]); r->extra = uint64_t(p->size); c.x[0] = 1; });
    FN("TexturePoolFinalize") { release_obj(c, c.x[0], T_TexturePool, "nvnTexturePoolFinalize"); });
    FN("TexturePoolSetDebugLabel") {});
    FN("TexturePoolRegisterTexture") {
        auto p = obj_at<TexPool>(c, c.x[0], T_TexturePool, "nvnTexturePoolRegisterTexture"); int id = I(c, 1);
        auto tx = obj_at<TextureObj>(c, c.x[2], T_Texture, "nvnTexturePoolRegisterTexture"); ViewDesc v = read_view(c, c.x[3]);
        if (id < 0 || id >= p->size) nvn_fatal(c, "nvnTexturePoolRegisterTexture: descriptor %d outside the pool of %d", id, p->size);
        std::lock_guard<std::mutex> lk(p->m); p->tex[size_t(id)] = tx; p->views[size_t(id)] = v; });
    FN("TexturePoolRegisterImage") {
        auto p = obj_at<TexPool>(c, c.x[0], T_TexturePool, "nvnTexturePoolRegisterImage"); int id = I(c, 1);
        auto tx = obj_at<TextureObj>(c, c.x[2], T_Texture, "nvnTexturePoolRegisterImage"); ViewDesc v = read_view(c, c.x[3]);
        if (id < 0 || id >= p->size) nvn_fatal(c, "nvnTexturePoolRegisterImage: descriptor %d outside the pool of %d", id, p->size);
        std::lock_guard<std::mutex> lk(p->m); p->tex[size_t(id)] = tx; p->views[size_t(id)] = v; });
    FN("TexturePoolGetMemoryPool") { obj_at<TexPool>(c, c.x[0], T_TexturePool, "nvnTexturePoolGetMemoryPool"); c.x[0] = gp<StorageRef>(c, c.x[0])->pool; });
    FN("TexturePoolGetMemoryOffset") { obj_at<TexPool>(c, c.x[0], T_TexturePool, "nvnTexturePoolGetMemoryOffset"); c.x[0] = uint64_t(gp<StorageRef>(c, c.x[0])->offset); });
    FN("TexturePoolGetSize") { c.x[0] = uint64_t(obj_at<TexPool>(c, c.x[0], T_TexturePool, "nvnTexturePoolGetSize")->size); });
    FN("SamplerPoolInitialize") {
        auto p = std::make_shared<SamplerPoolObj>(); p->pool = obj_at<MemPool>(c, c.x[1], T_MemoryPool, "nvnSamplerPoolInitialize"); p->offset = int64_t(c.x[2]); p->size = I(c, 3);
        p->samp.resize(size_t(p->size)); p->valid.assign(size_t(p->size), false);
        make_obj(c, c.x[0], T_SamplerPool, p);
        auto* r = gp<StorageRef>(c, c.x[0]); r->pool = c.x[1]; r->offset = int64_t(c.x[2]); r->extra = uint64_t(p->size); c.x[0] = 1; });
    FN("SamplerPoolFinalize") { release_obj(c, c.x[0], T_SamplerPool, "nvnSamplerPoolFinalize"); });
    FN("SamplerPoolSetDebugLabel") {});
    FN("SamplerPoolRegisterSampler") {
        auto p = obj_at<SamplerPoolObj>(c, c.x[0], T_SamplerPool, "nvnSamplerPoolRegisterSampler"); int id = I(c, 1);
        auto s = obj_at<SamplerObj>(c, c.x[2], T_Sampler, "nvnSamplerPoolRegisterSampler");
        if (id < 0 || id >= p->size) nvn_fatal(c, "nvnSamplerPoolRegisterSampler: descriptor %d outside the pool of %d", id, p->size);
        std::lock_guard<std::mutex> lk(p->m); p->samp[size_t(id)] = s->d; p->valid[size_t(id)] = true; });
    FN("SamplerPoolRegisterSamplerBuilder") {
        auto p = obj_at<SamplerPoolObj>(c, c.x[0], T_SamplerPool, "nvnSamplerPoolRegisterSamplerBuilder"); int id = I(c, 1);
        if (id < 0 || id >= p->size) nvn_fatal(c, "nvnSamplerPoolRegisterSamplerBuilder: descriptor %d outside the pool of %d", id, p->size);
        std::lock_guard<std::mutex> lk(p->m); p->samp[size_t(id)] = desc_of(*gp<SamplerBuilderData>(c, c.x[2])); p->valid[size_t(id)] = true; });
    FN("SamplerPoolGetMemoryPool") { obj_at<SamplerPoolObj>(c, c.x[0], T_SamplerPool, "nvnSamplerPoolGetMemoryPool"); c.x[0] = gp<StorageRef>(c, c.x[0])->pool; });
    FN("SamplerPoolGetMemoryOffset") { obj_at<SamplerPoolObj>(c, c.x[0], T_SamplerPool, "nvnSamplerPoolGetMemoryOffset"); c.x[0] = uint64_t(gp<StorageRef>(c, c.x[0])->offset); });
    FN("SamplerPoolGetSize") { c.x[0] = uint64_t(obj_at<SamplerPoolObj>(c, c.x[0], T_SamplerPool, "nvnSamplerPoolGetSize")->size); });
    // ---- program ----
    FN("ProgramInitialize") { make_obj(c, c.x[0], T_Program, std::make_shared<ProgramObj>()); c.x[0] = 1; });
    FN("ProgramFinalize") { release_obj(c, c.x[0], T_Program, "nvnProgramFinalize"); });
    FN("ProgramSetDebugLabel") {});
    FN("ProgramSetSampleShading") {});
    FN("ProgramSetShaders") {
        auto p = obj_at<ProgramObj>(c, c.x[0], T_Program, "nvnProgramSetShaders"); Nvn& n = nvn_of(c);
        int count = I(c, 1);
        if (!n.cfg.shader_compiler) nvn_fatal(c, "nvnProgramSetShaders: no shader translator is configured");
        p->glsl.clear(); p->stage_bits = 0;
        for (int i = 0; i < count; i++) {
            ShaderSource src; src.data = *gp<uint64_t>(c, c.x[2] + 16u * uint64_t(i)); src.control = *gp<uint64_t>(c, c.x[2] + 16u * uint64_t(i) + 8);
            StageGlsl g; std::string err;
            if (!n.cfg.shader_compiler(c.mem, src, g, err)) {
                if (std::getenv("NXRT_NVN_SHADER_DUMP")) { std::fprintf(stderr, "[nvn] cannot translate shader: %s\n", err.c_str()); continue; }   // corpus collection: keep going
                nvn_fatal(c, "nvnProgramSetShaders: cannot translate shader %d (data 0x%llx, control 0x%llx): %s", i, (unsigned long long)src.data, (unsigned long long)src.control, err.c_str());
            }
            p->glsl.push_back(std::move(g));
        }
        c.x[0] = 1; });
}

} // namespace

void register_object_fns(FnTable& t) { register_device(t); register_resources(t); register_textures(t); }

} // namespace nxrt::nvn
