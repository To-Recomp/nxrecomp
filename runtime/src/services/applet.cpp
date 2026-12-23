// appletOE / appletAE: application proxy (focus, operation mode, self controller, functions).
#include "nxrt/service_list.hpp"

namespace nxrt {

namespace {

// AppletMessage values (libnx)
enum : uint32_t { MSG_ExitRequested = 4, MSG_FocusStateChanged = 15, MSG_OperationModeChanged = 30, MSG_PerformanceModeChanged = 31 };

// State shared by every proxy object of the process.
struct AppletState {
    explicit AppletState(Process& p) : message_event(p.new_event()) {
        for (auto& ev : misc_events) ev = p.new_event();
        // the first message a freshly launched application receives (like the real applet manager)
        messages.push_back(MSG_FocusStateChanged);
        message_event->signal();
    }
    std::mutex mtx;
    std::shared_ptr<KReadableEvent> message_event;
    std::deque<uint32_t> messages;
    uint8_t focus = 1;            // 1 = in focus
    uint8_t operation_mode = 1;   // 0 handheld, 1 docked
    std::shared_ptr<KReadableEvent> misc_events[4];
};
AppletState& state(Process& p) { return p.ext<AppletState>("applet"); }

class ICommonStateGetter : public Interface {
public:
    explicit ICommonStateGetter(Process& p) : Interface(p, "nn::am::service::ICommonStateGetter"), st(state(p)) {
        cmd(0, "GetEventHandle", &ICommonStateGetter::GetEventHandle);
        cmd(1, "ReceiveMessage", &ICommonStateGetter::ReceiveMessage);
        cmd(5, "GetOperationMode", &ICommonStateGetter::GetOperationMode);
        cmd(6, "GetPerformanceMode", &ICommonStateGetter::GetPerformanceMode);
        cmd(8, "GetBootMode", &ICommonStateGetter::GetBootMode);
        cmd(9, "GetCurrentFocusState", &ICommonStateGetter::GetFocus);
        cmd(66, "SetCpuBoostMode", &ICommonStateGetter::Nop);
        cmd(900, "SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled", &ICommonStateGetter::Nop);
        cmd(60, "GetDefaultDisplayResolution", &ICommonStateGetter::GetResolution);
        cmd(61, "GetDefaultDisplayResolutionChangeEvent", &ICommonStateGetter::GetResolutionEvent);
    }
    AppletState& st;
    Result Nop(IpcCall&) { return 0; }
    Result GetEventHandle(IpcCall& c) { c.out_copy_handle(proc.add_handle(st.message_event)); return 0; }
    Result ReceiveMessage(IpcCall& c) {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (st.messages.empty()) return 0x680;          // am: no message
        c.push<uint32_t>(st.messages.front()); st.messages.pop_front();
        if (st.messages.empty()) st.message_event->clear();
        return 0;
    }
    Result GetOperationMode(IpcCall& c) { c.push<uint8_t>(st.operation_mode); return 0; }
    Result GetPerformanceMode(IpcCall& c) { c.push<uint32_t>(st.operation_mode ? 1 : 0); return 0; }
    Result GetBootMode(IpcCall& c) { c.push<uint8_t>(0); return 0; }
    Result GetFocus(IpcCall& c) { c.push<uint8_t>(st.focus); return 0; }
    Result GetResolution(IpcCall& c) { c.push<int32_t>(1920); c.push<int32_t>(1080); return 0; }
    Result GetResolutionEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(st.misc_events[0])); return 0; }
};

class ISelfController : public Interface {
public:
    explicit ISelfController(Process& p) : Interface(p, "nn::am::service::ISelfController"), st(state(p)) {
        cmd(0, "Exit", &ISelfController::Exit);
        cmd(1, "LockExit", &ISelfController::Nop);
        cmd(2, "UnlockExit", &ISelfController::Nop);
        cmd(3, "EnterFatalSection", &ISelfController::Nop);
        cmd(4, "LeaveFatalSection", &ISelfController::Nop);
        cmd(9, "GetLibraryAppletLaunchableEvent", &ISelfController::GetLaunchableEvent);
        cmd(10, "SetScreenShotPermission", &ISelfController::Nop);
        cmd(11, "SetOperationModeChangedNotification", &ISelfController::Nop);
        cmd(12, "SetPerformanceModeChangedNotification", &ISelfController::Nop);
        cmd(13, "SetFocusHandlingMode", &ISelfController::Nop);
        cmd(14, "SetRestartMessageEnabled", &ISelfController::Nop);
        cmd(16, "SetOutOfFocusSuspendingEnabled", &ISelfController::Nop);
        cmd(40, "CreateManagedDisplayLayer", &ISelfController::CreateLayer);
        cmd(19, "SetScreenShotImageOrientation", &ISelfController::Nop);
        cmd(44, "CreateManagedDisplaySeparableLayer", &ISelfController::CreateSeparableLayer);
        cmd(50, "SetHandlesRequestToDisplay", &ISelfController::Nop);
        cmd(62, "SetIdleTimeDetectionExtension", &ISelfController::Nop);
        cmd(63, "GetIdleTimeDetectionExtension", &ISelfController::GetIdle);
        cmd(91, "GetAccumulatedSuspendedTickChangedEvent", &ISelfController::GetTickEvent);
    }
    AppletState& st;
    Result Nop(IpcCall&) { return 0; }
    Result Exit(IpcCall&) { proc.request_exit(0); throw ProcessExit{0}; }
    Result GetLaunchableEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(st.misc_events[1])); return 0; }
    Result CreateLayer(IpcCall& c) { c.push<uint64_t>(1); return 0; }          // managed layer id (see vi)
    Result CreateSeparableLayer(IpcCall& c) { c.push<uint64_t>(1); c.push<uint64_t>(2); return 0; }   // display layer, recording layer
    Result GetIdle(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result GetTickEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(st.misc_events[2])); return 0; }
};

