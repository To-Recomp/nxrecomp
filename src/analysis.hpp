// Whole-program analysis of a set of NSO modules laid out in one guest address space.
#pragma once
#include "nxrt/a64.hpp"
#include "nxrt/nso.hpp"
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace nxa {

enum class Origin : uint8_t { Entry, DynSym, BlTarget, PointerTable, CodeAddress, TailCall, PrologueScan, GapScan, Eh, NumOrigins };
const char* origin_name(Origin o);

struct Module {
    std::string name;
    uint64_t base = 0;
    uint64_t text_begin = 0, text_end = 0;     // absolute
    uint64_t end = 0;                          // end of image incl. bss (absolute)
    std::vector<uint8_t> image;                // [base, base + file-backed size): text, rodata, data with relocations applied
    uint32_t n_relocs = 0;
    bool dynamic = false;                      // an NRO the game loads with nn::ro: placed at a fixed base by the run-time's ldr:ro, not by the process loader
    std::string build_id;                      // hex of the 32 build-id bytes
    bool contains(uint64_t a) const { return a >= base && a < end; }
    bool in_text(uint64_t a) const { return a >= text_begin && a < text_end; }
};

struct Export { std::string name; uint64_t addr; };

struct Function {
    uint64_t entry = 0;
    Origin origin = Origin::Entry;
    std::vector<uint64_t> pcs;                              // reachable instruction addresses, sorted
    std::map<uint64_t, std::vector<uint64_t>> tables;       // `br` pc -> jump table targets (intra-function)
    std::set<uint64_t> indirect_tail;                       // `br` pcs that are indirect tail calls
    std::vector<uint64_t> pads;                             // C++ landing pads inside this function (reached by the guest unwinder through an indirect branch)
    bool noreturn = false;
};

struct Stats {
    size_t by_origin[size_t(Origin::NumOrigins)] = {};
    size_t jump_tables = 0, jump_table_targets = 0, indirect_tail_calls = 0, indirect_calls = 0;
    size_t insns_total = 0, insns_unique = 0, text_words = 0, text_words_unreached = 0;
    size_t undecodable_reached = 0;
    size_t trap_words = 0;        // reached 0xe7ffdefe words (Nintendo SDK unimplemented-function traps)
    size_t relocs = 0;
    size_t eh_fdes = 0, eh_pads = 0, eh_pads_lost = 0;   // FDEs read, landing pads recorded, pads that no function contains
};

struct Program {
    std::vector<Module> mods;
    std::vector<Export> exports;
    std::set<uint64_t> eh_fdes;                  // pc_begin of every FDE (.eh_frame_hdr of every module)
    std::multimap<uint64_t, uint64_t> eh_pads;   // FDE pc_begin -> landing pad address
    std::map<uint64_t, std::string> got_names;   // GOT slot address -> symbol name (from the dynamic relocations)
    std::vector<Function> fns;                 // sorted by entry
    std::map<uint64_t, size_t> by_entry;
    uint64_t entry = 0;                        // process entry (first instruction of the first module)
    Stats stats;
    const Module* module_of(uint64_t a) const;
    bool fetch(uint64_t addr, uint32_t& w) const;               // an instruction word from a text segment
    bool in_text(uint64_t a) const { auto* m = module_of(a); return m && m->in_text(a); }
};

// A plugin (NRO) translated together with the process modules: it is analysed and generated at `base`, where the run-time's ldr:ro service maps it.
struct NroSpec { std::string name, path; uint64_t base = 0; };

// Load the named modules from `exefs_dir`, place them with nxrt::layout_modules, apply the
// relocations of their MOD0 dynamic sections and discover every function.
bool analyze(const std::string& exefs_dir, const std::vector<std::string>& names, Program& out, std::string& err, const std::vector<NroSpec>& nros = {});
// Discover functions of an already loaded program (used by tests with hand-built modules).
void discover(Program& p);

} // namespace nxa
