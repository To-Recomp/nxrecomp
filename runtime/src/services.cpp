#include "nxrt/service_list.hpp"

namespace nxrt {
void services_register_all(Process& p) { register_sm(p); }
}