class IWindowController : public Interface {
public:
    explicit IWindowController(Process& p) : Interface(p, "nn::am::service::IWindowController") {
        cmd(1, "GetAppletResourceUserId", &IWindowController::GetAruid);
        cmd(10, "AcquireForegroundRights", &IWindowController::Nop);
    }
    Result GetAruid(IpcCall& c) { c.push<uint64_t>(0x50); return 0; }
    Result Nop(IpcCall&) { return 0; }
};

class IAudioController : public Interface {
public:
    explicit IAudioController(Process& p) : Interface(p, "nn::am::service::IAudioController") {
        cmd(0, "SetExpectedMasterVolume", &IAudioController::Nop);
        cmd(1, "GetMainAppletExpectedMasterVolume", &IAudioController::Vol);
        cmd(2, "GetLibraryAppletExpectedMasterVolume", &IAudioController::Vol);
        cmd(3, "ChangeMainAppletMasterVolume", &IAudioController::Nop);
        cmd(4, "SetTransparentVolumeRate", &IAudioController::Nop);
    }
    Result Nop(IpcCall&) { return 0; }
    Result Vol(IpcCall& c) { c.push<float>(1.0f); return 0; }
};

class IDisplayController : public Interface {
public:
    explicit IDisplayController(Process& p) : Interface(p, "nn::am::service::IDisplayController") {}
};

class IDebugFunctions : public Interface {   // debug-only commands: none are implemented, first use aborts naming it
public:
    explicit IDebugFunctions(Process& p) : Interface(p, "nn::am::service::IDebugFunctions") {}
};

class ILibraryAppletCreator : public Interface {
public:
    explicit ILibraryAppletCreator(Process& p) : Interface(p, "nn::am::service::ILibraryAppletCreator") {
        cmd(1, "TerminateAllLibraryApplets", &ILibraryAppletCreator::Nop);
        cmd(2, "AreAnyLibraryAppletsLeft", &ILibraryAppletCreator::AnyLeft);
    }
    Result Nop(IpcCall&) { return 0; }
    Result AnyLeft(IpcCall& c) { c.push<uint8_t>(0); return 0; }
};

// nn::am::service::IStorage / IStorageAccessor over a byte vector.
class IStorageAccessor : public Interface {
public:
    IStorageAccessor(Process& p, std::shared_ptr<std::vector<uint8_t>> d) : Interface(p, "nn::am::service::IStorageAccessor"), data_(std::move(d)) {
        cmd(0, "GetSize", &IStorageAccessor::GetSize);
        cmd(10, "Write", &IStorageAccessor::Write);
        cmd(11, "Read", &IStorageAccessor::Read);
    }
    Result GetSize(IpcCall& c) { c.push<int64_t>(int64_t(data_->size())); return 0; }
    Result Write(IpcCall& c) {
        int64_t off = c.pop<int64_t>(); BufRef b = c.in_buf(0);
        if (off < 0 || !b || uint64_t(off) + b.size > data_->size()) return 0x1B80;     // out of range
        std::memcpy(data_->data() + off, b.p, size_t(b.size)); return 0;
    }
    Result Read(IpcCall& c) {
        int64_t off = c.pop<int64_t>(); BufRef b = c.out_buf(0);
        if (off < 0 || !b || uint64_t(off) + b.size > data_->size()) return 0x1B80;
        std::memcpy(b.p, data_->data() + off, size_t(b.size)); return 0;
    }
private:
    std::shared_ptr<std::vector<uint8_t>> data_;
};
class IStorage : public Interface {
public:
    IStorage(Process& p, std::vector<uint8_t> d) : Interface(p, "nn::am::service::IStorage"), data_(std::make_shared<std::vector<uint8_t>>(std::move(d))) {
        cmd(0, "Open", &IStorage::Open);
    }
    Result Open(IpcCall& c) { c.out_object(std::make_shared<IStorageAccessor>(proc, data_)); return 0; }
private:
    std::shared_ptr<std::vector<uint8_t>> data_;
};

