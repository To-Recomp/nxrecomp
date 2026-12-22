#include "nxrt/service_list.hpp"

namespace nxrt {
void services_register_all(Process& p) { register_sm(p); register_system_services(p); register_applet_services(p); register_fs_service(p); }
}
