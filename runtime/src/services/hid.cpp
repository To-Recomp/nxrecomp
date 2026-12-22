// hid: shared memory fed from the host input back end, npad configuration commands.
//
// Layout facts used (switchbrew "HID Shared Memory"): total 0x40000 bytes, npad entries start at
// 0x9A00 with a stride of 0x5000 (players 1-8, handheld, other); inside an entry: style set @0,
// assignment mode @4, FullKey lifo @0x40. A lifo is {u64 timestamp, u64 buffer count (17), u64 tail
// index, u64 entry count} followed by 17 entries of {u64 sampling number, u64 sampling number, u64
// buttons, s32 lx, ly, rx, ry, u32 attributes, u32 pad} (0x30 bytes). The remaining npad fields
// (device type, properties, battery, six-axis lifos) are left zero: UNVERIFIED against real titles.
#include "nxrt/service_list.hpp"
#include <chrono>

namespace nxrt {

namespace {

constexpr uint64_t kShmSize = 0x40000, kNpadBase = 0x9A00, kNpadStride = 0x5000;
constexpr uint32_t kStyleFullKey = 1;

struct HidState {
    explicit HidState(Process& p) : proc(p), shm(std::make_shared<KSharedMemory>(p, kShmSize)) {
        input = p.host ? p.host->make_input() : nullptr;
        style_event = p.new_event();
        th = std::thread([this] { run(); });
    }
    ~HidState() { stop = true; if (th.joinable()) th.join(); }
    void run() {
        auto next = std::chrono::steady_clock::now();
        while (!stop) {
            if (active) update();
            next += std::chrono::microseconds(16667);
            std::this_thread::sleep_until(next);
        }
    }
    void update() {
        PadState pad = input ? input->poll() : PadState{};
        // npad 0 (player 1)
        uint64_t base = kNpadBase;
        uint8_t entry_hdr[8];
        uint32_t style = pad.connected ? kStyleFullKey : 0;
        std::memcpy(entry_hdr, &style, 4);
        uint32_t assign = 0;
        std::memcpy(entry_hdr + 4, &assign, 4);
        shm->write(base, entry_hdr, 8);
        // advance the lifo
        tail = (tail + 1) % 17;
        count = std::min<uint64_t>(count + 1, 17);
        sampling++;
        uint8_t hdr[0x20] = {};
        uint64_t ts = proc.tick(), bc = 17;
        std::memcpy(hdr, &ts, 8); std::memcpy(hdr + 8, &bc, 8); std::memcpy(hdr + 16, &tail, 8); std::memcpy(hdr + 24, &count, 8);
        uint8_t e[0x30] = {};
        std::memcpy(e, &sampling, 8); std::memcpy(e + 8, &sampling, 8);
        std::memcpy(e + 16, &pad.buttons, 8);
        std::memcpy(e + 24, &pad.lx, 4); std::memcpy(e + 28, &pad.ly, 4); std::memcpy(e + 32, &pad.rx, 4); std::memcpy(e + 36, &pad.ry, 4);
        uint32_t attrs = pad.connected ? 3u : 0u;       // bit0 connected, bit1 wired
        std::memcpy(e + 40, &attrs, 4);
        uint64_t lifo = base + 0x40;
        shm->write(lifo + 0x20 + uint64_t(tail) * 0x30, e, sizeof e);
        shm->write(lifo, hdr, sizeof hdr);
    }
    Process& proc;
    std::shared_ptr<KSharedMemory> shm;
    std::unique_ptr<HostInput> input;
    std::shared_ptr<KReadableEvent> style_event;
    std::atomic<bool> stop{false}, active{false};
    uint64_t tail = 0, count = 0, sampling = 0;
    std::mutex mtx;
    uint32_t style_set = 0;
    uint64_t hold_type = 0, handheld_mode = 0;
    std::thread th;
};
HidState& hs(Process& p) { return p.ext<HidState>("hid"); }

class IActiveVibrationDeviceList : public Interface {
public:
    explicit IActiveVibrationDeviceList(Process& p) : Interface(p, "nn::hid::IActiveVibrationDeviceList") { cmd(0, "ActivateVibrationDevice", &IActiveVibrationDeviceList::Activate); }
    Result Activate(IpcCall& c) { c.pop<uint32_t>(); return 0; }
};

class IAppletResource : public Interface {
public:
    explicit IAppletResource(Process& p) : Interface(p, "nn::hid::IAppletResource") { cmd(0, "GetSharedMemoryHandle", &IAppletResource::GetSharedMemoryHandle); }
    Result GetSharedMemoryHandle(IpcCall& c) { c.out_copy_handle(proc.add_handle(hs(proc).shm)); return 0; }
};

class IHidServer : public Interface {
public:
    explicit IHidServer(Process& p) : Interface(p, "hid"), st(hs(p)) {
        cmd(0, "CreateAppletResource", &IHidServer::CreateAppletResource);
        cmd(11, "ActivateTouchScreen", &IHidServer::Aruid);
        cmd(21, "ActivateMouse", &IHidServer::Aruid);
        cmd(31, "ActivateKeyboard", &IHidServer::Aruid);
        cmd(100, "SetSupportedNpadStyleSet", &IHidServer::SetStyle);
        cmd(101, "GetSupportedNpadStyleSet", &IHidServer::GetStyle);
        cmd(102, "SetSupportedNpadIdType", &IHidServer::SetIdTypes);
        cmd(103, "ActivateNpad", &IHidServer::ActivateNpad);
        cmd(104, "DeactivateNpad", &IHidServer::Aruid);
        cmd(106, "AcquireNpadStyleSetUpdateEventHandle", &IHidServer::AcquireStyleEvent);
        cmd(107, "DisposeNpadStyleSetUpdateEventHandle", &IHidServer::Dispose);
        cmd(108, "GetPlayerLedPattern", &IHidServer::GetLed);
        cmd(109, "ActivateNpadWithRevision", &IHidServer::ActivateRev);
        cmd(120, "SetNpadJoyHoldType", &IHidServer::SetHold);
        cmd(121, "GetNpadJoyHoldType", &IHidServer::GetHold);
        cmd(122, "SetNpadJoyAssignmentModeSingleByDefault", &IHidServer::IdAruid);
        cmd(123, "SetNpadJoyAssignmentModeSingle", &IHidServer::IdAruidType);
        cmd(124, "SetNpadJoyAssignmentModeDual", &IHidServer::IdAruid);
        cmd(128, "SetNpadHandheldActivationMode", &IHidServer::SetHandheld);
        cmd(129, "GetNpadHandheldActivationMode", &IHidServer::GetHandheld);
        cmd(200, "GetVibrationDeviceInfo", &IHidServer::GetVibInfo);
        cmd(201, "SendVibrationValue", &IHidServer::SendVib);
        cmd(203, "CreateActiveVibrationDeviceList", &IHidServer::CreateVibList);
        cmd(205, "IsVibrationPermitted", &IHidServer::VibPermitted);
        cmd(206, "SendVibrationValues", &IHidServer::SendVibValues);
    }
    HidState& st;
    Result CreateAppletResource(IpcCall& c) { c.pop<uint64_t>(); c.out_object(std::make_shared<IAppletResource>(proc)); return 0; }
    Result Aruid(IpcCall& c) { c.pop<uint64_t>(); return 0; }
    Result SetStyle(IpcCall& c) { uint32_t s = c.pop<uint32_t>(); c.pop<uint64_t>(); st.style_set = s; return 0; }
    Result GetStyle(IpcCall& c) { c.pop<uint64_t>(); c.push<uint32_t>(st.style_set); return 0; }
    Result SetIdTypes(IpcCall& c) { c.pop<uint64_t>(); return 0; }
    Result ActivateNpad(IpcCall& c) { c.pop<uint64_t>(); st.active = true; st.style_event->signal(); return 0; }
    Result ActivateRev(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); st.active = true; st.style_event->signal(); return 0; }
    Result AcquireStyleEvent(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); c.pop<uint64_t>(); c.out_copy_handle(proc.add_handle(st.style_event)); return 0; }
    Result Dispose(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); return 0; }
    Result GetLed(IpcCall& c) { c.pop<uint32_t>(); c.push<uint64_t>(1); return 0; }     // player 1 LED pattern
    Result SetHold(IpcCall& c) { c.pop<uint64_t>(); st.hold_type = c.pop<uint64_t>(); return 0; }
    Result GetHold(IpcCall& c) { c.pop<uint64_t>(); c.push<uint64_t>(st.hold_type); return 0; }
    Result IdAruid(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); return 0; }
    Result IdAruidType(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); c.pop<uint64_t>(); return 0; }
    Result SetHandheld(IpcCall& c) { c.pop<uint64_t>(); st.handheld_mode = c.pop<uint64_t>(); return 0; }
    Result GetHandheld(IpcCall& c) { c.pop<uint64_t>(); c.push<uint64_t>(st.handheld_mode); return 0; }
    Result GetVibInfo(IpcCall& c) { c.pop<uint32_t>(); c.push<uint32_t>(1); c.push<uint32_t>(0); return 0; }
    Result SendVib(IpcCall&) { return 0; }
    Result CreateVibList(IpcCall& c) { c.out_object(std::make_shared<IActiveVibrationDeviceList>(proc)); return 0; }
    Result VibPermitted(IpcCall& c) { c.push<uint8_t>(1); return 0; }
    Result SendVibValues(IpcCall&) { return 0; }
};

} // namespace

void register_hid_service(Process& p) {
    p.services["hid"] = [](Process& pr) { return std::make_shared<IHidServer>(pr); };
}

} // namespace nxrt
