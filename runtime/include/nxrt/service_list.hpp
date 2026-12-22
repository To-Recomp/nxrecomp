// Factories of the built-in services. Each registers itself in Process::services / named_ports.
#pragma once
#include "nxrt/services.hpp"

namespace nxrt {
void register_sm(Process& p);
void register_fs_service(Process& p);        // fsp-srv
void register_applet_services(Process& p);   // appletOE appletAE
void register_system_services(Process& p);   // lm set apm time:u pctl acc:u0 csrng
}
