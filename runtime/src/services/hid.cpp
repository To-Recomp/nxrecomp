// hid: shared memory fed from the host input back end (plus scripted presses), npad configuration commands.
//
// Layout (libnx HidSharedMemory / switchbrew "HID Shared Memory"): 0x40000 bytes; npad entries start at 0x9A00 with
// a stride of 0x5000 (players 1-8, handheld, other). HidNpadInternalState: style set u32 @0x00, joy assignment mode
// u32 @0x04 (0 dual), full key colour (0xC) @0x08, joy colour (0x14) @0x14, then the lifos: FullKey @0x28, Handheld
// @0x378, JoyDual @0x6C8, JoyLeft @0xA18, JoyRight @0xD68 (each 0x350 bytes). A lifo is {u64 timestamp, u64 buffer
// count (17), u64 tail index, u64 count (at most 16)} followed by 17 entries {u64 sampling number, u64 sampling
// number, u64 buttons, s32 lx, ly, rx, ry, u32 attributes, u32 reserved} (0x30 bytes). A write advances the tail
// by one (mod 17) and the count saturates at 16, as in Ryujinx's RingLifo. Not written (zero, unverified): colours,
// device type, system properties, battery, six-axis lifos.
//
// SDK 18 reads the joy hold type from shared memory (nn::hid::GetNpadJoyHoldType aborts with result 0x58cca without it): a record at 0x3E200
// {u32 hold type @8, u8 valid = 1 @0xC}, kept in step with SetNpadJoyHoldType. Layout read from the SDK's accessor; not verified on a console.
#include "nxrt/service_list.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace nxrt {

