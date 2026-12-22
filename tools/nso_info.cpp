// nso-info <nso>...: print the segments of plain NSO files and where a module set would be laid out.
// nso-info --npdm <main.npdm>: print the process parameters, service access list and kernel capabilities.
#include "nxrt/npdm.hpp"
#include "nxrt/nso.hpp"
#include <cstdio>
#include <cstring>

static int print_npdm(const char* path) {
    nxrt::NpdmInfo n; std::string e;
    if (!nxrt::read_npdm(path, n, e)) { std::fprintf(stderr, "%s: %s\n", path, e.c_str()); return 1; }
    std::printf("name '%s' title %016llX  %s, address space type %u\n", n.name.c_str(), (unsigned long long)n.title_id, n.is_64bit ? "64-bit" : "32-bit", n.address_space);
    std::printf("main thread priority %u core %u stack 0x%x, system resource size 0x%x\n", n.main_thread_priority, n.default_core, n.main_stack_size, n.system_resource_size);
    std::printf("priorities %u..%u cores %u..%u handle table %u kernel %u.%u program type %u debug %d\n", n.prio_min, n.prio_max, n.core_min, n.core_max,
                n.handle_table_size, n.kernel_major, n.kernel_minor, n.program_type, int(n.debug_allowed));
    std::printf("svc mask:");
    for (int i = 0; i < 128; i++) if (n.svc_mask[i]) std::printf(" %02X", i);
    std::printf("\nservices (%zu):", n.services.size());
    for (auto& s : n.services) std::printf(" %s%s", s.name.c_str(), s.is_server ? "(server)" : "");
    std::printf("\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--npdm") == 0) return print_npdm(argv[2]);
    std::vector<nxrt::LoadedModule> mods;
    for (int i = 1; i < argc; ++i) {
        nxrt::LoadedModule m; m.name = argv[i]; std::string e;
        if (!nxrt::read_nso(argv[i], m.nso, e)) { std::fprintf(stderr, "%s: %s\n", argv[i], e.c_str()); return 1; }
        mods.push_back(std::move(m));
    }
    nxrt::layout_modules(mods);
    for (auto& m : mods) {
        std::printf("%s base 0x%llx image 0x%x mod0 0x%x\n", m.name.c_str(), (unsigned long long)m.base, m.nso.image_size(), m.nso.mod0_offset);
        std::printf("  text   0x%08x size 0x%zx\n  rodata 0x%08x size 0x%zx\n  data   0x%08x size 0x%zx  bss 0x%x\n",
            m.nso.text.mem_offset, m.nso.text.data.size(), m.nso.rodata.mem_offset, m.nso.rodata.data.size(),
            m.nso.data.mem_offset, m.nso.data.data.size(), m.nso.bss_size);
    }
}
