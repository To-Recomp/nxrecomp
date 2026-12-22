// ldr:ro: the loader nn::ro talks to. LoadNro maps a plugin (NRO) that the game read into memory, relocates it and returns its address; the plugin's
// code is the translation that was generated for it at that very address (nx-gen --nro), so the loader only accepts the NRO the program was
// generated from (matched by build id) and places it at the base the translation expects.
#include "nxrt/service_list.hpp"
#include "nxrt/rt.hpp"
#include <cinttypes>
#include <set>
#include <unordered_map>

namespace nxrt {

namespace {

enum : int64_t { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8, DT_JMPREL = 23, DT_RELRSZ = 35, DT_RELR = 36 };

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
        const S segs[3] = {{seg[0][0], seg[0][1], MT_CodeStatic, MP_RX, 0}, {seg[1][0], seg[1][1], MT_CodeStatic, MP_R, 0}, {seg[2][0], seg[2][1], MT_CodeMutable, MP_RW, std::max<uint64_t>(hdr_bss, bss_size)}};
        for (const S& s : segs) {
            const uint64_t sz = (uint64_t(s.size) + s.extra + 0xfff) & ~uint64_t(0xfff);
            if (!sz) continue;
            Result r = proc.mem.map_new(base + s.off, sz, s.type, MP_RW);
            if (r) proc.fatal("ldr:ro LoadNro: cannot map the plugin at 0x%" PRIx64 " (result 0x%x)", base + s.off, r);
            std::memcpy(proc.mem.host(base + s.off), img + s.off, s.size);
            r = proc.mem.retype(base + s.off, sz, s.type, s.perm);
            if (r) proc.fatal("ldr:ro LoadNro: cannot set the permissions of the plugin (result 0x%x)", r);
        }
        relocate(base, image_end);
        loaded_.insert(base);
        c.push<uint64_t>(base);
        return 0;
    }

private:
    // Applies the dynamic relocations the way the ro module does: RELATIVE against the load address, symbols against the exports of the
    // process's modules (a symbol nobody exports is logged and left 0).
    void relocate(uint64_t base, uint64_t image_size) {
        uint8_t* m = proc.mem.host(base);
        const uint32_t mod0 = rd32(m + 4);
        if (std::memcmp(m + mod0, "MOD0", 4) != 0) proc.fatal("ldr:ro: plugin without a MOD0 header");
        const int32_t dyn_off = int32_t(rd32(m + mod0 + 4));
        uint64_t tags[64] = {};
        bool have[64] = {};
        for (uint64_t o = mod0 + dyn_off; o + 16 <= image_size; o += 16) {
            const int64_t tag = int64_t(rd64(m + o));
            if (tag == DT_NULL) break;
            if (tag >= 0 && tag < 64 && !have[tag]) { tags[tag] = rd64(m + o + 8); have[tag] = true; }
        }
        const uint64_t symtab = tags[DT_SYMTAB], strtab = tags[DT_STRTAB];
        if (!have[DT_SYMTAB] || !have[DT_STRTAB]) proc.fatal("ldr:ro: plugin without a dynamic symbol table");
        if (exports_.empty()) {
            const GeneratedProgram* prog = proc.program();
            for (uint32_t i = 0; i < prog->n_exports; i++) {
                const char* nm = prog->exports[i].name;
                if (std::strncmp(nm, "__init_", 7) == 0) continue;
                exports_.emplace(nm, prog->exports[i].addr);
            }
        }
        unsigned missing = 0, applied = 0;
        auto symbol = [&](uint32_t idx, uint64_t& value) {
            const uint8_t* s = m + symtab + 24ull * idx;
            const uint16_t shndx = uint16_t(s[6] | (s[7] << 8));
            if (shndx != 0) { value = base + rd64(s + 8); return true; }
            const char* name = reinterpret_cast<const char*>(m + strtab + rd32(s));
            auto it = exports_.find(name);
            if (it == exports_.end()) { if (missing++ < 20) proc.log("ro", "unresolved import %s", name); value = 0; return false; }
            value = it->second;
            return true;
        };
        auto rela = [&](uint64_t tab, uint64_t sz) {
            for (uint64_t o = tab; o + 24 <= tab + sz; o += 24) {
                const uint64_t off = rd64(m + o), info = rd64(m + o + 8);
                const int64_t add = int64_t(rd64(m + o + 16));
                const uint32_t type = uint32_t(info), sym = uint32_t(info >> 32);
                uint64_t val = 0;
                if (type == 1027) val = base + uint64_t(add);
                else if (type == 257 || type == 1025 || type == 1026) { symbol(sym, val); if (type == 257) val += uint64_t(add); }
                else continue;
                std::memcpy(m + off, &val, 8);
                applied++;
            }
        };
        if (have[DT_RELA]) rela(tags[DT_RELA], tags[DT_RELASZ]);
        if (have[DT_JMPREL]) rela(tags[DT_JMPREL], tags[DT_PLTRELSZ]);
        if (have[DT_RELR]) {
            uint64_t where = 0;
            auto rel = [&](uint64_t off) { uint64_t v = base + rd64(m + off); std::memcpy(m + off, &v, 8); applied++; };
            for (uint64_t o = tags[DT_RELR]; o + 8 <= tags[DT_RELR] + tags[DT_RELRSZ]; o += 8) {
                const uint64_t e = rd64(m + o);
                if ((e & 1) == 0) { rel(e); where = e + 8; }
                else { for (unsigned b = 0; (e >> 1) >> b; ++b) if (((e >> 1) >> b) & 1) rel(where + 8ull * b); where += 8ull * 63; }
            }
        }
        proc.log("ro", "plugin at 0x%" PRIx64 ": %u relocations, %u unresolved imports", base, applied, missing);
    }

    bool initialized_ = false;
    std::unordered_map<std::string, uint64_t> exports_;
    std::set<uint64_t> loaded_;
};

} // namespace

void register_ro_service(Process& p) {
    p.services["ldr:ro"] = [](Process& pr) { return std::make_shared<IRoInterface>(pr); };
}

} // namespace nxrt
