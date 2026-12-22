// vi:u display service and the hosbinder (nvnflinger) relay it hands out.
//
// The game's NVN implementation is provided by the run-time itself, so no buffer queue is processed
// here: the layer parcel returned by OpenLayer carries a binder id the NVN window code can map back to
// the layer. Parcel transactions (TransactParcel) abort naming the transaction code.
#include "nxrt/service_list.hpp"
#include <chrono>

namespace nxrt {

namespace {

constexpr uint64_t kDefaultDisplay = 1, kLayerId = 1;
constexpr int32_t kBinderId = 1;

struct ViState {
    explicit ViState(Process& p) : proc(p), vsync(p.new_event()), binder_event(p.new_event()) {}
    ~ViState() { stop = true; if (th.joinable()) th.join(); }
    void start_vsync() {
        std::lock_guard<std::mutex> lk(m);
        if (th.joinable()) return;
        th = std::thread([this] {
            auto next = std::chrono::steady_clock::now();
            while (!stop) { vsync->signal(); next += std::chrono::microseconds(16667); std::this_thread::sleep_until(next); }
        });
    }
    Process& proc;
    std::shared_ptr<KReadableEvent> vsync, binder_event;
    std::mutex m;
    std::atomic<bool> stop{false};
    std::thread th;
    bool layer_open = false;
};
ViState& vs(Process& p) { return p.ext<ViState>("vi"); }

// Parcel holding one flat_binder_object "dispdrv" (header {payload size, payload offset, objects size, objects offset}).
std::vector<uint8_t> make_layer_parcel(int32_t binder_id) {
    std::vector<uint8_t> p(0x10 + 0x28 + 4, 0);
    uint32_t hdr[4] = {0x28, 0x10, 4, 0x38};
    std::memcpy(p.data(), hdr, 16);
    int32_t type = 2, flags = 0; int64_t id = binder_id;
    std::memcpy(&p[0x10], &type, 4); std::memcpy(&p[0x14], &flags, 4); std::memcpy(&p[0x18], &id, 8);
    std::memcpy(&p[0x28], "dispdrv\0", 8);
    return p;
}

class IHOSBinderDriver : public Interface {
public:
    explicit IHOSBinderDriver(Process& p) : Interface(p, "nn::visrv::sf::IHOSBinderDriver") {
        cmd(0, "TransactParcel", &IHOSBinderDriver::TransactParcel);
        cmd(1, "AdjustRefcount", &IHOSBinderDriver::AdjustRefcount);
        cmd(2, "GetNativeHandle", &IHOSBinderDriver::GetNativeHandle);
        cmd(3, "TransactParcelAuto", &IHOSBinderDriver::TransactParcel);
    }
    Result TransactParcel(IpcCall& c) {
        int32_t id = c.pop<int32_t>(); uint32_t code = c.pop<uint32_t>();
        proc.fatal("hosbinder TransactParcel binder=%d code=%u (IGraphicBufferProducer call) reached: the run-time implements NVN itself, a guest that "
                   "drives the buffer queue directly needs nvnflinger emulation", id, code);
    }
    Result AdjustRefcount(IpcCall& c) { c.pop<int32_t>(); c.pop<int32_t>(); c.pop<int32_t>(); return 0; }
    Result GetNativeHandle(IpcCall& c) { c.pop<int32_t>(); c.pop<uint32_t>(); c.out_copy_handle(proc.add_handle(vs(proc).binder_event)); return 0; }
};

// Layer management used by the SDK's vi initialisation (command ids from switchbrew). There is one display, one
// layer (id 1) and nothing to compose: the NVN presenter shows the layer.
class IManagerDisplayService : public Interface {
public:
    explicit IManagerDisplayService(Process& p) : Interface(p, "nn::visrv::sf::IManagerDisplayService") {
        cmd(1102, "GetDisplayResolution", &IManagerDisplayService::GetResolution);
        cmd(2010, "CreateManagedLayer", &IManagerDisplayService::CreateManagedLayer);
        cmd(2011, "DestroyManagedLayer", &IManagerDisplayService::Nop);
        cmd(4201, "SetDisplayAlpha", &IManagerDisplayService::Nop);
        cmd(4203, "SetDisplayLayerStack", &IManagerDisplayService::Nop);
        cmd(6000, "AddToLayerStack", &IManagerDisplayService::Nop);
        cmd(6001, "RemoveFromLayerStack", &IManagerDisplayService::Nop);
        cmd(6002, "SetLayerVisibility", &IManagerDisplayService::Nop);
        cmd(7000, "SetContentVisibility", &IManagerDisplayService::Nop);
    }
    Result Nop(IpcCall&) { return 0; }
    Result GetResolution(IpcCall& c) { c.pop<uint64_t>(); c.push<int64_t>(1920); c.push<int64_t>(1080); return 0; }
    Result CreateManagedLayer(IpcCall& c) { c.push<uint64_t>(kLayerId); vs(proc).layer_open = true; return 0; }
};

class ISystemDisplayService : public Interface {
public:
    explicit ISystemDisplayService(Process& p) : Interface(p, "nn::visrv::sf::ISystemDisplayService") {
        cmd(2201, "SetLayerPosition", &ISystemDisplayService::Nop);
        cmd(2203, "SetLayerSize", &ISystemDisplayService::Nop);
        cmd(2205, "SetLayerZ", &ISystemDisplayService::Nop);
        cmd(2207, "SetLayerVisibility", &ISystemDisplayService::Nop);
    }
    Result Nop(IpcCall&) { return 0; }
};

class IApplicationDisplayService : public Interface {
public:
    explicit IApplicationDisplayService(Process& p) : Interface(p, "nn::visrv::sf::IApplicationDisplayService") {
        cmd(101, "GetSystemDisplayService", &IApplicationDisplayService::GetSystem);
        cmd(102, "GetManagerDisplayService", &IApplicationDisplayService::GetManager);
        cmd(100, "GetRelayService", &IApplicationDisplayService::GetRelay);
        cmd(1000, "ListDisplays", &IApplicationDisplayService::ListDisplays);
        cmd(1010, "OpenDisplay", &IApplicationDisplayService::OpenDisplay);
        cmd(1020, "CloseDisplay", &IApplicationDisplayService::Nop);
        cmd(1102, "GetDisplayResolution", &IApplicationDisplayService::GetResolution);
        cmd(2020, "OpenLayer", &IApplicationDisplayService::OpenLayer);
        cmd(2021, "CloseLayer", &IApplicationDisplayService::Nop);
        cmd(2030, "CreateStrayLayer", &IApplicationDisplayService::CreateStrayLayer);
        cmd(2031, "DestroyStrayLayer", &IApplicationDisplayService::Nop);
        cmd(2101, "SetLayerScalingMode", &IApplicationDisplayService::Nop);
        cmd(5202, "GetDisplayVsyncEvent", &IApplicationDisplayService::GetVsync);
    }
    Result Nop(IpcCall&) { return 0; }
    Result GetSystem(IpcCall& c) { c.out_object(std::make_shared<ISystemDisplayService>(proc)); return 0; }
    Result GetManager(IpcCall& c) { c.out_object(std::make_shared<IManagerDisplayService>(proc)); return 0; }
    Result GetRelay(IpcCall& c) { c.out_object(std::make_shared<IHOSBinderDriver>(proc)); return 0; }
    Result ListDisplays(IpcCall& c) {
        BufRef o = c.out_buf(0);
        if (!o || o.size < 0x60) return 0x1;
        std::memset(o.p, 0, 0x60);
        std::memcpy(o.p, "Default", 8);
        o.p[0x40] = 1;                                   // has layer limits
        uint64_t layers = 1, w = 1920, h = 1080;
        std::memcpy(o.p + 0x48, &layers, 8); std::memcpy(o.p + 0x50, &w, 8); std::memcpy(o.p + 0x58, &h, 8);
        c.push<uint64_t>(1);
        return 0;
    }
    Result OpenDisplay(IpcCall& c) {
        char name[0x41] = {};
        for (int i = 0; i < 0x40; i++) name[i] = char(c.pop<uint8_t>());
        if (std::string(name) != "Default") proc.fatal("vi OpenDisplay: only the 'Default' display exists, game asked for '%s'", name);
        c.push<uint64_t>(kDefaultDisplay);
        return 0;
    }
    Result GetResolution(IpcCall& c) { c.pop<uint64_t>(); c.push<int64_t>(1920); c.push<int64_t>(1080); return 0; }
    Result write_parcel(IpcCall& c) {
        BufRef o = c.out_buf(0);
        std::vector<uint8_t> p = make_layer_parcel(kBinderId);
        if (!o || o.size < p.size()) return 0x1;
        std::memcpy(o.p, p.data(), p.size());
        c.push<int64_t>(int64_t(p.size()));
        return 0;
    }
    Result OpenLayer(IpcCall& c) {
        for (int i = 0; i < 0x40; i++) c.pop<uint8_t>();           // display name
        uint64_t layer = c.pop<uint64_t>(); c.pop<uint64_t>();       // layer id, aruid
        if (layer != kLayerId) proc.log("vi", "OpenLayer(%llu): serving the single layer", (unsigned long long)layer);
        vs(proc).layer_open = true;
        return write_parcel(c);
    }
    Result CreateStrayLayer(IpcCall& c) {
        c.pop<uint32_t>(); c.pop<uint64_t>();
        c.push<uint64_t>(kLayerId);                                   // layer id comes first in the payload
        vs(proc).layer_open = true;
        return write_parcel(c);
    }
    Result GetVsync(IpcCall& c) { c.pop<uint64_t>(); vs(proc).start_vsync(); c.out_copy_handle(proc.add_handle(vs(proc).vsync)); return 0; }
};

class IManagerRootService : public Interface {
public:
    IManagerRootService(Process& p, const char* nm) : Interface(p, nm) { cmd(0, "GetDisplayService", &IManagerRootService::GetDisplayService);
        cmd(2, "GetDisplayService", &IManagerRootService::GetDisplayService);
        cmd(3, "GetDisplayServiceWithProxyNameExchange", &IManagerRootService::GetDisplayService); }
    Result GetDisplayService(IpcCall& c) { c.pop<uint32_t>(); c.out_object(std::make_shared<IApplicationDisplayService>(proc)); return 0; }
};

} // namespace

void register_vi_services(Process& p) {
    p.services["vi:u"] = [](Process& pr) { return std::make_shared<IManagerRootService>(pr, "vi:u"); };
    p.services["vi:m"] = [](Process& pr) { return std::make_shared<IManagerRootService>(pr, "vi:m"); };
}

} // namespace nxrt