namespace {

constexpr uint64_t kJoyHoldRecord = 0x3E200;
constexpr uint64_t kShmSize = 0x40000, kNpadBase = 0x9A00, kNpadStride = 0x5000, kLifoSize = 0x350;
constexpr uint64_t kLifoOffset[] = {0x28 /*FullKey*/, 0x378 /*Handheld*/, 0x6C8 /*JoyDual*/, 0xA18 /*JoyLeft*/, 0xD68 /*JoyRight*/};
enum : uint32_t { STYLE_FullKey = 1, STYLE_Handheld = 2, STYLE_JoyDual = 4, STYLE_JoyLeft = 8, STYLE_JoyRight = 16 };
enum : uint32_t { ATTR_Connected = 1, ATTR_Wired = 2, ATTR_LeftConnected = 4, ATTR_LeftWired = 8, ATTR_RightConnected = 16, ATTR_RightWired = 32 };

struct HidState {
    explicit HidState(Process& p) : proc(p), shm(std::make_shared<KSharedMemory>(p, kShmSize)) {
        input = p.host ? p.host->make_input() : nullptr;
        style_event = p.new_event();
        set_hold_record(0);
        th = std::thread([this] { run(); });
    }
    ~HidState() { stop = true; if (th.joinable()) th.join(); }
    void set_hold_record(uint64_t type) {
        uint8_t r[0x10] = {};
        uint32_t t = uint32_t(type);
        std::memcpy(r + 8, &t, 4); r[0xC] = 1;
        shm->write(kJoyHoldRecord, r, sizeof r);
    }
    // --control <file>: lines appended to the file while the game runs become scripted inputs that start now.
    void poll_control() {
        std::ifstream f(proc.cfg.control_file, std::ios::binary);
        if (!f) return;
        f.seekg(0, std::ios::end); std::streamoff end = f.tellg();
        if (end < ctl_off) ctl_off = 0;
        if (end == ctl_off) return;
        std::string data(size_t(end - ctl_off), '\0');
        f.seekg(ctl_off); f.read(data.data(), std::streamsize(data.size()));
        size_t used = data.rfind('\n');
        if (used == std::string::npos) return;                      // an unfinished line waits for its end
        ctl_off += std::streamoff(used + 1);
        // A Windows shell redirect writes UTF-16 with a byte order mark: keep the ASCII characters only.
        std::string text; for (size_t i = 0; i <= used; i++) { unsigned char c = (unsigned char)data[i]; if (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7F)) text.push_back(char(c)); }
        std::istringstream lines(text); std::string line;
        while (std::getline(lines, line)) {
            std::istringstream is(line); std::string cmd; is >> cmd;
            ScriptedInput si; si.at = pad_time();
            // An optional last number is the absolute time (frame number with --pad-clock frames) the input starts at: a driver that reads the
            // game's pictures schedules a little ahead, and the same inputs replay exactly as --press/--stick on a machine it cannot drive.
            if (cmd == "press") { std::string b; if (is >> b >> si.hold && pad_button_bit(b, si.buttons)) { double at; if (is >> at) si.at = at; proc.cfg.scripted_input.push_back(si); } }
            else if (cmd == "stick") { double x, y; if (is >> x >> y >> si.hold) { si.has_stick = true; si.lx = int(x * 32767); si.ly = int(y * 32767); double at; if (is >> at) si.at = at; proc.cfg.scripted_input.push_back(si); } }
        }
    }
    double pad_time() const { return proc.cfg.pad_clock_frames ? double(proc.frames.load()) : double(proc.ns_since_start()) / 1e9; }
    std::streamoff ctl_off = -1;
    void run() {
        auto next = std::chrono::steady_clock::now();
        int tick = 0;
        while (!stop) {
            if (!proc.cfg.control_file.empty() && tick++ % 6 == 0) {
                if (ctl_off < 0) { std::ifstream f(proc.cfg.control_file, std::ios::binary | std::ios::ate); ctl_off = f ? std::streamoff(f.tellg()) : 0; }   // only lines added after the start count
                poll_control();
            }
            if (active) update();
            next += proc.real_us(16667);
            std::this_thread::sleep_until(next);
        }
    }
    // Pad state at this moment: the host back end plus the scripted presses/sticks of the configuration.
    PadState sample() {
        PadState pad = input ? input->poll() : PadState{};
        // A console always has a controller (the attached Joy-Cons): without one the game pauses with a "controller
        // disconnected" box, so the pad is reported connected even when the host has none (buttons then read as released).
        pad.connected = true;
        double t = pad_time();
        for (const auto& s : proc.cfg.scripted_input) {
            if (t < s.at || t >= s.at + s.hold) continue;
            pad.connected = true; pad.buttons |= s.buttons;
            if (s.has_stick) { pad.lx = s.lx; pad.ly = s.ly; pad.rx = s.rx; pad.ry = s.ry; }
        }
        return pad;
    }
    uint32_t chosen_style() const {
        uint32_t sup = style_set.load() ? style_set.load() : uint32_t(STYLE_FullKey);
        if (sup & STYLE_FullKey) return STYLE_FullKey;
        if (sup & STYLE_JoyDual) return STYLE_JoyDual;
        if (sup & STYLE_Handheld) return STYLE_Handheld;
        if (sup & STYLE_JoyLeft) return STYLE_JoyLeft;
        return STYLE_JoyRight;
    }
    static int lifo_index(uint32_t style) {
        switch (style) { case STYLE_FullKey: return 0; case STYLE_Handheld: return 1; case STYLE_JoyDual: return 2; case STYLE_JoyLeft: return 3; default: return 4; }
    }
    // Append one sample to a lifo (entry first, header after, so readers always see a complete entry).
    void push_lifo(uint64_t lifo, const PadState& pad, uint32_t attrs, uint64_t& tail_, uint64_t& count_, uint64_t& sampling_) {
        tail_ = (tail_ + 1) % 17;
        if (count_ < 16) count_++;
        sampling_++;
        uint8_t e[0x30] = {};
        // The first word is the entry's atomic counter: a reader retries while it is odd (a writer is inside the entry) or changes under it, so a finished
        // entry carries an even value (SDK 18 spins forever on an odd one); the second word is the state's own sampling number, consecutive entry to entry.
        uint64_t seq = sampling_ * 2;
        std::memcpy(e, &seq, 8); std::memcpy(e + 8, &sampling_, 8);
        std::memcpy(e + 16, &pad.buttons, 8);
        std::memcpy(e + 24, &pad.lx, 4); std::memcpy(e + 28, &pad.ly, 4); std::memcpy(e + 32, &pad.rx, 4); std::memcpy(e + 36, &pad.ry, 4);
        std::memcpy(e + 40, &attrs, 4);
        shm->write(lifo + 0x20 + tail_ * 0x30, e, sizeof e);
        uint8_t h[0x20] = {};
        uint64_t ts = proc.tick(), bc = 17;
        std::memcpy(h, &ts, 8); std::memcpy(h + 8, &bc, 8); std::memcpy(h + 16, &tail_, 8); std::memcpy(h + 24, &count_, 8);
        shm->write(lifo, h, sizeof h);
    }
    void update() {
        PadState pad = sample();
        // One controller, visible under every id the game may poll: player 1 (index 0) with the style the game supports
        // (FullKey > JoyDual > Handheld...), and the handheld slot (index 8) as Handheld. All lifos of an entry carry the
        // same samples so whichever style the input library reads sees the pad.
        uint32_t sup = style_set.load() ? style_set.load() : uint32_t(STYLE_FullKey);
        uint32_t main_style = chosen_style();
        for (int slot : {0, 8}) {
            uint64_t base = kNpadBase + uint64_t(slot) * kNpadStride;
            uint32_t st = slot == 8 ? (sup & STYLE_Handheld) : main_style;
            if (!st) continue;
            uint8_t hdr0[8]; uint32_t assign = 0;
            std::memcpy(hdr0, &st, 4); std::memcpy(hdr0 + 4, &assign, 4);
            shm->write(base, hdr0, 8);
            for (int li = 0; li < 5; li++) {
                uint32_t this_style = 1u << li;
                uint32_t attrs = this_style == STYLE_JoyDual ? (ATTR_Connected | ATTR_LeftConnected | ATTR_RightConnected) : (ATTR_Connected | ATTR_Wired);
                push_lifo(base + kLifoOffset[li], pad, attrs, tails[slot][li], counts[slot][li], samplings[slot][li]);
            }
        }
    }
    uint64_t tails[9][5] = {}, counts[9][5] = {}, samplings[9][5] = {};
    Process& proc;
    std::shared_ptr<KSharedMemory> shm;
    std::unique_ptr<HostInput> input;
    std::shared_ptr<KReadableEvent> style_event;
    std::atomic<bool> stop{false}, active{false};
    std::atomic<uint32_t> style_set{0};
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
        cmd(1000, "SetNpadCommunicationMode", &IHidServer::Ignore);
        cmd(1001, "GetNpadCommunicationMode", &IHidServer::CommMode);
        cmd(1002, "SetTouchScreenConfiguration", &IHidServer::Ignore);
        cmd(1003, "IsFirmwareUpdateNeededForNotification", &IHidServer::NoUpdate);
        cmd(1004, "SetTouchScreenResolution", &IHidServer::Ignore);
    }
    HidState& st;
    Result Ignore(IpcCall&) { return 0; }                                      // settings that only matter to a real touch/pad stack
    Result CommMode(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result NoUpdate(IpcCall& c) { c.push<uint8_t>(0); return 0; }
    Result CreateAppletResource(IpcCall& c) { c.pop<uint64_t>(); c.out_object(std::make_shared<IAppletResource>(proc)); return 0; }
    Result Aruid(IpcCall& c) { c.pop<uint64_t>(); return 0; }
    Result SetStyle(IpcCall& c) { uint32_t s = c.pop<uint32_t>(); c.pop<uint64_t>(); st.style_set = s; proc.log("hid", "SetSupportedNpadStyleSet 0x%x", s); st.style_event->signal(); return 0; }
    Result GetStyle(IpcCall& c) { c.pop<uint64_t>(); c.push<uint32_t>(st.style_set); return 0; }
    Result SetIdTypes(IpcCall& c) {
        c.pop<uint64_t>();
        BufRef b = c.in_buf(0);
        std::string ids; for (uint64_t i = 0; b && i + 4 <= b.size; i += 4) { uint32_t v; std::memcpy(&v, b.p + i, 4); char t[16]; std::snprintf(t, sizeof t, " 0x%x", v); ids += t; }
        proc.log("hid", "SetSupportedNpadIdType:%s", ids.c_str());
        return 0;
    }
    Result ActivateNpad(IpcCall& c) { c.pop<uint64_t>(); st.active = true; st.style_event->signal(); return 0; }
    Result ActivateRev(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); st.active = true; st.style_event->signal(); return 0; }
    Result AcquireStyleEvent(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); c.pop<uint64_t>(); c.out_copy_handle(proc.add_handle(st.style_event)); return 0; }
    Result Dispose(IpcCall& c) { c.pop<uint32_t>(); c.pop<uint64_t>(); return 0; }
    Result GetLed(IpcCall& c) { c.pop<uint32_t>(); c.push<uint64_t>(1); return 0; }     // player 1 LED pattern
    Result SetHold(IpcCall& c) { c.pop<uint64_t>(); st.hold_type = c.pop<uint64_t>(); st.set_hold_record(st.hold_type); return 0; }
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
