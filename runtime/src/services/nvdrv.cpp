// nvdrv: the NVIDIA driver service. The game's graphics glue opens device nodes and issues ioctls
// (nvmap handles, GPU address space, channels, syncpoints). Devices here keep real state (handles, VA
// allocations, channel configuration) and answer with the values the Tegra X1 driver reports; the NVN
// layer (runtime/nvn) consumes this state. Ioctls that are not implemented abort naming device and code.
#include "nxrt/nvdrv.hpp"
#include "nxrt/service_list.hpp"
#include "nxrt/video.hpp"
#include <algorithm>
#include <map>
#include <string_view>
#include <mutex>

namespace nxrt {

NvState& nv_state(Process& p) { return p.ext<NvState>("nvdrv"); }

namespace {

template <class T> T rd(const uint8_t* d, size_t off) { T v; std::memcpy(&v, d + off, sizeof(T)); return v; }
template <class T> void wr(uint8_t* d, size_t off, T v) { std::memcpy(d + off, &v, sizeof(T)); }

// ---- /dev/nvmap ---------------------------------------------------------------------------------------------
class NvMapDevice : public NvDevice {
public:
    explicit NvMapDevice(Process& p) : NvDevice(p, "/dev/nvmap") {}
    uint32_t ioctl(const NvIoctl& io, uint8_t* d, size_t n, uint8_t*, size_t) override {
        NvState& st = nv_state(proc);
        std::lock_guard<std::mutex> lk(st.mtx);
        if (io.type != 1) return unsupported(io);   // NvMapCustomMagic
        switch (io.nr) {
        case 0x01: {                                   // CREATE {u32 size; s32 handle}
            if (n < 8) return nv::BadParameter;
            uint32_t size = rd<uint32_t>(d, 0);
            if (!size) return nv::BadParameter;
            NvMapHandle h; h.size = uint32_t((uint64_t(size) + 0xFFF) & ~0xFFFull);
            int32_t id = st.next_map++;
            st.maps[id] = h;
            wr<int32_t>(d, 4, id);
            return nv::Success; }
        case 0x03: {                                   // FROM_ID {u32 id; s32 handle}
            int32_t id = int32_t(rd<uint32_t>(d, 0));
            auto it = st.maps.find(id);
            if (it == st.maps.end()) return nv::BadParameter;
            it->second.refs++;
            wr<int32_t>(d, 4, id);
            return nv::Success; }
        case 0x04: {                                   // ALLOC {s32 handle; u32 heap mask; u32 flags; s32 align; u8 kind; pad; u64 address}
            if (n < 0x20) return nv::BadParameter;
            auto it = st.maps.find(rd<int32_t>(d, 0));
            if (it == st.maps.end()) return nv::BadParameter;
            int32_t align = rd<int32_t>(d, 12);
            if (align & (align - 1)) return nv::BadParameter;
            NvMapHandle& h = it->second;
            if (!h.allocated) {
                if (rd<uint64_t>(d, 24) == 0) return nv::InsufficientMemory;   // driver-allocated backing is not supported
                h.allocated = true; h.align = align < 0x1000 ? 0x1000 : uint32_t(align); h.kind = d[16];
                h.address = rd<uint64_t>(d, 24);
                h.flags = rd<uint32_t>(d, 8);
            }
            return nv::Success; }
        case 0x05: {                                   // FREE {s32 handle; u32 pad; u64 address; u32 size; u32 flags}
            if (n < 0x18) return nv::BadParameter;
            auto it = st.maps.find(rd<int32_t>(d, 0));
            if (it == st.maps.end()) return nv::BadParameter;
            NvMapHandle h = it->second;
            if (--it->second.refs <= 0) { st.maps.erase(it); wr<uint64_t>(d, 8, h.address); wr<uint32_t>(d, 20, 0); }
            else { wr<uint64_t>(d, 8, 0); wr<uint32_t>(d, 20, 1); }
            wr<uint32_t>(d, 16, h.size);
            return nv::Success; }
        case 0x09: {                                   // PARAM {s32 handle; u32 param; u32 result}
            if (n < 12) return nv::BadParameter;
            auto it = st.maps.find(rd<int32_t>(d, 0));
            if (it == st.maps.end()) return nv::BadParameter;
            const NvMapHandle& h = it->second;
            uint32_t r;
            switch (rd<uint32_t>(d, 4)) {
            case 1: r = h.size; break;
            case 2: r = h.align; break;
            case 4: r = 0x40000000; break;
            case 5: r = h.kind; break;
            case 6: r = 0; break;
            default: return nv::BadParameter;
            }
            wr<uint32_t>(d, 8, r);
            return nv::Success; }
        case 0x0E: {                                   // GET_ID {u32 id; s32 handle}
            auto it = st.maps.find(rd<int32_t>(d, 4));
            if (it == st.maps.end()) return nv::BadParameter;
            wr<uint32_t>(d, 0, uint32_t(rd<int32_t>(d, 4)));
            return nv::Success; }
        default: return unsupported(io);
        }
    }
};

// ---- /dev/nvhost-ctrl-gpu -------------------------------------------------------------------------------------
class NvCtrlGpuDevice : public NvDevice {
public:
    explicit NvCtrlGpuDevice(Process& p) : NvDevice(p, "/dev/nvhost-ctrl-gpu") {
        events_[0] = p.new_event(); events_[1] = p.new_event();
    }
    uint32_t ioctl(const NvIoctl& io, uint8_t* d, size_t n, uint8_t* inl, size_t inl_n) override {
        if (io.type != 'G') return unsupported(io);
        switch (io.nr) {
        case 0x01: wr<uint32_t>(d, 0, 1); return nv::Success;                         // ZCULL_GET_CTX_SIZE
        case 0x02: {                                                                   // ZCULL_GET_INFO
            const uint32_t v[10] = {0x20, 0x20, 0x400, 0x800, 0x20, 0x20, 0xC0, 0x20, 0x40, 0x10};
            std::memcpy(d, v, sizeof v); return nv::Success; }
        case 0x03: return nv::Success;                                                 // ZBC_SET_TABLE
        case 0x05: {                                                                   // GET_CHARACTERISTICS {u64 size; u64 addr; characteristics[0xa0]}
            uint8_t ch[0xA0] = {};
            uint32_t v32[] = {0x120, 0xb, 0xa1, 1};                      // arch impl rev num_gpc
            std::memcpy(ch, v32, 16);
            wr<uint64_t>(ch, 16, 0x40000);                                // l2 cache size
            wr<uint64_t>(ch, 24, 0);                                      // on-board video memory
            uint32_t b[] = {2, 0x20, 0x20000, 0x20000, 0x1b, 0x30000,    // tpc/gpc, bus type, big page, compression page, pde bits, big page sizes
                            1, 0x503, 0x503, 0x80,                          // gpc mask, sm version, spa version, warps
                            0x28, 0};                                       // va bits, reserved
            std::memcpy(ch + 32, b, sizeof b);
            wr<uint64_t>(ch, 80, 0x55);                                   // flags
            uint32_t cls[] = {0x902d, 0xb197, 0xb1c0, 0xb06f, 0xa140, 0xb0b5, 1, 0, 2, 1, 0, 1, 0x21d70, 0};
            std::memcpy(ch + 88, cls, sizeof cls);
            wr<uint64_t>(ch, 144, 0x6230326d67ull);                       // chip name "gm20b"
            wr<uint64_t>(ch, 152, 0);
            if (n >= 8) wr<uint64_t>(d, 0, 0xA0);
            if (inl && inl_n >= 0xA0) std::memcpy(inl, ch, 0xA0);
            else if (n >= 16 + 0xA0) std::memcpy(d + 16, ch, 0xA0);
            else return nv::BadParameter;
            return nv::Success; }
        case 0x06: {                                                                   // GET_TPC_MASKS {u32 buffer size; u32 reserved; u64 buffer addr; u32 mask}
            if (rd<uint32_t>(d, 0) != 0) { if (inl && inl_n >= 4) wr<uint32_t>(inl, 0, 3); else wr<uint32_t>(d, 16, 3); }
            return nv::Success; }
        case 0x12: wr<uint32_t>(d, 0, 2); return nv::Success;                         // NUM_VSMS
        case 0x13: { uint8_t m[4] = {0, 0, 0, 1}; std::memcpy(d, m, 4); return nv::Success; }   // VSMS_MAPPING
        case 0x14: wr<uint32_t>(d, 0, 7); wr<uint32_t>(d, 4, 1); return nv::Success;  // GET_ACTIVE_SLOT_MASK
        case 0x1C: wr<uint64_t>(d, 0, proc.ns_since_start()); return nv::Success;     // GET_GPU_TIME
        default: return unsupported(io);
        }
    }
    std::shared_ptr<KReadableEvent> query_event(uint32_t id) override { return id >= 1 && id <= 2 ? events_[id - 1] : nullptr; }
private:
    std::shared_ptr<KReadableEvent> events_[2];
};

// ---- /dev/nvhost-ctrl ---------------------------------------------------------------------------------------
// Syncpoints and fence events. The NVN layer completes every submission before it returns, so a fence is always reached: reads report a count
// no threshold exceeds, waits return at once, and the fence events the game registers are signalled when asked for.
class NvCtrlDevice : public NvDevice {
public:
    explicit NvCtrlDevice(Process& p) : NvDevice(p, "/dev/nvhost-ctrl") {}
    uint32_t ioctl(const NvIoctl& io, uint8_t* d, size_t n, uint8_t*, size_t) override {
        if (io.type != 0) return unsupported(io);
        switch (io.nr) {
        case 0x14: case 0x1A: wr<uint32_t>(d, 4, 0x7FFFFFFF); return nv::Success;            // SYNCPT_READ / READ_MAX {u32 id; u32 value}
        case 0x15: return nv::Success;                                                        // SYNCPT_INCR {u32 id}
        case 0x16: return nv::Success;                                                        // SYNCPT_WAIT {id, threshold, timeout}
        case 0x19: wr<uint32_t>(d, 12, rd<uint32_t>(d, 4)); return nv::Success;              // SYNCPT_WAITEX {id, threshold, timeout, value}
        case 0x1B: if (n >= 192) std::memset(d + 128, 0, 64); return nv::NotSupported;       // GET_CONFIG {name[64]; key[64]; value[64]}: no setting is defined
        case 0x1C: case 0x1F: case 0x20: return nv::Success;                                  // EVENT_SIGNAL / REGISTER / UNREGISTER {u32 id}
        case 0x1D: case 0x1E: return nv::Success;                                             // EVENT_WAIT / EVENT_WAIT_ASYNC {fence id, fence value, timeout, value}: the fence is already reached
        default: return unsupported(io);
        }
    }
    std::shared_ptr<KReadableEvent> query_event(uint32_t id) override {
        std::lock_guard<std::mutex> lk(m_);
        auto& e = events_[id];
        if (!e) { e = proc.new_event(); e->signal(); }
        return e;
    }
private:
    std::mutex m_;
    std::map<uint32_t, std::shared_ptr<KReadableEvent>> events_;
};

// ---- /dev/nvhost-as-gpu ---------------------------------------------------------------------------------------
// GPU virtual address space: first-fit allocator over [0x20000000, 2^37); buffers mapped from nvmap handles are
// recorded in NvState::gpu_maps (gpu va -> guest memory) for the NVN layer.
class NvAsGpuDevice : public NvDevice {
public:
    explicit NvAsGpuDevice(Process& p) : NvDevice(p, "/dev/nvhost-as-gpu") {}
    uint32_t ioctl(const NvIoctl& io, uint8_t* d, size_t n, uint8_t*, size_t) override {
        NvState& st = nv_state(proc);
        std::lock_guard<std::mutex> lk(st.mtx);
        if (io.type != 'A') return unsupported(io);
        switch (io.nr) {
        case 0x01: return nv::Success;                                              // BIND_CHANNEL {s32 fd}
        case 0x02: {                                                                 // ALLOC_SPACE {u32 pages; u32 page_size; u32 flags; pad; u64 offset/align}
            uint64_t size = uint64_t(rd<uint32_t>(d, 0)) * rd<uint32_t>(d, 4);
            uint32_t flags = rd<uint32_t>(d, 8);
            uint64_t off = (flags & 1) ? rd<uint64_t>(d, 16) : st.alloc_va(size, rd<uint32_t>(d, 4), 0);
            if (!off) return nv::InsufficientMemory;
            if (flags & 1) st.reserve_va(off, size);
            wr<uint64_t>(d, 16, off);
            st.va_reservations[off] = size;
            return nv::Success; }
        case 0x03: {                                                                 // FREE_SPACE {u64 offset; u32 pages; u32 page_size}
            uint64_t off = rd<uint64_t>(d, 0);
            auto it = st.va_reservations.find(off);
            if (it == st.va_reservations.end()) return nv::BadParameter;
            st.free_va(off, it->second); st.va_reservations.erase(it);
            return nv::Success; }
        case 0x05: {                                                                 // UNMAP_BUFFER {u64 offset}
            auto it = st.gpu_maps.find(rd<uint64_t>(d, 0));
            if (it == st.gpu_maps.end()) return nv::BadParameter;
            if (it->second.allocated_va) st.free_va(it->first, it->second.size);
            st.gpu_maps.erase(it);
            return nv::Success; }
        case 0x06: {                                                                 // MAP_BUFFER_EX {u32 flags; s32 kind; u32 nvmap handle; u32 page size; u64 buffer offset; u64 mapping size; u64 offset}
            if (n < 0x28) return nv::BadParameter;
            uint32_t flags = rd<uint32_t>(d, 0);
            auto it = st.maps.find(int32_t(rd<uint32_t>(d, 8)));
            if (it == st.maps.end()) return nv::BadParameter;
            uint32_t page = rd<uint32_t>(d, 12) ? rd<uint32_t>(d, 12) : 0x1000;
            uint64_t boff = rd<uint64_t>(d, 16), size = rd<uint64_t>(d, 24);
            if (!size) size = it->second.size - boff;
            GpuMapping m; m.size = size; m.guest = it->second.address + boff; m.kind = rd<int32_t>(d, 4); m.page_size = page; m.handle = it->first;
            if (flags & 1) { m.va = rd<uint64_t>(d, 32); st.reserve_va(m.va, 0); m.allocated_va = false; }
            else { m.va = st.alloc_va(size, page, 0); m.allocated_va = true; if (!m.va) return nv::InsufficientMemory; }
            st.gpu_maps[m.va] = m;
            wr<uint64_t>(d, 32, m.va);
            return nv::Success; }
        case 0x08: {                                                                 // GET_VA_REGIONS {u64 buf addr; u32 buf size; u32 reserved; 2 x {u64 offset; u32 page size; u32 pad; u64 pages}}
            const uint64_t small_start = 0x20000000ull, small_end = 0x400000000ull, big_end = 1ull << 37;
            wr<uint32_t>(d, 8, 0x30);
            wr<uint64_t>(d, 16, small_start); wr<uint32_t>(d, 24, 0x1000); wr<uint32_t>(d, 28, 0); wr<uint64_t>(d, 32, (small_end - small_start) / 0x1000);
            wr<uint64_t>(d, 40, small_end);   wr<uint32_t>(d, 48, 0x20000); wr<uint32_t>(d, 52, 0); wr<uint64_t>(d, 56, (big_end - small_end) / 0x20000);
            return nv::Success; }
        case 0x09: return nv::Success;                                              // INITIALIZE_EX
        default: return unsupported(io);
        }
    }
};

// ---- /dev/nvhost-gpu (channel) -----------------------------------------------------------------------------------
class NvChannelDevice : public NvDevice {
public:
    explicit NvChannelDevice(Process& p, const char* path) : NvDevice(p, path) {
        NvState& st = nv_state(proc);
        std::lock_guard<std::mutex> lk(st.mtx);
        syncpoint_ = st.next_syncpoint++;
        video_ = path != std::string_view("/dev/nvhost-gpu");
        err_ = p.new_event();
        if (path == std::string_view("/dev/nvhost-nvdec")) engine_ = make_nvdec_engine(p);
        else if (path == std::string_view("/dev/nvhost-vic")) engine_ = make_vic_engine(p);
        stream_ = Host1xStream(engine_.get());
    }
    uint32_t ioctl(const NvIoctl& io, uint8_t* d, size_t n, uint8_t*, size_t) override {
        if (io.type == 'H') {
            switch (io.nr) {
            case 0x01: nvmap_fd_ = rd<int32_t>(d, 0); return nv::Success;                        // SET_NVMAP_FD
            case 0x03: return nv::Success;                                                        // SET_TIMEOUT
            case 0x09: return nv::Success;                                                        // ALLOC_OBJ_CTX {u32 class; u32 flags; u64 id}
            case 0x0B: return nv::Success;                                                        // ZCULL_BIND
            case 0x0C: return nv::Success;                                                        // SET_ERROR_NOTIFIER
            case 0x0D: return nv::Success;                                                        // SET_PRIORITY
            case 0x18: case 0x1A: case 0x1B: {                                                             // ALLOC_GPFIFO_EX(2) {u32 entries; u32 flags/inflight; u32 flags; fence {u32 id; u32 value} ...}
                if (n < 0x18) return nv::BadParameter;
                wr<uint32_t>(d, 12, syncpoint_); wr<uint32_t>(d, 16, 0);                          // returned fence
                gpfifo_entries_ = rd<uint32_t>(d, 0);
                return nv::Success; }
            case 0x1D: return nv::Success;                                                        // SET_TIMESLICE
            case 0x08: proc.fatal("nvhost-gpu SUBMIT_GPFIFO: GPU command submission needs the NVN/GPU layer (channel with %u gpfifo entries)", gpfifo_entries_);
            default: return unsupported(io);
            }
        }
        if (io.type == 'G' && io.nr == 0x14) return nv::Success;                                  // SET_USER_DATA
        if (io.type == 0) {
            switch (io.nr) {
            case 0x02: wr<uint32_t>(d, 4, syncpoint_); return nv::Success;                        // GET_SYNCPOINT {u32 param; u32 value}
            case 0x03: wr<uint32_t>(d, 4, 0xFFFFFFFF); return nv::Success;                        // GET_WAITBASE
            case 0x07: return nv::Success;                                                        // SET_SUBMIT_TIMEOUT
            case 0x01: {                                                                          // SUBMIT {u32 cmdbufs, relocs, syncpt_incrs, fences; cmdbuf[12]; reloc[16]; shift[4]; incr[20]; fence[4]}
                if (!video_ || n < 16) return unsupported(io);
                uint32_t cb = rd<uint32_t>(d, 0), rl = rd<uint32_t>(d, 4), si = rd<uint32_t>(d, 8), fc = rd<uint32_t>(d, 12);
                const size_t cbs = 16, rels = cbs + size_t(cb) * 12, shifts = rels + size_t(rl) * 16, incrs = shifts + size_t(rl) * 4, fences = incrs + size_t(si) * 20;
                if (fences + size_t(fc) * 4 > n) return nv::BadParameter;
                {
                    NvState& st = nv_state(proc);
                    std::lock_guard<std::mutex> lk(st.mtx);
                    auto buf = [&](int32_t handle, uint64_t off, size_t bytes) -> uint8_t* {
                        auto it = st.maps.find(handle);
                        if (it == st.maps.end() || !it->second.allocated || off + bytes > it->second.size) return nullptr;
                        return proc.mem.host(it->second.address + off);
                    };
                    std::vector<int32_t> pinned_here;                                                // targets the submission pins itself (the kernel does, besides MAP_CMD_BUFFER)
                    for (uint32_t i = 0; i < rl; i++) {                                              // patch the device addresses of the targets into the command buffers
                        int32_t cbh = rd<int32_t>(d, rels + i * 16), tgt = rd<int32_t>(d, rels + i * 16 + 8); uint32_t coff = rd<uint32_t>(d, rels + i * 16 + 4), toff = rd<uint32_t>(d, rels + i * 16 + 12), sh = rd<uint32_t>(d, shifts + i * 4);
                        auto t = st.maps.find(tgt); uint8_t* at = buf(cbh, coff, 4);
                        if (t == st.maps.end() || !at) continue;
                        NvMapHandle& th = t->second;
                        if (!th.dev_addr) { th.dev_addr = st.next_dev; st.next_dev += (th.size + 0xFFFF) & ~0xFFFFu; pinned_here.push_back(tgt); }
                        uint32_t v = uint32_t((uint64_t(th.dev_addr) + toff) >> sh); std::memcpy(at, &v, 4);
                    }
                    for (uint32_t i = 0; i < cb; i++) {
                        int32_t h = rd<int32_t>(d, cbs + i * 12); uint32_t off = rd<uint32_t>(d, cbs + i * 12 + 4), words = rd<uint32_t>(d, cbs + i * 12 + 8);
                        uint8_t* p = buf(h, off, size_t(words) * 4);
                        if (!p) return nv::BadParameter;
                        std::vector<uint32_t> w(words); std::memcpy(w.data(), p, size_t(words) * 4);
                        st.mtx.unlock();                                                              // engines map device addresses through nvdrv state themselves
                        stream_.push(w.data(), w.size());
                        st.mtx.lock();
                    }
                    for (int32_t h : pinned_here) { auto t = st.maps.find(h); if (t != st.maps.end() && !t->second.pins) t->second.dev_addr = 0; }
                }
                for (uint32_t i = 0; i < fc; i++) wr<uint32_t>(d, fences + i * 4, 1);            // every submission is complete when it returns
                return nv::Success; }
            case 0x09: case 0x0A: {                                                               // MAP / UNMAP_CMD_BUFFER {u32 entries, data address, reserved; entries {u32 handle, device address}}
                if (!video_ || n < 12) return unsupported(io);
                NvState& st = nv_state(proc);
                std::lock_guard<std::mutex> lk(st.mtx);
                for (uint32_t i = 0, k = rd<uint32_t>(d, 0); i < k && 12 + size_t(i) * 8 + 8 <= n; i++) {
                    auto it = st.maps.find(rd<int32_t>(d, 12 + i * 8));
                    if (it == st.maps.end()) { wr<uint32_t>(d, 12 + i * 8 + 4, 0); continue; }
                    NvMapHandle& h = it->second;
                    if (io.nr == 0x09) {
                        if (!h.pins++) { h.dev_addr = st.next_dev; st.next_dev += (h.size + 0xFFFF) & ~0xFFFFu; }
                        wr<uint32_t>(d, 12 + i * 8 + 4, h.dev_addr);
                    } else if (h.pins > 0 && !--h.pins) { h.dev_addr = 0; }                         // device addresses are not reused
                }
                return nv::Success; }
            default: return unsupported(io);
            }
        }
        return unsupported(io);
    }
    std::shared_ptr<KReadableEvent> query_event(uint32_t) override { return err_; }
private:
    uint32_t syncpoint_ = 0, gpfifo_entries_ = 0; int32_t nvmap_fd_ = -1; bool video_ = false;
    std::unique_ptr<VideoEngine> engine_;
    Host1xStream stream_{nullptr};
    std::shared_ptr<KReadableEvent> err_;
};

} // namespace

uint32_t NvDevice::unsupported(const NvIoctl& io) {
    proc.fatal("nvdrv ioctl 0x%08x (type '%c' nr 0x%02x dir %u size 0x%x) on '%s' is not implemented", io.code,
               io.type >= 32 && io.type < 127 ? io.type : '?', io.nr, io.dir, io.size, path.c_str());
}

uint8_t* nv_device_ptr(Process& p, uint64_t dev, size_t n) {
    NvState& st = nv_state(p);
    std::lock_guard<std::mutex> lk(st.mtx);
    for (auto& [id, h] : st.maps)
        if (h.dev_addr && dev >= h.dev_addr && dev + n <= uint64_t(h.dev_addr) + h.size) return p.mem.host(h.address + (dev - h.dev_addr));
    return nullptr;
}

uint64_t nv_surface_key(Process& p, uint64_t dev) {
    NvState& st = nv_state(p);
    std::lock_guard<std::mutex> lk(st.mtx);
    for (auto& [id, h] : st.maps)
        if (h.dev_addr && dev >= h.dev_addr && dev < uint64_t(h.dev_addr) + h.size) return (uint64_t(uint32_t(id)) << 32) | (dev - h.dev_addr);
    return 0;
}

std::shared_ptr<NvDevice> nv_open(Process& p, const std::string& path) {
    if (path == "/dev/nvmap") return std::make_shared<NvMapDevice>(p);
    if (path == "/dev/nvhost-ctrl") return std::make_shared<NvCtrlDevice>(p);
    if (path == "/dev/nvhost-ctrl-gpu") return std::make_shared<NvCtrlGpuDevice>(p);
    if (path == "/dev/nvhost-as-gpu") return std::make_shared<NvAsGpuDevice>(p);
    if (path == "/dev/nvhost-gpu") return std::make_shared<NvChannelDevice>(p, "/dev/nvhost-gpu");
    // video / image engines: the game opens a channel to each at start-up and sets it up with the common host1x ioctls; submitting work to one aborts (no decoder behind it)
    if (path == "/dev/nvhost-nvdec" || path == "/dev/nvhost-nvjpg" || path == "/dev/nvhost-vic" || path == "/dev/nvhost-msenc") return std::make_shared<NvChannelDevice>(p, path.c_str());
    return nullptr;
}

namespace {

class INvDrvServices : public Interface {
public:
    INvDrvServices(Process& p, const char* nm) : Interface(p, nm) {
        cmd(0, "Open", &INvDrvServices::Open);
        cmd(1, "Ioctl", &INvDrvServices::Ioctl);
        cmd(2, "Close", &INvDrvServices::Close);
        cmd(3, "Initialize", &INvDrvServices::Initialize);
        cmd(4, "QueryEvent", &INvDrvServices::QueryEvent);
        cmd(8, "SetClientPID", &INvDrvServices::SetClientPid);
        cmd(11, "Ioctl2", &INvDrvServices::Ioctl);
        cmd(12, "Ioctl3", &INvDrvServices::Ioctl);
        cmd(13, "FinishInitialize", &INvDrvServices::FinishInitialize);
    }
    Result FinishInitialize(IpcCall&) { return 0; }
    Result Initialize(IpcCall& c) { c.pop<uint32_t>(); c.push<uint32_t>(nv::Success); return 0; }
    Result SetClientPid(IpcCall& c) { c.pop<uint64_t>(); c.push<uint32_t>(nv::Success); return 0; }
    Result Open(IpcCall& c) {
        BufRef b = c.in_buf(0);
        std::string path;
        if (b) for (uint64_t i = 0; i < b.size && b.p[i]; i++) path.push_back(char(b.p[i]));
        NvState& st = nv_state(proc);
        auto dev = nv_open(proc, path);
        if (!dev) proc.fatal("nvdrv Open('%s'): device node is not implemented", path.c_str());
        std::lock_guard<std::mutex> lk(st.mtx);
        int32_t fd = st.next_fd++;
        st.fds[fd] = dev;
        if (proc.cfg.log_services) proc.log("nvdrv", "Open('%s') -> fd %d", path.c_str(), fd);
        c.push<int32_t>(fd); c.push<uint32_t>(nv::Success);
        return 0;
    }
    Result Close(IpcCall& c) {
        int32_t fd = c.pop<int32_t>();
        NvState& st = nv_state(proc);
        std::lock_guard<std::mutex> lk(st.mtx);
        c.push<uint32_t>(st.fds.erase(fd) ? nv::Success : nv::BadParameter);
        return 0;
    }
    std::shared_ptr<NvDevice> dev(int32_t fd) {
        NvState& st = nv_state(proc);
        std::lock_guard<std::mutex> lk(st.mtx);
        auto it = st.fds.find(fd);
        return it == st.fds.end() ? nullptr : it->second;
    }
    Result QueryEvent(IpcCall& c) {
        int32_t fd = c.pop<int32_t>(); uint32_t id = c.pop<uint32_t>();
        auto d = dev(fd);
        if (!d) { c.push<uint32_t>(nv::BadParameter); return 0; }
        auto ev = d->query_event(id);
        if (!ev) { c.push<uint32_t>(nv::BadParameter); return 0; }
        c.out_copy_handle(proc.add_handle(ev));
        c.push<uint32_t>(nv::Success);
        return 0;
    }
    // Ioctl: in buffer (A/X) and out buffer (B/C) carry the same argument block; Ioctl2 adds a second input
    // buffer, Ioctl3 a second (inline) output buffer.
    Result Ioctl(IpcCall& c) {
        int32_t fd = c.pop<int32_t>(); uint32_t code = c.pop<uint32_t>();
        auto d = dev(fd);
        if (!d) { c.push<uint32_t>(nv::BadParameter); return 0; }
        NvIoctl io{code, uint8_t(code & 0xFF), uint8_t((code >> 8) & 0xFF), uint32_t((code >> 16) & 0x3FFF), uint32_t(code >> 30)};
        BufRef in = c.in_buf(0), out = c.out_buf(0), inl = c.out_buf(1);
        size_t n = std::max<size_t>(in.size, out.size);
        std::vector<uint8_t> data(std::max<size_t>(n, io.size));
        if (in) std::memcpy(data.data(), in.p, size_t(in.size));
        std::vector<uint8_t> extra;
        if (c.cmd_id == 11 && c.num_in_bufs() > 1) { BufRef e = c.in_buf(1); extra.assign(e.p, e.p + e.size); }
        uint32_t r = d->ioctl(io, data.data(), data.size(), inl ? inl.p : nullptr, size_t(inl.size));
        if (proc.cfg.log_services) proc.log("nvdrv", "Ioctl fd %d '%s' code 0x%08x (type '%c' nr 0x%02x size 0x%x) -> %u", fd, d->path.c_str(), code, io.type >= 32 && io.type < 127 ? io.type : '?', io.nr, io.size, r);
        if (out) std::memcpy(out.p, data.data(), size_t(std::min<uint64_t>(out.size, data.size())));
        c.push<uint32_t>(r);
        return 0;
    }
};

} // namespace

void register_nvdrv_services(Process& p) {
    p.services["nvdrv"] = [](Process& pr) { return std::make_shared<INvDrvServices>(pr, "nvdrv"); };
    p.services["nvdrv:a"] = [](Process& pr) { return std::make_shared<INvDrvServices>(pr, "nvdrv:a"); };
}

} // namespace nxrt
