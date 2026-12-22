// main.npdm (META + ACI0) parser: process parameters, service access list, kernel capabilities.
#pragma once
#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt {

struct NpdmService { std::string name; bool is_server = false; };

struct NpdmInfo {
    std::string name;                 // process name (META)
    uint64_t title_id = 0;            // ACI0 program id
    bool is_64bit = true;
    uint32_t address_space = 3;       // META flags bits 1..3: 0 32-bit,1 36-bit,2 32-bit no map,3 39-bit
    uint32_t main_thread_priority = 44;
    uint32_t default_core = 0;
    uint32_t system_resource_size = 0;
    uint32_t main_stack_size = 0x100000;
    uint32_t version = 0;
    std::vector<NpdmService> services;
    std::vector<uint32_t> kernel_caps;  // raw capability words
    // decoded capabilities (defaults apply when the descriptor is absent)
    uint32_t prio_min = 0, prio_max = 63;        // numerically lowest/highest allowed priority
    uint32_t core_min = 0, core_max = 3;
    std::bitset<128> svc_mask;
    uint32_t handle_table_size = 0x200;
    uint32_t kernel_major = 0, kernel_minor = 0;
    uint32_t program_type = 0;
    bool debug_allowed = false;
    bool has_service(const std::string& n) const;
    uint64_t core_mask() const;
    uint64_t priority_mask() const;
};

bool parse_npdm(const std::vector<uint8_t>& data, NpdmInfo& out, std::string& err);
bool read_npdm(const std::string& path, NpdmInfo& out, std::string& err);

} // namespace nxrt
