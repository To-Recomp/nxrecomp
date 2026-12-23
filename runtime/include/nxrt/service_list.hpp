// Factories of the built-in services. Each registers itself in Process::services / named_ports.
#pragma once
#include "nxrt/services.hpp"

namespace nxrt {
void register_sm(Process& p);
void register_audio_services(Process& p);    // audout:u audren:u
void register_vi_services(Process& p);       // vi:u
void register_nvdrv_services(Process& p);    // nvdrv nvdrv:a
void register_hid_service(Process& p);       // hid
void register_fs_service(Process& p);        // fsp-srv
void register_ro_service(Process& p);        // ldr:ro (plugins, NRO)
void register_bsd_service(Process& p);       // bsd:u bsd:s bsd:a (sockets: no network)
void register_nifm_service(Process& p);      // nifm:u nifm:a nifm:s (network manager: offline)
void register_ssl_service(Process& p);       // ssl (TLS: offline)
void register_applet_services(Process& p);   // appletOE appletAE
void register_system_services(Process& p);   // lm set apm time:u pctl acc:u0 csrng
}