class IApplicationFunctions : public Interface {
public:
    explicit IApplicationFunctions(Process& p) : Interface(p, "nn::am::service::IApplicationFunctions") {
        cmd(1, "PopLaunchParameter", &IApplicationFunctions::PopLaunchParameter);
        cmd(20, "EnsureSaveData", &IApplicationFunctions::EnsureSaveData);
        cmd(21, "GetDesiredLanguage", &IApplicationFunctions::GetDesiredLanguage);
        cmd(22, "SetTerminateResult", &IApplicationFunctions::Nop);
        cmd(23, "GetDisplayVersion", &IApplicationFunctions::GetDisplayVersion);
        cmd(30, "BeginBlockingHomeButtonShortAndLongPressed", &IApplicationFunctions::Nop);
        cmd(31, "EndBlockingHomeButtonShortAndLongPressed", &IApplicationFunctions::Nop);
        cmd(32, "BeginBlockingHomeButton", &IApplicationFunctions::Nop);
        cmd(33, "EndBlockingHomeButton", &IApplicationFunctions::Nop);
        cmd(40, "NotifyRunning", &IApplicationFunctions::NotifyRunning);
        cmd(50, "GetPseudoDeviceId", &IApplicationFunctions::GetPseudoDeviceId);
        cmd(66, "InitializeGamePlayRecording", &IApplicationFunctions::Nop);
        cmd(67, "SetGamePlayRecordingState", &IApplicationFunctions::Nop);
        cmd(90, "EnableApplicationCrashReport", &IApplicationFunctions::Nop);
        cmd(130, "GetGpuErrorDetectedSystemEvent", &IApplicationFunctions::GetGpuEvent);
        cmd(210, "Unknown210", &IApplicationFunctions::GetGpuEvent);   // answers with an event handle; the name is not documented
    }
    Result Nop(IpcCall&) { return 0; }
    // Launch parameters of a title started from the home menu: kind 2 = the pre-selected user (magic, selected flag, uid);
    // every other channel is empty.
    Result PopLaunchParameter(IpcCall& c) {
        uint32_t kind = c.pop<uint32_t>();
        if (kind != 2) return 0x280;                       // am: no data in this channel
        std::vector<uint8_t> d(0x88, 0);
        uint32_t magic = 0xC79497CA, sel = 1;
        std::memcpy(d.data(), &magic, 4); std::memcpy(d.data() + 4, &sel, 4);
        d[8] = 0x01; d[16] = 0x02;                         // the single account (see acc:u0)
        c.out_object(std::make_shared<IStorage>(proc, std::move(d)));
        return 0;
    }
    Result EnsureSaveData(IpcCall& c) { for (int i = 0; i < 16; i++) c.pop<uint8_t>(); c.push<int64_t>(0); return 0; }   // save data directories are created on open
    Result GetDesiredLanguage(IpcCall& c) {
        static const char* codes[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
        uint64_t v = 0; const char* s = codes[proc.cfg.language]; std::memcpy(&v, s, std::strlen(s));
        c.push<uint64_t>(v); return 0;
    }
    Result GetDisplayVersion(IpcCall& c) { char v[16] = "1.0.0"; c.push_bytes(v, 16); return 0; }
    Result NotifyRunning(IpcCall& c) { c.push<uint8_t>(1); return 0; }
    Result GetPseudoDeviceId(IpcCall& c) { uint8_t id[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 1, 2, 3, 4, 5, 6, 7, 8}; c.push_bytes(id, 16); return 0; }
    Result GetGpuEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(proc.new_event())); return 0; }
};

class IApplicationProxy : public Interface {
public:
    explicit IApplicationProxy(Process& p) : Interface(p, "nn::am::service::IApplicationProxy") {
        cmd(0, "GetCommonStateGetter", &IApplicationProxy::A<ICommonStateGetter>);
        cmd(1, "GetSelfController", &IApplicationProxy::A<ISelfController>);
        cmd(2, "GetWindowController", &IApplicationProxy::A<IWindowController>);
        cmd(3, "GetAudioController", &IApplicationProxy::A<IAudioController>);
        cmd(4, "GetDisplayController", &IApplicationProxy::A<IDisplayController>);
        cmd(11, "GetLibraryAppletCreator", &IApplicationProxy::A<ILibraryAppletCreator>);
        cmd(1000, "GetDebugFunctions", &IApplicationProxy::A<IDebugFunctions>);
        cmd(20, "GetApplicationFunctions", &IApplicationProxy::A<IApplicationFunctions>);
    }
    template <class T> Result A(IpcCall& c) { c.out_object(std::make_shared<T>(proc)); return 0; }
};

class IApplicationProxyService : public Interface {
public:
    explicit IApplicationProxyService(Process& p, const char* nm) : Interface(p, nm) { cmd(0, "OpenApplicationProxy", &IApplicationProxyService::Open); }
    Result Open(IpcCall& c) { c.out_object(std::make_shared<IApplicationProxy>(proc)); return 0; }
};

} // namespace

void register_applet_services(Process& p) {
    p.services["appletOE"] = [](Process& pr) { return std::make_shared<IApplicationProxyService>(pr, "appletOE"); };
    p.services["appletAE"] = [](Process& pr) { return std::make_shared<IApplicationProxyService>(pr, "appletAE"); };
}

} // namespace nxrt
