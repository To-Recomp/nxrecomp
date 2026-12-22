// nvdrv: device nodes opened by the driver. The run-time provides NVN itself, so only the session
// protocol (Initialize/Open/QueryEvent/Close) is served; any ioctl aborts naming the device and code.
#include "nxrt/service_list.hpp"

namespace nxrt {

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
        cmd(13, "FinishInitialize", &INvDrvServices::FinishInitialize);
        cmd(11, "Ioctl2", &INvDrvServices::Ioctl);
        cmd(12, "Ioctl3", &INvDrvServices::Ioctl);
    }
    Result FinishInitialize(IpcCall&) { return 0; }
    Result Initialize(IpcCall& c) { c.pop<uint32_t>(); c.push<uint32_t>(0); return 0; }
    Result SetClientPid(IpcCall& c) { c.pop<uint64_t>(); c.push<uint32_t>(0); return 0; }
    Result Open(IpcCall& c) {
        BufRef b = c.in_buf(0);
        std::string path;
        if (b) for (uint64_t i = 0; i < b.size && b.p[i]; i++) path.push_back(char(b.p[i]));
        int32_t fd = next_fd_++;
        fds_[fd] = path;
        proc.log("nvdrv", "Open('%s') -> fd %d", path.c_str(), fd);
        c.push<int32_t>(fd); c.push<uint32_t>(0);
        return 0;
    }
    Result Close(IpcCall& c) { int32_t fd = c.pop<int32_t>(); fds_.erase(fd); c.push<uint32_t>(0); return 0; }
    Result QueryEvent(IpcCall& c) {
        int32_t fd = c.pop<int32_t>(); uint32_t id = c.pop<uint32_t>();
        proc.log("nvdrv", "QueryEvent(fd %d '%s', event %u): returning an event that is never signalled", fd, fd_name(fd).c_str(), id);
        c.out_copy_handle(proc.add_handle(proc.new_event()));
        c.push<uint32_t>(0);
        return 0;
    }
    Result Ioctl(IpcCall& c) {
        int32_t fd = c.pop<int32_t>(); uint32_t code = c.pop<uint32_t>();
        proc.fatal("nvdrv ioctl 0x%08x (type '%c' nr 0x%02x dir %u size 0x%x) on fd %d ('%s') is not implemented", code,
                   char((code >> 8) & 0xFF), code & 0xFF, code >> 30, (code >> 16) & 0x3FFF, fd, fd_name(fd).c_str());
    }
private:
    std::string fd_name(int32_t fd) const { auto it = fds_.find(fd); return it == fds_.end() ? "?" : it->second; }
    std::map<int32_t, std::string> fds_;
    int32_t next_fd_ = 1;
};

} // namespace

void register_nvdrv_services(Process& p) {
    p.services["nvdrv"] = [](Process& pr) { return std::make_shared<INvDrvServices>(pr, "nvdrv"); };
    p.services["nvdrv:a"] = [](Process& pr) { return std::make_shared<INvDrvServices>(pr, "nvdrv:a"); };
}

} // namespace nxrt
