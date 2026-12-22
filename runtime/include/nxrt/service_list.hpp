// Factories of the built-in services. Each registers itself in Process::services / named_ports.
#pragma once
#include "nxrt/services.hpp"

namespace nxrt {
void register_sm(Process& p);
}
