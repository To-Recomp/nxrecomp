// ldr:ro: the loader nn::ro talks to. LoadNro maps a plugin (NRO) that the game read into memory, relocates it and returns its address; the plugin's
// code is the translation that was generated for it at that very address (nx-gen --nro), so the loader only accepts the NRO the program was
// generated from (matched by build id) and places it at the base the translation expects. Relocation is the client library's job.
#include "nxrt/service_list.hpp"
#include "nxrt/rt.hpp"
#include <cinttypes>
#include <set>
#include <unordered_map>

namespace nxrt {

namespace {

uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
std::string hex_id(const uint8_t* p) {
    static const char* hx = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 32; i++) { s += hx[p[i] >> 4]; s += hx[p[i] & 15]; }
    return s;
}

class IRoInterface : public Interface {
public:
    explicit IRoInterface(Process& p) : Interface(p, "ldr:ro") {
        cmd(0, "LoadNro", &IRoInterface::LoadNro);
        cmd(1, "UnloadNro", &IRoInterface::UnloadNro);
        cmd(2, "LoadNrr", &IRoInterface::LoadNrr);
        cmd(3, "UnloadNrr", &IRoInterface::UnloadNrr);
        cmd(4, "Initialize", &IRoInterface::Initialize);
        cmd(10, "LoadNrr2", &IRoInterface::LoadNrr);
    }

    Result Initialize(IpcCall& c) {
        initialized_ = true;
        if (proc.cfg.log_services) proc.log("ro", "Initialize (copy handles %zu)", c.num_copy_handles());
        return 0;
    }
    // Registers a module list (NRR): the real service checks the hashes of the NROs loaded afterwards against it; the plugin is already
    // pinned by its build id, so the list is only accepted.
    Result LoadNrr(IpcCall& c) {
        const size_t n = c.payload_size();
        uint64_t reserved = 0, addr = 0, size = 0;
        if (n >= 24) reserved = c.pop<uint64_t>();
        addr = c.pop<uint64_t>();
        size = c.pop<uint64_t>();
        (void)reserved;
        if (proc.cfg.log_services) proc.log("ro", "LoadNrr address 0x%" PRIx64 " size 0x%" PRIx64, addr, size);
        return 0;
    }
    Result UnloadNrr(IpcCall& c) {
        if (proc.cfg.log_services) proc.log("ro", "UnloadNrr (payload %zu bytes)", c.payload_size());
        return 0;
    }
    Result UnloadNro(IpcCall& c) {
        if (proc.cfg.log_services) proc.log("ro", "UnloadNro (payload %zu bytes): the mapping is kept", c.payload_size());
        return 0;
    }

    Result LoadNro(IpcCall& c) {
        const size_t n = c.payload_size();
        if (n >= 40) c.pop<uint64_t>();   // the process id placeholder
        const uint64_t nro_addr = c.pop<uint64_t>(), nro_size = c.pop<uint64_t>(), bss_addr = c.pop<uint64_t>(), bss_size = c.pop<uint64_t>();
        if (proc.cfg.log_services) proc.log("ro", "LoadNro image 0x%" PRIx64 " (0x%" PRIx64 " bytes) bss 0x%" PRIx64 " (0x%" PRIx64 ")", nro_addr, nro_size, bss_addr, bss_size);
        (void)bss_addr;
        const uint8_t* img = proc.mem.host(nro_addr);
        if (nro_size < 0x80 || std::memcmp(img + 0x10, "NRO0", 4) != 0) {
            proc.log("ro", "LoadNro: not an NRO0 image");
            return 0xA80;   // ro::ResultInvalidNro (module 22, description 0x...): any nonzero result fails the load
        }
        const uint32_t seg[3][2] = {{rd32(img + 0x20), rd32(img + 0x24)}, {rd32(img + 0x28), rd32(img + 0x2c)}, {rd32(img + 0x30), rd32(img + 0x34)}};
        const uint32_t hdr_bss = rd32(img + 0x38);
        const std::string id = hex_id(img + 0x40);
        const GeneratedProgram* prog = proc.program();
        const GeneratedModule* gm = nullptr;
        if (prog) for (uint32_t i = 0; i < prog->n_modules; i++) if (prog->modules[i].dynamic && prog->modules[i].build_id && id == prog->modules[i].build_id) gm = &prog->modules[i];
        if (!gm) proc.fatal("ldr:ro LoadNro: the plugin (build id %s) is not one the program was translated for (nx-gen --nro): regenerate the program with this NRO", id.c_str());
        const uint64_t base = gm->base;
        const uint64_t image_end = uint64_t(seg[2][0]) + seg[2][1];
        if (seg[0][0] != 0 || seg[1][0] != seg[0][1] || seg[2][0] != seg[1][0] + seg[1][1] || image_end > nro_size)
            proc.fatal("ldr:ro LoadNro: malformed NRO segment table");
        if (loaded_.count(base)) { proc.log("ro", "LoadNro: already loaded"); return 0xA80; }
        // map text RX, rodata R, data RW and the bss behind it, copying the image the game provided
        struct S { uint32_t off, size, type, perm; uint64_t extra; };
        const S segs[3] = {{seg[0][0], seg[0][1], MT_ModCodeStatic, MP_RX, 0}, {seg[1][0], seg[1][1], MT_ModCodeStatic, MP_R, 0}, {seg[2][0], seg[2][1], MT_ModCodeMutable, MP_RW, std::max<uint64_t>(hdr_bss, bss_size)}};
        for (const S& s : segs) {
            const uint64_t sz = (uint64_t(s.size) + s.extra + 0xfff) & ~uint64_t(0xfff);
            if (!sz) continue;
            Result r = proc.mem.map_new(base + s.off, sz, s.type, MP_RW);
            if (r) proc.fatal("ldr:ro LoadNro: cannot map the plugin at 0x%" PRIx64 " (result 0x%x)", base + s.off, r);
            std::memcpy(proc.mem.host(base + s.off), img + s.off, s.size);
            r = proc.mem.retype(base + s.off, sz, s.type, s.perm);
            if (r) proc.fatal("ldr:ro LoadNro: cannot set the permissions of the plugin (result 0x%x)", r);
        }
        // No relocation here: the nn::ro client library (inside the game) applies the dynamic relocations, as it does on the console.
        proc.log("ro", "plugin mapped at 0x%" PRIx64 " (%" PRIu64 " bytes of image)", base, image_end);
        loaded_.insert(base);
        c.push<uint64_t>(base);
        return 0;
    }

private:

    bool initialized_ = false;
    std::set<uint64_t> loaded_;
};

} // namespace

void register_ro_service(Process& p) {
    p.services["ldr:ro"] = [](Process& pr) { return std::make_shared<IRoInterface>(pr); };
}

} // namespace nxrt
