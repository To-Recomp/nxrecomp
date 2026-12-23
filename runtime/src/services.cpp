#include "nxrt/service_list.hpp"

namespace nxrt {
void services_register_all(Process& p) { register_sm(p); register_system_services(p); register_applet_services(p); register_fs_service(p); register_ro_service(p); register_bsd_service(p); register_nifm_service(p); register_ssl_service(p); register_hid_service(p); register_vi_services(p); register_nvdrv_services(p); register_audio_services(p); }
}
