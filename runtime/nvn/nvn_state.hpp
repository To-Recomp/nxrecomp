// Per-process NVN state and the helpers the API implementation files share.
#pragma once
#include <cinttypes>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include "nxrt/kernel.hpp"
#include "nxrt/nvn.hpp"
#include "cmd.hpp"
#include "guest_layout.hpp"
#include "model.hpp"

#if defined(__GNUC__)
#define NVN_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define NVN_PRINTF(a, b)
#endif

namespace nxrt::nvn {

class Gpu;

struct DeviceObj : HostObj { uint32_t window_origin = NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT, depth_mode = NVN_DEPTH_MODE_NEAR_IS_MINUS_W; uint32_t flags = 0; };
struct QueueObj : HostObj { std::atomic<uint64_t> submitted{0}; };
struct WindowObj : HostObj {
    std::vector<std::shared_ptr<TextureObj>> tex;
    int num_active = 0, present_interval = 1; int32_t crop[4] = {0, 0, 0, 0};
    std::mutex m; std::condition_variable cv;
    int next_acquire = 0; int in_flight = 0;                 // textures handed out and not yet presented
};
struct CmdBufObj : HostObj {
    bool recording = false;
    CmdList cur;
    std::deque<std::pair<uint64_t, std::shared_ptr<const CmdList>>> handles;
    uint64_t copy_row_stride = 0, copy_image_stride = 0;
    uint64_t cb_fn = 0, cb_data = 0;                         // guest memory callback (never invoked: memory is unbounded host-side)
    uint64_t cmd_mem_size = 0, ctl_mem_size = 0;
    uint64_t recorded_bytes = 0;
};

// Function table registration: every NVN entry point is a plain host function (GuestFn).
struct FnTable {
    std::map<std::string, GuestFn> fns;
    void add(const char* name, GuestFn f) { fns[name] = f; }
};
void register_state_fns(FnTable&);       // state objects, builders, sampler/view getters
void register_object_fns(FnTable&);      // device, queue, window, pools, buffers, textures, samplers, programs, syncs, events
void register_command_fns(FnTable&);     // command buffer
extern const char* const kAllNames[];    // every NVN name the game's loader asks for
extern const size_t kAllNamesCount;

class Nvn {
public:
    Nvn(Process& p);
    ~Nvn();
    Process& proc;
    Config cfg;
    std::unique_ptr<Gpu> gpu;                                // created by nvnDeviceInitialize

    // ---- object registry ----
    uint32_t add(std::shared_ptr<HostObj> o);
    std::shared_ptr<HostObj> get(uint32_t id);
    void drop(uint32_t id);
    std::mutex om;
    std::vector<std::shared_ptr<HostObj>> objs{nullptr};
    std::vector<uint32_t> free_ids;
    size_t live_objects();
    std::string describe_objects();                          // live objects of the registry by type (types with at least 50), for the stats line

    // ---- handles of recorded command lists ----
    std::mutex hm;
    std::unordered_map<uint64_t, std::shared_ptr<const CmdList>> lists;
    uint64_t next_list = 1;

    // ---- function table ----
    FnTable table;
    std::mutex fm;
    std::unordered_map<std::string, uint64_t> host_addr;     // name -> guest address of the thunk
    uint64_t proc_address(const char* name);                // 0 when the name is not an NVN function
    uint64_t bootstrap_addr = 0;
    uint64_t next_debug_domain = 1;
    uint64_t next_obj_id = 1;

    std::shared_ptr<DeviceObj> device;
};

Nvn& nvn_of(Ctx& c);

// ---- argument helpers ------------------------------------------------------------------------------------------------------------------
inline uint8_t* hp(Ctx& c, uint64_t a) { return c.mem + a; }
template <class T> inline T* gp(Ctx& c, uint64_t a) { return reinterpret_cast<T*>(c.mem + a); }
inline int32_t I(Ctx& c, int i) { return int32_t(c.x[i]); }
inline uint32_t U(Ctx& c, int i) { return uint32_t(c.x[i]); }
inline float F(Ctx& c, int i) { return c.v[i].f32[0]; }
inline void ret(Ctx& c, uint64_t v) { c.x[0] = v; }
inline void retf(Ctx& c, float f) { c.v[0].u64[0] = 0; c.v[0].u64[1] = 0; c.v[0].f32[0] = f; }
[[noreturn]] void nvn_fatal(Ctx& c, const char* fmt, ...) NVN_PRINTF(2, 3);

template <class T> std::shared_ptr<T> obj_at(Ctx& c, uint64_t addr, uint32_t tag, const char* what) {
    if (!addr) nvn_fatal(c, "%s: null NVN object pointer", what);
    Handle h = *gp<Handle>(c, addr);
    if (h.tag != kTagBase + tag) nvn_fatal(c, "%s: object at 0x%" PRIx64 " is not an initialized NVN object of the expected type (tag 0x%x)", what, addr, h.tag);
    auto o = nvn_of(c).get(h.id);
    auto t = std::dynamic_pointer_cast<T>(o);
    if (!t) nvn_fatal(c, "%s: object at 0x%" PRIx64 " was finalized or has another type", what, addr);
    return t;
}
template <class T> std::shared_ptr<T> make_obj(Ctx& c, uint64_t addr, uint32_t tag, std::shared_ptr<T> o) {
    Handle* h = gp<Handle>(c, addr);
    h->id = nvn_of(c).add(o); h->tag = kTagBase + tag;
    return o;
}
inline void release_obj(Ctx& c, uint64_t addr, uint32_t tag, const char* what) {
    Handle* h = gp<Handle>(c, addr);
    if (h->tag != kTagBase + tag) nvn_fatal(c, "%s: object at 0x%" PRIx64 " is not initialized", what, addr);
    nvn_of(c).drop(h->id);
    h->tag = 0; h->id = 0;
}

ViewDesc read_view(Ctx& c, uint64_t addr);
void write_view_default(TextureViewData* v);

} // namespace nxrt::nvn
