// nx-gen: static recompiler driver.
//   nx-gen <exefs_dir> <out_dir> [--modules rtld,main,sdk] [--files N]
//   nx-gen --test-words <words.txt> <out_dir>        (differential tests: one function per "<word-hex> <pc-hex>" line)
//   nx-gen --decode <raw.bin> <base-hex>              (print the decoder class of every word)
#include "analysis.hpp"
#include "codegen.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <filesystem>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out; std::string cur;
    for (char c : s) { if (c == sep) { out.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static const char* kStrictFlagsCMake =
    "if(MSVC)\n"
    "  set(NX_GEN_FLAGS /fp:strict /bigobj)\n"
    "else()\n"
    "  set(NX_GEN_FLAGS -O1 -frounding-math -ffp-contract=off -fno-strict-aliasing -w)\n"
    "endif()\n";

// Writes a file only when its content changes, so that rerunning the generator does not make the build recompile unchanged sources.
static void write_if_changed(const std::string& path, const std::string& text) {
    {
        std::ifstream in(path, std::ios::binary);
        if (in) {
            std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (old == text) return;
        }
    }
    std::ofstream out(path, std::ios::binary);
    out << text;
}

static int cmd_decode(const char* path, const char* base) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    uint64_t b = std::strtoull(base, nullptr, 16);
    for (size_t i = 0; i + 4 <= d.size(); i += 4) {
        uint32_t w; std::memcpy(&w, &d[i], 4);
        a64::Insn x = a64::decode(w, b + i);
        std::printf("%s\n", x.op == a64::Op::Undef ? (x.sub == 1 ? "udf" : "undef") : a64::op_name(x.op));
    }
    return 0;
}

static int cmd_test_words(const char* words, const char* outdir) {
    std::ifstream in(words);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", words); return 1; }
    fs::create_directories(outdir);
    std::string line;
    std::vector<std::pair<uint32_t, uint64_t>> items;
    while (std::getline(in, line)) {
        unsigned w; unsigned long long pc;
        if (std::sscanf(line.c_str(), "%x %llx", &w, &pc) == 2) items.push_back({w, pc});
    }
    const size_t per_file = 400;
    size_t nfiles = (items.size() + per_file - 1) / per_file;
    std::string table = "#include \"nxrt/context.hpp\"\n#include <cstddef>\n";
    std::string decls, entries;
    for (size_t f = 0; f < nfiles; ++f) {
        char name[64]; std::snprintf(name, sizeof name, "%s/t_%04zu.cpp", outdir, f);
        std::ofstream out(name);
        out << nxg::generated_prologue();
        for (size_t i = f * per_file; i < std::min(items.size(), (f + 1) * per_file); ++i) {
            char fn[32]; std::snprintf(fn, sizeof fn, "t_%zu", i);
            out << nxg::emit_single(fn, items[i].first, items[i].second);
            char d[96]; std::snprintf(d, sizeof d, "void %s(nxrt::Ctx&);\n", fn); decls += d;
            std::snprintf(d, sizeof d, "    %s,\n", fn); entries += d;
        }
    }
    std::ofstream out(std::string(outdir) + "/t_table.cpp");
    out << table << decls << "extern void (*const nx_tests[])(nxrt::Ctx&);\nextern const size_t nx_test_count;\nvoid (*const nx_tests[])(nxrt::Ctx&) = {\n" << entries << "    nullptr};\n";
    out << "const size_t nx_test_count = " << items.size() << ";\n";
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 4 && !std::strcmp(argv[1], "--decode")) return cmd_decode(argv[2], argv[3]);
    if (argc >= 4 && !std::strcmp(argv[1], "--test-words")) return cmd_test_words(argv[2], argv[3]);
    if (argc < 3) { std::fprintf(stderr, "usage: nx-gen <exefs_dir> <out_dir> [--modules rtld,main,sdk] [--files N]\n"); return 2; }
    std::string exefs = argv[1], outdir = argv[2];
    std::vector<std::string> names = {"rtld", "main", "sdk"};
    std::vector<nxa::NroSpec> nros;
    size_t nfiles = 0;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--nro") && i + 1 < argc) {   // --nro NAME=FILE@0xBASE: a plugin the game loads with nn::ro, translated at BASE
            std::string a = argv[++i];
            size_t eq = a.find('='), at = a.rfind('@');
            if (eq == std::string::npos || at == std::string::npos || at < eq) { std::fprintf(stderr, "--nro expects NAME=FILE@0xBASE\n"); return 2; }
            nxa::NroSpec ns; ns.name = a.substr(0, eq); ns.path = a.substr(eq + 1, at - eq - 1); ns.base = std::strtoull(a.c_str() + at + 1, nullptr, 0);
            if (ns.base & 0xfff) { std::fprintf(stderr, "--nro base must be page aligned\n"); return 2; }
            nros.push_back(ns);
        }
        else if (!std::strcmp(argv[i], "--modules") && i + 1 < argc) names = split(argv[++i], ',');
        else if (!std::strcmp(argv[i], "--files") && i + 1 < argc) nfiles = size_t(std::atoi(argv[++i]));
        else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    auto t0 = Clock::now();
    nxa::Program prog; std::string err;
    if (!nxa::analyze(exefs, names, prog, err, nros)) { std::fprintf(stderr, "nx-gen: %s\n", err.c_str()); return 1; }
    auto t1 = Clock::now();
    const nxa::Stats& st = prog.stats;
    std::printf("analysis: %.1fs\n", std::chrono::duration<double>(t1 - t0).count());
    for (auto& m : prog.mods)
        std::printf("  module %-6s base 0x%llx text 0x%llx-0x%llx end 0x%llx relocations applied %u\n", m.name.c_str(), (unsigned long long)m.base,
            (unsigned long long)m.text_begin, (unsigned long long)m.text_end, (unsigned long long)m.end, m.n_relocs);
    std::printf("  functions %zu:", prog.fns.size());
    for (size_t o = 0; o < size_t(nxa::Origin::NumOrigins); ++o) std::printf(" %s=%zu", nxa::origin_name(nxa::Origin(o)), st.by_origin[o]);
    std::printf("\n  text words %zu, reached %zu, unreached %zu; emitted instructions %zu (duplication x%.3f)\n", st.text_words, st.insns_unique, st.text_words_unreached, st.insns_total, st.insns_unique ? double(st.insns_total) / double(st.insns_unique) : 0.0);
    std::printf("  jump tables %zu (%zu targets), indirect tail calls %zu, indirect calls %zu, undecodable reached %zu, SDK trap words %zu\n", st.jump_tables, st.jump_table_targets, st.indirect_tail_calls, st.indirect_calls, st.undecodable_reached, st.trap_words);
    std::printf("  exception tables: %zu FDEs, %zu landing pads in generated functions, %zu pads outside any function\n", st.eh_fdes, st.eh_pads, st.eh_pads_lost);
    size_t nr = 0; for (auto& f : prog.fns) nr += f.noreturn;
    std::printf("  noreturn functions %zu\n", nr);

    if (const char* q = std::getenv("NX_GOT")) { auto it = prog.got_names.find(std::strtoull(q, nullptr, 16)); std::printf("  got %s -> %s\n", q, it == prog.got_names.end() ? "(none)" : it->second.c_str()); }
    if (const char* q = std::getenv("NX_WHO")) {       // NX_WHO=<hex address>: which functions contain it
        uint64_t a = std::strtoull(q, nullptr, 16);
        for (auto& f : prog.fns) if (std::binary_search(f.pcs.begin(), f.pcs.end(), a)) {
            std::printf("  %llx is in f_%llx (origin %s, noreturn %d, %zu insns)\n", (unsigned long long)a, (unsigned long long)f.entry, nxa::origin_name(f.origin), f.noreturn, f.pcs.size());
            for (uint64_t pc : f.pcs) {      // who reaches it
                uint32_t w; prog.fetch(pc, w); a64::Insn i = a64::decode(w, pc);
                bool ft = !a64::ends_block(i) && pc + 4 == a;
                bool br = (i.op == a64::Op::B || i.op == a64::Op::BCond || i.op == a64::Op::CBZ || i.op == a64::Op::TBZ) && uint64_t(i.imm) == a;
                bool tb = false; auto it = f.tables.find(pc); if (it != f.tables.end()) for (uint64_t t : it->second) if (t == a) tb = true;
                if (ft || br || tb) std::printf("    reached from %llx (%s%s%s) word %08x\n", (unsigned long long)pc, ft ? "fallthrough " : "", br ? "branch " : "", tb ? "jump table" : "", w);
            }
        }
    }
    if (std::getenv("NX_DEBUG")) {
        std::map<uint64_t, int> cnt;
        for (auto& f : prog.fns) for (uint64_t pc : f.pcs) ++cnt[pc];
        std::vector<std::pair<size_t, uint64_t>> dup;
        for (auto& f : prog.fns) { size_t d = 0; for (uint64_t pc : f.pcs) if (cnt[pc] > 1) ++d; if (d > 2000) dup.push_back({d, f.entry}); }
        std::sort(dup.rbegin(), dup.rend());
        if (!dup.empty()) {
            auto& f0 = prog.fns[prog.by_entry[dup[1 % dup.size()].second]];
            std::map<uint64_t, size_t> other;
            for (auto& g : prog.fns) if (g.entry != f0.entry) { size_t n = 0; for (uint64_t pc : g.pcs) if (std::binary_search(f0.pcs.begin(), f0.pcs.end(), pc)) ++n; if (n > 100) other[g.entry] = n; }
            std::printf("  overlaps of f_%llx (origin %s, range %llx..%llx):", (unsigned long long)f0.entry, nxa::origin_name(f0.origin), (unsigned long long)f0.pcs.front(), (unsigned long long)f0.pcs.back());
            size_t ent = 0; for (uint64_t pc : f0.pcs) if (pc != f0.entry && prog.by_entry.count(pc)) { if (ent++ < 5) std::printf(" [contains entry %llx]", (unsigned long long)pc); }
            for (auto& o : other) std::printf(" f_%llx(%zu,%s)", (unsigned long long)o.first, o.second, nxa::origin_name(prog.fns[prog.by_entry[o.first]].origin));
            std::printf("\n");
        }
        for (size_t k = 0; k < dup.size() && k < 12; ++k) std::printf("  dup-heavy f_%llx: %zu shared of %zu\n", (unsigned long long)dup[k].second, dup[k].first, prog.fns[prog.by_entry[dup[k].second]].pcs.size());

        size_t shown = 0;
        for (auto& f : prog.fns) {
            for (uint64_t pc : f.pcs) {
                uint32_t w; prog.fetch(pc, w);
                a64::Insn i = a64::decode(w, pc);
                if (i.op == a64::Op::Undef && i.sub != 1 && w != 0xe7ffdefeu && shown++ < 100000) std::printf("  undecodable %08x at %llx in f_%llx (origin %s)\n", w, (unsigned long long)pc, (unsigned long long)f.entry, nxa::origin_name(f.origin));
            }
            for (auto& t : f.tables) if (t.second.size() > 100) std::printf("  big table at %llx in f_%llx: %zu\n", (unsigned long long)t.first, (unsigned long long)f.entry, t.second.size());
        }
    }
    // Plugins (NROs) go to files of their own so that the files of the process modules do not change when a plugin is added or modified.
    auto is_dyn = [&](const nxa::Function& f) { const nxa::Module* m = prog.module_of(f.entry); return m && m->dynamic; };
    size_t main_insns = 0, nro_insns = 0;
    for (auto& f : prog.fns) (is_dyn(f) ? nro_insns : main_insns) += f.pcs.size();
    if (nfiles == 0) nfiles = std::max<size_t>(1, main_insns / 25000);
    const size_t nmain = nfiles;
    const size_t nnro = nro_insns ? std::max<size_t>(1, nro_insns / 250000 + 1) : 0;
    nfiles = nmain + nnro;
    fs::create_directories(outdir);
    std::vector<std::ofstream> files(nfiles);
    std::vector<std::string> bodies(nfiles);
    std::vector<std::set<uint64_t>> defined(nfiles), called(nfiles);
    std::vector<std::vector<uint64_t>> reg(nfiles);

    nxg::FnEnv env;
    env.is_entry = [&](uint64_t a) { return prog.by_entry.count(a) != 0; };
    env.fetch = [&](uint64_t a, uint32_t& w) { return prog.fetch(a, w); };
    env.is_noreturn = [&](uint64_t a) { auto it = prog.by_entry.find(a); return it != prog.by_entry.end() && prog.fns[it->second].noreturn; };
    size_t per = main_insns / nmain + 1, acc = 0, fidx = 0;
    size_t per_nro = nnro ? nro_insns / nnro + 1 : 1, acc_nro = 0, fidx_nro = 0;
    for (auto& f : prog.fns) {
        if (is_dyn(f)) {
            if (acc_nro >= per_nro * (fidx_nro + 1) && fidx_nro + 1 < nnro) ++fidx_nro;
            acc_nro += f.pcs.size();
        } else {
            if (acc >= per * (fidx + 1) && fidx + 1 < nmain) ++fidx;
            acc += f.pcs.size();
        }
        const size_t fi = is_dyn(f) ? nmain + fidx_nro : fidx;
        env.pcs = &f.pcs; env.tables = &f.tables; env.indirect_tail = &f.indirect_tail; env.pads = &f.pads;
        env.called = &called[fi];
        bodies[fi] += nxg::emit_function(env, f.entry);
        defined[fi].insert(f.entry);
        reg[fi].push_back(f.entry);
    }
    auto t2 = Clock::now();
    size_t bytes = 0;
    for (size_t i = 0; i < nfiles; ++i) {
        char name[64]; if (i < nmain) std::snprintf(name, sizeof name, "%s/gen_%04zu.cpp", outdir.c_str(), i); else std::snprintf(name, sizeof name, "%s/gen_nro_%04zu.cpp", outdir.c_str(), i - nmain);
        std::ostringstream out;
        out << nxg::generated_prologue();
        for (uint64_t t : called[i]) out << "void " << nxg::fn_name(t) << "(Ctx&);\n";
        out << bodies[i];
        out << "void nx_register_" << i << "(void (*reg)(uint64_t, GuestFn)) {\n";
        for (uint64_t e : reg[i]) { char b[96]; std::snprintf(b, sizeof b, "    reg(0x%llxull, %s);\n", (unsigned long long)e, nxg::fn_name(e).c_str()); out << b; }
        out << "}\n";
        bytes += bodies[i].size();
        write_if_changed(name, out.str());
    }
    {
        std::ofstream out(outdir + "/gen_program.cpp");
        out << "#include \"nxrt/rt.hpp\"\n#include <vector>\nusing namespace nxrt;\n";
        for (size_t i = 0; i < nfiles; ++i) out << "void nx_register_" << i << "(void (*reg)(uint64_t, GuestFn));\n";
        out << "namespace {\nstruct Tables {\n  std::vector<std::vector<GuestFn>> disp; std::vector<GeneratedModule> mods; std::vector<GeneratedExport> exps;\n";
        out << "  Tables();\n};\nTables* g_tables;\nvoid reg_fn(uint64_t a, GuestFn f) {\n  for (size_t m = 0; m < g_tables->mods.size(); ++m) {\n    auto& gm = g_tables->mods[m];\n";
        out << "    if (a >= gm.code_begin && a < gm.code_end) { g_tables->disp[m][(a - gm.code_begin) / 4] = f; return; }\n  }\n}\n";
        out << "Tables::Tables() {\n  g_tables = this;\n";
        for (auto& m : prog.mods) {
            char b[512];
            std::snprintf(b, sizeof b, "  disp.emplace_back(0x%llxull);\n  mods.push_back({\"%s\", 0x%llxull, 0x%llxull, 0x%llxull, nullptr, %u, \"%s\"});\n",
                (unsigned long long)((m.text_end - m.text_begin) / 4), m.name.c_str(), (unsigned long long)m.base, (unsigned long long)m.text_begin, (unsigned long long)m.text_end,
                m.dynamic ? 1u : 0u, m.build_id.c_str());
            out << b;
        }
        for (size_t i = 0; i < nfiles; ++i) out << "  nx_register_" << i << "(reg_fn);\n";
        out << "  for (size_t m = 0; m < mods.size(); ++m) mods[m].dispatch = disp[m].data();\n";
        for (auto& e : prog.exports) {
            std::string n; for (char ch : e.name) { if (ch == '"' || ch == '\\') n += '\\'; n += ch; }
            char b[64]; std::snprintf(b, sizeof b, "\", 0x%llxull});\n", (unsigned long long)e.addr);
            out << "  exps.push_back({\"" << n << b;
        }
        out << "}\n}\n";
        char b[256];
        std::snprintf(b, sizeof b, "const GeneratedProgram& nxrt::nxrt_generated_program() {\n  static Tables t;\n  static GeneratedProgram p{uint32_t(t.mods.size()), t.mods.data(), uint32_t(t.exps.size()), t.exps.data(), 0x%llxull};\n  return p;\n}\n", (unsigned long long)prog.entry);
        out << b;
    }
    {
        std::ofstream out(outdir + "/CMakeLists.txt");
        out << "# Generated by nx-gen. Needs the nxrecomp targets (nxrt_ops); pass -DNXRECOMP_ROOT=<nxrecomp checkout> when building standalone.\n"
               "cmake_minimum_required(VERSION 3.20)\nif(NOT CMAKE_PROJECT_NAME)\n  project(nx_generated CXX)\n  set(CMAKE_CXX_STANDARD 20)\nendif()\n"
               "if(NOT TARGET nxrt_ops)\n  if(NOT NXRECOMP_ROOT)\n    message(FATAL_ERROR \"add nxrecomp first or set NXRECOMP_ROOT\")\n  endif()\n  add_subdirectory(${NXRECOMP_ROOT} nxrecomp)\nendif()\n"
            << kStrictFlagsCMake
            << "file(GLOB NX_GEN_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/gen_*.cpp)\nadd_library(nx_generated STATIC ${NX_GEN_SOURCES})\n"
               "target_compile_options(nx_generated PRIVATE ${NX_GEN_FLAGS})\ntarget_link_libraries(nx_generated PUBLIC nxrt_ops)\n";
    }
    auto t3 = Clock::now();
    std::printf("codegen: %.1fs emit, %.1fs write; %zu files, %.1f MB of C++\n", std::chrono::duration<double>(t2 - t1).count(), std::chrono::duration<double>(t3 - t2).count(), nfiles, double(bytes) / 1e6);
    return st.undecodable_reached ? 3 : 0;
}
