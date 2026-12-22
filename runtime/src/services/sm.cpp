// sm: service manager. GetService hands out sessions of every registered HLE service.
#include "nxrt/service_list.hpp"
#include <algorithm>

namespace nxrt {

namespace {
class ISm : public Interface {
public:
    explicit ISm(Process& p) : Interface(p, "sm:") {
        cmd(0, "Initialize", &ISm::Initialize);
        cmd(1, "GetService", &ISm::GetService);
        cmd(2, "RegisterService", &ISm::RegisterService);
        cmd(3, "UnregisterService", &ISm::Unregister);
    }
    Result Initialize(IpcCall& c) {
        if (!c.has_pid()) proc.fatal("sm: Initialize without a process id descriptor");
        initialized_ = true;
        return 0;
    }
    Result GetService(IpcCall& c) {
        if (!initialized_) return 0x415;      // sm::ResultNotInitialized
        char name[9] = {};
        uint64_t raw = c.pop<uint64_t>();
        std::memcpy(name, &raw, 8);
        std::string n(name);
        // sm refuses names outside the service access list of main.npdm (the SDK probes e.g. pctl:s, pctl:r, pctl
        // and falls back to the allowed one): ResultNotAllowed.
        if (!proc.npdm.services.empty() && !proc.npdm.has_service(n) && n != "vi:m") {
            if (proc.cfg.log_services) proc.log("sm", "GetService('%s') refused: not in the access list of main.npdm", n.c_str());
            return 0x1015;
        }
        auto it = proc.services.find(n);
        if (it == proc.services.end())
            proc.fatal("guest requested service '%s' through sm:GetService, which is not implemented", n.c_str());
        if (proc.cfg.log_services) proc.log("ipc", "sm: GetService('%s')", n.c_str());
        c.out_object(it->second(proc));
        return 0;
    }
    Result RegisterService(IpcCall& c) {
        char name[9] = {};
        uint64_t raw = c.pop<uint64_t>();
        std::memcpy(name, &raw, 8);
        proc.fatal("guest tried to register the service '%s' with sm:RegisterService: guest-hosted services are not implemented", name);
    }
    Result Unregister(IpcCall&) { proc.fatal("sm: UnregisterService is not implemented"); }
private:
    bool initialized_ = false;
};
}

void register_sm(Process& p) {
    p.named_ports["sm:"] = [](Process& pr) { return std::make_shared<ISm>(pr); };
}

} // namespace nxrt
