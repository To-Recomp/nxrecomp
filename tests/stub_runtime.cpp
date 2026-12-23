// Stub run-time for compile/link checks of generated programs (cmake -DNXRT_GENERATED_DIR=<nx-gen output>):
// every hook aborts with a message; main only walks the generated tables.
#include "nxrt/rt.hpp"
#include <cstdio>
#include <cstdlib>

static void stub(const char* what) { std::fprintf(stderr, "stub run-time: %s called\n", what); std::abort(); }
void nxrt_dispatch(nxrt::Ctx&, uint64_t) { stub("nxrt_dispatch"); }
void nxrt_svc(nxrt::Ctx&, uint32_t) { stub("nxrt_svc"); }
void nxrt_undefined(nxrt::Ctx&, uint32_t w, uint64_t pc) { std::fprintf(stderr, "undefined 0x%08x at 0x%llx\n", w, (unsigned long long)pc); std::abort(); }
void nxrt_bad_landing_pad(nxrt::Ctx&, uint64_t) { stub("nxrt_bad_landing_pad"); std::abort(); }
void nxrt_brk(nxrt::Ctx&, uint32_t) { stub("nxrt_brk"); }
void nxrt_poll(nxrt::Ctx&) {}
uint64_t nxrt_sysreg_read(nxrt::Ctx&, uint32_t) { stub("nxrt_sysreg_read"); return 0; }
void nxrt_sysreg_write(nxrt::Ctx&, uint32_t, uint64_t) { stub("nxrt_sysreg_write"); }

int main() {
    const nxrt::GeneratedProgram& p = nxrt::nxrt_generated_program();
    size_t total = 0;
    for (uint32_t m = 0; m < p.n_modules; ++m) {
        size_t n = 0;
        const auto& g = p.modules[m];
        for (uint64_t i = 0; i < (g.code_end - g.code_begin) / 4; ++i) n += g.dispatch[i] != nullptr;
        std::printf("module %s base 0x%llx: %zu function entries\n", g.name, (unsigned long long)g.base, n);
        total += n;
    }
    std::printf("%zu functions, %u exports, entry 0x%llx\n", total, p.n_exports, (unsigned long long)p.entry);
    return p.entry == p.modules[0].code_begin && total ? 0 : 1;
}
