// C++ exception tables of a module: the landing pads (cleanups and handlers) recorded in the LSDA call-site tables, and the start of every FDE.
// The Itanium unwinder inside the guest ends an unwind with an indirect `br` to a landing pad, which is neither a function entry nor the target of
// any direct branch; analysis must therefore seed the pads as code, and the generated function that owns them must be able to resume there.
#pragma once
#include "analysis.hpp"
#include <cstdint>
#include <map>
#include <set>

namespace nxa {

struct EhInfo {
    std::set<uint64_t> fde_starts;                        // absolute pc_begin of every FDE
    std::multimap<uint64_t, uint64_t> pads;               // FDE pc_begin -> landing pad address (absolute)
    size_t n_fdes = 0, n_lsda = 0, n_bad = 0;
};

// Reads the .eh_frame_hdr named by the MOD0 header at `mod0` (offset in the module image) and walks its FDEs. Entries that cannot be parsed are skipped
// and counted in n_bad. Returns false when the module has no .eh_frame_hdr.
bool read_eh(const Module& m, uint32_t mod0, EhInfo& out);

// DWARF exception-header pointer: `enc` is a DW_EH_PE value; `pos` is the guest address of the encoded field and advances past it; `datarel` is the base of
// DW_EH_PE_datarel values. Returns false for an unsupported or truncated encoding. Exposed for tests.
bool read_eh_pointer(const Module& m, uint8_t enc, uint64_t& pos, uint64_t datarel, uint64_t& value);

} // namespace nxa
