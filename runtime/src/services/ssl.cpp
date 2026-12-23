// ssl: the TLS service (nn::ssl). The recompiled program is offline: the library initialises, contexts can be created, but a connection never
// gets established (every connection command that needs the network fails).
#include "nxrt/service_list.hpp"
#include "nxrt/rt.hpp"

namespace nxrt {

namespace {

constexpr Result kNoNetwork = 0x4A0A2;   // any non-zero result keeps clients on their offline path

class ISslConnection : public Interface {
public:
    explicit ISslConnection(Process& p) : Interface(p, "nn::ssl::sf::ISslConnection") {
        for (uint32_t id : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 32u, 33u})
            cmd(id, "Connection", &ISslConnection::Failed);
    }
    Result Failed(IpcCall&) { return kNoNetwork; }
};

class ISslContext : public Interface {
public:
    explicit ISslContext(Process& p) : Interface(p, "nn::ssl::sf::ISslContext") {
        cmd(0, "SetOption", &ISslContext::Nothing);
        cmd(1, "GetOption", &ISslContext::GetOption);
        cmd(2, "CreateConnection", &ISslContext::CreateConnection);
        cmd(3, "GetConnectionCount", &ISslContext::Zero);
        cmd(4, "ImportServerPki", &ISslContext::ImportPki);
        cmd(5, "ImportClientPki", &ISslContext::ImportPki);
        cmd(6, "RemovePki", &ISslContext::Nothing);
        cmd(7, "ImportCrl", &ISslContext::ImportPki);
        cmd(8, "RemoveCrl", &ISslContext::Nothing);
        cmd(9, "ImportClientCertKeyPki", &ISslContext::ImportPki);
        cmd(10, "GeneratePrivateKeyAndCert", &ISslContext::Failed);
    }
    Result Nothing(IpcCall&) { return 0; }
    Result Failed(IpcCall&) { return kNoNetwork; }
    Result Zero(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result GetOption(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result ImportPki(IpcCall& c) { c.push<uint64_t>(1); return 0; }   // certificate id
    Result CreateConnection(IpcCall& c) { c.out_object(std::make_shared<ISslConnection>(proc)); return 0; }
};

class ISslService : public Interface {
public:
    explicit ISslService(Process& p) : Interface(p, "ssl") {
        cmd(0, "CreateContext", &ISslService::CreateContext);
        cmd(1, "GetContextCount", &ISslService::Zero);
        cmd(2, "GetCertificates", &ISslService::Failed);
        cmd(3, "GetCertificateBufSize", &ISslService::Failed);
        cmd(5, "SetInterfaceVersion", &ISslService::Nothing);
        cmd(6, "FlushSessionCache", &ISslService::Nothing);
        cmd(7, "SetDebugOption", &ISslService::Nothing);
        cmd(8, "GetDebugOption", &ISslService::Zero);
    }
    Result CreateContext(IpcCall& c) { c.out_object(std::make_shared<ISslContext>(proc)); return 0; }
    Result Nothing(IpcCall&) { return 0; }
    Result Failed(IpcCall&) { return kNoNetwork; }
    Result Zero(IpcCall& c) { c.push<uint32_t>(0); return 0; }
};

} // namespace

void register_ssl_service(Process& p) {
    p.services["ssl"] = [](Process& pr) { return std::make_shared<ISslService>(pr); };
}

} // namespace nxrt
