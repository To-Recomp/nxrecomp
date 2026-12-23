// bsd:u / bsd:s / bsd:a: the BSD socket service (nn::socket). The recompiled program runs without a network: the client registers, every
// socket call then fails the way a console with no connection does (ret -1, errno ENETDOWN), which is what games already handle.
#include "nxrt/service_list.hpp"
#include "nxrt/rt.hpp"

namespace nxrt {

namespace {

constexpr int32_t kEnetDown = 50;   // BSD errno

class IBsd : public Interface {
public:
    IBsd(Process& p, const char* name) : Interface(p, name) {
        cmd(0, "RegisterClient", &IBsd::RegisterClient);
        cmd(1, "StartMonitoring", &IBsd::StartMonitoring);
        static const char* const names[] = {
            "Socket", "SocketExempt", "Open", "Select", "Poll", "Sysctl", "Recv", "RecvFrom", "Send", "SendTo", "Accept", "Bind", "Connect",
            "GetPeerName", "GetSockName", "GetSockOpt", "Listen", "Ioctl", "Fcntl", "SetSockOpt", "Shutdown", "ShutdownAllSockets", "Write",
            "Read", "Close", "DuplicateSocket"};
        for (uint32_t i = 0; i < sizeof names / sizeof *names; i++) cmd(2 + i, names[i], &IBsd::Failed);
        cmd(29, "GetResourceStatistics", &IBsd::Failed);
        cmd(30, "RecvMMsg", &IBsd::Failed);
        cmd(31, "SendMMsg", &IBsd::Failed);
    }

    Result RegisterClient(IpcCall& c) {
        c.push<uint32_t>(0);   // the client's id
        return 0;
    }
    Result StartMonitoring(IpcCall&) { return 0; }
    Result Failed(IpcCall& c) {
        c.push<int32_t>(-1);
        c.push<int32_t>(kEnetDown);
        return 0;
    }
};

} // namespace

void register_bsd_service(Process& p) {
    p.services["bsd:u"] = [](Process& pr) { return std::make_shared<IBsd>(pr, "bsd:u"); };
    p.services["bsd:s"] = [](Process& pr) { return std::make_shared<IBsd>(pr, "bsd:s"); };
    p.services["bsd:a"] = [](Process& pr) { return std::make_shared<IBsd>(pr, "bsd:a"); };
}

} // namespace nxrt
