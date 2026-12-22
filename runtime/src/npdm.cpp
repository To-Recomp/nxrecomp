#include "nxrt/npdm.hpp"
#include <cstring>
#include <fstream>

namespace nxrt {

static uint32_t rd32(const std::vector<uint8_t>& d, size_t o) { uint32_t v; std::memcpy(&v, &d[o], 4); return v; }
static uint64_t rd64(const std::vector<uint8_t>& d, size_t o) { uint64_t v; std::memcpy(&v, &d[o], 8); return v; }

bool NpdmInfo::has_service(const std::string& n) const {
    for (auto& s : services) if (s.name == n) return true;
    return false;
}
uint64_t NpdmInfo::core_mask() const {
    uint64_t m = 0;
    for (uint32_t c = core_min; c <= core_max && c < 64; c++) m |= 1ull << c;
    return m;
}
uint64_t NpdmInfo::priority_mask() const {
    uint64_t m = 0;
    for (uint32_t p = prio_min; p <= prio_max && p < 64; p++) m |= 1ull << p;
    return m;
}

bool parse_npdm(const std::vector<uint8_t>& d, NpdmInfo& o, std::string& err) {
    o = NpdmInfo{};
    if (d.size() < 0x80 || std::memcmp(d.data(), "META", 4) != 0) { err = "main.npdm: missing META header"; return false; }
    uint8_t flags = d[0x0C];
    o.is_64bit = flags & 1;
    o.address_space = (flags >> 1) & 7;
    o.main_thread_priority = d[0x0E];
    o.default_core = d[0x0F];
    o.system_resource_size = rd32(d, 0x14);
    o.version = rd32(d, 0x18);
    o.main_stack_size = rd32(d, 0x1C);
    o.name.assign(reinterpret_cast<const char*>(&d[0x20]), strnlen(reinterpret_cast<const char*>(&d[0x20]), 0x10));
    uint32_t aci_off = rd32(d, 0x70), aci_size = rd32(d, 0x74);
    if (aci_off + size_t(aci_size) > d.size() || aci_size < 0x38 || std::memcmp(&d[aci_off], "ACI0", 4) != 0) {
        err = "main.npdm: missing ACI0 section"; return false;
    }
    o.title_id = rd64(d, aci_off + 0x10);
    uint32_t sac_off = rd32(d, aci_off + 0x28), sac_size = rd32(d, aci_off + 0x2C);
    uint32_t kc_off = rd32(d, aci_off + 0x30), kc_size = rd32(d, aci_off + 0x34);
    if (size_t(sac_off) + sac_size > aci_size || size_t(kc_off) + kc_size > aci_size) { err = "main.npdm: ACI0 ranges out of bounds"; return false; }
    for (uint32_t i = 0; i < sac_size;) {
        uint8_t h = d[aci_off + sac_off + i];
        uint32_t n = (h & 7) + 1;
        if (i + 1 + n > sac_size) { err = "main.npdm: truncated service access entry"; return false; }
        NpdmService s;
        s.is_server = h & 0x80;
        s.name.assign(reinterpret_cast<const char*>(&d[aci_off + sac_off + i + 1]), n);
        o.services.push_back(s);
        i += 1 + n;
    }
    for (uint32_t i = 0; i + 4 <= kc_size; i += 4) {
        uint32_t cap = rd32(d, aci_off + kc_off + i);
        o.kernel_caps.push_back(cap);
        if (cap == 0xFFFFFFFFu) continue;
        uint32_t ones = 0;
        while (ones < 32 && ((cap >> ones) & 1)) ones++;
        switch (ones) {
        case 3:   // thread info: [9:4] lowest priority (numerically max), [15:10] highest, [23:16]/[31:24] cores
            o.prio_max = (cap >> 4) & 0x3F; o.prio_min = (cap >> 10) & 0x3F;
            o.core_min = (cap >> 16) & 0xFF; o.core_max = (cap >> 24) & 0xFF; break;
        case 4: { // enable system calls: [28:5] mask, [31:29] index
            uint32_t idx = cap >> 29, mask = (cap >> 5) & 0xFFFFFF;
            for (uint32_t b = 0; b < 24; b++) if ((mask >> b) & 1) { uint32_t s = idx * 24 + b; if (s < 128) o.svc_mask.set(s); }
            break; }
        case 13: o.program_type = (cap >> 14) & 7; break;
        case 14: o.kernel_minor = (cap >> 15) & 0xF; o.kernel_major = (cap >> 19) & 0x1FFF; break;
        case 15: o.handle_table_size = (cap >> 16) & 0x3FF; break;
        case 16: o.debug_allowed = (cap >> 17) & 1; break;
        default: break;   // memory maps, interrupts: not needed by the run-time
        }
    }
    return true;
}

bool read_npdm(const std::string& path, NpdmInfo& o, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return parse_npdm(d, o, err);
}

} // namespace nxrt
