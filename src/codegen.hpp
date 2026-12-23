// C++ emission for recompiled A64 functions.
#pragma once
#include "analysis.hpp"
#include <functional>
#include <set>
#include <string>

namespace nxg {

struct FnEnv {
    // address-based queries of the function being emitted
    const std::vector<uint64_t>* pcs = nullptr;                          // sorted instruction addresses
    const std::map<uint64_t, std::vector<uint64_t>>* tables = nullptr;   // br pc -> targets
    const std::set<uint64_t>* indirect_tail = nullptr;
    const std::vector<uint64_t>* pads = nullptr;                         // C++ landing pads inside the function (entered by the guest unwinder)
    std::function<bool(uint64_t)> is_entry;                              // known generated function entry
    std::function<bool(uint64_t, uint32_t&)> fetch;                      // instruction word at address
    std::function<bool(uint64_t)> is_noreturn;                           // callee never returns
    std::set<uint64_t>* called = nullptr;                                // out: direct call/tail targets (entries) referenced
};

std::string fn_name(uint64_t entry);
const char* generated_prologue();   // #include lines every generated source starts with
// Emit `void f_<entry>(nxrt::Ctx& c) { ... }`.
std::string emit_function(const FnEnv& env, uint64_t entry);
// Emit a function named `name` containing exactly one instruction at `pc` (differential tests):
// every exit is a nxrt_dispatch call to the next pc / branch target.
std::string emit_single(const std::string& name, uint32_t word, uint64_t pc);

} // namespace nxg
