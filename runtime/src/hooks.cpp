// Implementation of the hooks declared in nxrt/rt.hpp (called by generated code).
#include "nxrt/kernel.hpp"
#include <cinttypes>

using namespace nxrt;

static Process& proc_of(Ctx& c) { return *thread_of(c)->proc; }

void nxrt_dispatch(Ctx& c, uint64_t target) { proc_of(c).call(c, target); }

void nxrt_svc(Ctx& c, uint32_t imm) { KThread* t = thread_of(c); t->proc->svc(*t, imm); }

[[noreturn]] void nxrt_undefined(Ctx& c, uint32_t word, uint64_t pc) {
    proc_of(c).fatal("undefined/untranslated instruction 0x%08x at 0x%" PRIx64, word, pc);
}

[[noreturn]] void nxrt_bad_landing_pad(Ctx& c, uint64_t target) {
    proc_of(c).fatal("a function was resumed at 0x%" PRIx64 ", which is not one of its landing pads", target);
}

[[noreturn]] void nxrt_brk(Ctx& c, uint32_t imm) {
    proc_of(c).fatal("guest executed brk/hlt #0x%x (lr=0x%" PRIx64 ", sp=0x%" PRIx64 "): the game aborted", imm, c.x[30], c.sp);
}

void nxrt_poll(Ctx& c) { if (proc_of(c).terminating()) throw ProcessExit{0}; }

uint64_t nxrt_sysreg_read(Ctx& c, uint32_t enc) {
    switch (enc) {
    case 0xDF01:        // cntpct_el0
    case 0xDF02:        // cntvct_el0
        return proc_of(c).tick();
    default: break;
    }
    proc_of(c).fatal("mrs of unsupported system register enc=0x%04x (op0:op1:CRn:CRm:op2)", enc);
}

void nxrt_sysreg_write(Ctx& c, uint32_t enc, uint64_t value) {
    proc_of(c).fatal("msr to unsupported system register enc=0x%04x value=0x%" PRIx64, enc, value);
}
