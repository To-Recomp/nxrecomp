// Hooks that generated code calls, and the tables generated code exports. The run-time (runtime/)
// implements every function declared here; the generator (nx-gen) emits the GeneratedProgram.
// Names and signatures are STABLE: add, never rename.
#pragma once
#include "nxrt/context.hpp"

namespace nxrt {

// ---- tables exported by the generated program -------------------------------------------------

// One module of the program as translated. Guest address of module-relative offset o = base + o.
struct GeneratedModule {
    const char* name;            // "rtld", "main", "sdk"
    uint64_t    base;            // load address chosen by nxrt::layout_modules
    uint64_t    code_begin;      // absolute address of the first text byte
    uint64_t    code_end;        // one past the last text byte
    const GuestFn* dispatch;     // (code_end-code_begin)/4 entries; nullptr = not a function entry
    uint32_t    dynamic = 0; // 1: a plugin (NRO) the game loads with nn::ro: the process loader does not map it, the ldr:ro service does, at `base`
    const char* build_id = nullptr;  // hex of the module's 32 build-id bytes (identifies the NRO file the generated code belongs to)
};

// A named guest address (the NSO .dynsym exports of a module).
struct GeneratedExport { const char* name; uint64_t addr; };

struct GeneratedProgram {
    uint32_t               n_modules;
    const GeneratedModule* modules;
    uint32_t               n_exports;
    const GeneratedExport* exports;
    uint64_t               entry;        // address of rtld's first instruction (process entry)
};

// Defined by the generated sources (one definition per program).
const GeneratedProgram& nxrt_generated_program();

} // namespace nxrt

// ---- hooks implemented by the run-time ----------------------------------------------------------
// All take the calling thread's context. Host functions have the same signature as guest functions
// (GuestFn): arguments in x0..x7/v0..v7, result in x0/v0, and they return like a guest `ret`.

// Indirect branch or call (blr/br/tail call through a register): run the guest code at `target`.
// Looks the address up in the dispatch tables of the generated program, then in the host-function
// registry (addresses of the reserved trampoline region). Aborts with a message naming `target`
// if neither knows it (an unresolved indirect branch is a translation gap, never silently ignored).
// Returns when the callee returns (generated code uses it exactly like a direct call).
void nxrt_dispatch(nxrt::Ctx& c, uint64_t target);

namespace nxrt {
// Thrown (host exception) by nxrt_dispatch when guest code branches to an address inside translated code that is not a function entry: the guest C++ unwinder
// installing a context at a landing pad. Generated functions that own landing pads catch it, check that the restored guest sp lies in their frame
// and resume there; every other frame lets it pass. The guest registers are already those of the pad when it is thrown.
struct LandingPad { uint64_t target; uint64_t lr; };
} // namespace nxrt
// A function resumed at an address it does not own: a translation gap. Must abort with a message.
[[noreturn]] void nxrt_bad_landing_pad(nxrt::Ctx& c, uint64_t target);

// `svc #imm`: Horizon supervisor call. Number in imm, arguments in x0..x7, results in x0..x7.
void nxrt_svc(nxrt::Ctx& c, uint32_t imm);

// An encoding the translator could not decode or that is architecturally UNDEFINED. Must abort
// with a message including word and pc.
[[noreturn]] void nxrt_undefined(nxrt::Ctx& c, uint32_t word, uint64_t pc);

// `brk #imm` / `hlt`: debugger trap; the game uses it as abort. Must abort with a message.
[[noreturn]] void nxrt_brk(nxrt::Ctx& c, uint32_t imm);

// Optional scheduling point at loop back-edges (the generator does NOT emit it: host threads run in
// parallel and Horizon scheduling is the run-time's job). Declared so a run-time may add it later.
void nxrt_poll(nxrt::Ctx& c);

// mrs/msr of a system register the generator does not keep in Ctx. `enc` is the 16-bit
// (o0:op1:CRn:CRm:op2) field as in the instruction bits [20:5] (op0 bit0 included as bit 15).
// Inline-handled registers (not calling these): nzcv, fpcr, fpsr, tpidr_el0, tpidrro_el0,
// cntfrq_el0, ctr_el0 (0x8444c004), dczid_el0 (4: 64-byte zva block). Everything else, notably
// cntvct_el0 (enc 0xDF02) and cntpct_el0, is handled here. Unknown registers: abort with a message.
uint64_t nxrt_sysreg_read(nxrt::Ctx& c, uint32_t enc);
void     nxrt_sysreg_write(nxrt::Ctx& c, uint32_t enc, uint64_t value);

// Invoked after `dc zva`/`ic ivau`-like cache maintenance is NOT needed: dc zva is done inline
// (zero 64 bytes), other cache maintenance is a no-op. `ic`/`isb` after code writes (JIT) is not
// supported: the program is statically translated; a run-time that must allow self-modifying code
// would hook nxrt_dispatch for unknown addresses.
