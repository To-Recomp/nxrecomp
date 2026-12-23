// Writes the C++ of the hand-built exception test module (tests/eh_fixture.hpp) with the real code generator: eh_gen <output.cpp>
#include "codegen.hpp"
#include "eh_fixture.hpp"
#include <cstdio>
#include <fstream>

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    nxa::Program p = ehfix::make_program();
    nxg::FnEnv env;
    env.is_entry = [&](uint64_t a) { return p.by_entry.count(a) != 0; };
    env.fetch = [&](uint64_t a, uint32_t& w) { return p.fetch(a, w); };
    env.is_noreturn = [&](uint64_t a) { auto it = p.by_entry.find(a); return it != p.by_entry.end() && p.fns[it->second].noreturn; };
    std::ofstream out(argv[1]);
    out << nxg::generated_prologue();
    for (auto& f : p.fns) out << "void " << nxg::fn_name(f.entry) << "(Ctx& c);\n";
    for (auto& f : p.fns) {
        env.pcs = &f.pcs; env.tables = &f.tables; env.indirect_tail = &f.indirect_tail; env.pads = &f.pads;
        out << nxg::emit_function(env, f.entry);
    }
    return out.good() ? 0 : 1;
}
