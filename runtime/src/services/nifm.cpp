// nifm:u / nifm:a / nifm:s: the network interface manager. The recompiled program has no network: the service answers like a console with
// no connection (no accepted request, no address, request results report that no network is available).
#include "nxrt/service_list.hpp"
#include "nxrt/rt.hpp"

namespace nxrt {

namespace {

constexpr Result kNoConnection = 0x4A0A2;   // any non-zero result keeps clients on their offline path

class IRequest : public Interface {
public:
    explicit IRequest(Process& p) : Interface(p, "nn::nifm::detail::IRequest"), ev0(std::make_shared<KReadableEvent>(p)), ev1(std::make_shared<KReadableEvent>(p)) {
        cmd(0, "GetRequestState", &IRequest::GetRequestState);
        cmd(1, "GetResult", &IRequest::GetResult);
        cmd(2, "GetSystemEventReadableHandles", &IRequest::GetEvents);
        cmd(3, "Cancel", &IRequest::Nothing);
        cmd(4, "Submit", &IRequest::Submit);
        cmd(5, "SetRequirement", &IRequest::Nothing);
        cmd(6, "SetRequirementPreset", &IRequest::Nothing);
        cmd(8, "SetPriority", &IRequest::Nothing);
        cmd(9, "SetNetworkProfileId", &IRequest::Nothing);
        cmd(10, "SetRejectable", &IRequest::Nothing);
        cmd(11, "SetConnectionConfirmationOption", &IRequest::Nothing);
        cmd(12, "SetPersistent", &IRequest::Nothing);
        cmd(13, "SetInstant", &IRequest::Nothing);
        cmd(14, "SetSustainable", &IRequest::Nothing);
        cmd(15, "SetRawPriority", &IRequest::Nothing);
        cmd(16, "SetGreedy", &IRequest::Nothing);
        cmd(17, "SetSharable", &IRequest::Nothing);
        cmd(18, "SetRequirementByRevision", &IRequest::Nothing);
        cmd(19, "GetRequirement", &IRequest::Failed);
        cmd(20, "GetRevision", &IRequest::Revision);
        cmd(21, "GetAppletInfo", &IRequest::Failed);
        cmd(22, "GetAdditionalInfo", &IRequest::Failed);
        cmd(23, "SetKeptInSleep", &IRequest::Nothing);
        cmd(24, "RegisterSocketDescriptor", &IRequest::Nothing);
        cmd(25, "UnregisterSocketDescriptor", &IRequest::Nothing);
    }
    Result GetRequestState(IpcCall& c) { c.push<uint32_t>(1); return 0; }   // Free: not accepted
    Result GetResult(IpcCall&) { return kNoConnection; }
    Result GetEvents(IpcCall& c) {
        c.out_copy_handle(proc.add_handle(ev0));
        c.out_copy_handle(proc.add_handle(ev1));
        return 0;
    }
    Result Submit(IpcCall&) { ev0->signal(); return 0; }   // the request is answered at once (and refused)
    Result Nothing(IpcCall&) { return 0; }
    Result Failed(IpcCall&) { return kNoConnection; }
    Result Revision(IpcCall& c) { c.push<uint32_t>(0); return 0; }

    std::shared_ptr<KReadableEvent> ev0, ev1;
};

class IGeneralService : public Interface {
public:
    explicit IGeneralService(Process& p) : Interface(p, "nn::nifm::detail::IGeneralService") {
        cmd(1, "GetClientId", &IGeneralService::GetClientId);
        cmd(4, "CreateRequest", &IGeneralService::CreateRequest);
        cmd(5, "GetCurrentNetworkProfile", &IGeneralService::Failed);
        cmd(12, "GetCurrentIpAddress", &IGeneralService::Failed);
        cmd(15, "GetCurrentIpConfigInfo", &IGeneralService::Failed);
        cmd(18, "GetInternetConnectionStatus", &IGeneralService::Status);
        cmd(21, "IsAnyInternetRequestAccepted", &IGeneralService::False);
        cmd(22, "IsAnyForegroundRequestAccepted", &IGeneralService::False);
    }
    Result GetClientId(IpcCall& c) { c.push<uint64_t>(1); return 0; }
    Result CreateRequest(IpcCall& c) { c.out_object(std::make_shared<IRequest>(proc)); return 0; }
    Result Failed(IpcCall&) { return kNoConnection; }
    Result Status(IpcCall& c) { c.push<uint8_t>(0); c.push<uint8_t>(0); c.push<uint8_t>(0); return 0; }   // no interface, not connected
    Result False(IpcCall& c) { c.push<uint8_t>(0); return 0; }
};

class IStaticService : public Interface {
public:
    IStaticService(Process& p, const char* name) : Interface(p, name) {
        cmd(4, "CreateGeneralServiceOld", &IStaticService::Create);
        cmd(5, "CreateGeneralService", &IStaticService::Create);
    }
    Result Create(IpcCall& c) { c.out_object(std::make_shared<IGeneralService>(proc)); return 0; }
};

} // namespace

void register_nifm_service(Process& p) {
    p.services["nifm:u"] = [](Process& pr) { return std::make_shared<IStaticService>(pr, "nifm:u"); };
    p.services["nifm:a"] = [](Process& pr) { return std::make_shared<IStaticService>(pr, "nifm:a"); };
    p.services["nifm:s"] = [](Process& pr) { return std::make_shared<IStaticService>(pr, "nifm:s"); };
}

} // namespace nxrt
