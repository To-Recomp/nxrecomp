// nso-info <nso>...: print the segments of plain NSO files and where a module set would be laid out.
#include "nxrt/nso.hpp"
#include <cstdio>
int main(int argc, char** argv) {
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
