#include "analysis.hpp"
#include "eh.hpp"
#include "nxrt/ops.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

namespace nxa {

using a64::Insn;
using a64::Op;

const char* origin_name(Origin o) {
    static const char* n[] = {"entry", "dynsym", "bl-target", "pointer-table", "code-address", "tail-call", "prologue-scan", "gap-scan", "eh-frame"};
    return n[size_t(o)];
}

const Module* Program::module_of(uint64_t a) const {
    for (auto& m : mods) if (m.contains(a)) return &m;
    return nullptr;
}

bool Program::fetch(uint64_t addr, uint32_t& w) const {
    const Module* m = module_of(addr);
    if (!m || !m->in_text(addr) || (addr & 3) || addr + 4 > m->text_end) return false;
    std::memcpy(&w, &m->image[addr - m->base], 4);
    return true;
}

namespace {

uint64_t rd64(const std::vector<uint8_t>& im, uint64_t off) { uint64_t v; std::memcpy(&v, &im[off], 8); return v; }
uint32_t rd32(const std::vector<uint8_t>& im, uint64_t off) { uint32_t v; std::memcpy(&v, &im[off], 4); return v; }

struct Sym { std::string name; uint64_t value; uint8_t info; uint16_t shndx; };

// Parse the dynamic section of one module: returns symbols and applies relocations that are resolvable.
struct DynInfo {
    std::vector<Sym> syms;
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0, relr = 0, relrsz = 0;
    std::vector<uint64_t> init_funcs;
};

bool parse_dynamic(Module& m, uint32_t mod0, DynInfo& di) {
    auto& im = m.image;
    if (mod0 + 8 > im.size() || std::memcmp(&im[mod0], "MOD0", 4) != 0) return false;
    int32_t dynoff; std::memcpy(&dynoff, &im[mod0 + 4], 4);
    uint64_t o = uint64_t(int64_t(mod0) + dynoff);
    uint64_t symtab = 0, strtab = 0, init = 0, fini = 0, initarr = 0, initarrsz = 0, finiarr = 0, finiarrsz = 0;
    for (; o + 16 <= im.size(); o += 16) {
        int64_t tag = int64_t(rd64(im, o)); uint64_t v = rd64(im, o + 8);
        if (tag == 0) break;
        switch (tag) {
        case 7: di.rela = v; break;
        case 8: di.relasz = v; break;
        case 23: di.jmprel = v; break;
        case 36: di.relr = v; break;
        case 35: di.relrsz = v; break;
        case 2: di.pltrelsz = v; break;
        case 6: symtab = v; break;
        case 5: strtab = v; break;
        case 12: init = v; break;
        case 13: fini = v; break;
        case 25: initarr = v; break;
        case 27: initarrsz = v; break;
        case 26: finiarr = v; break;
        case 28: finiarrsz = v; break;
        }
    }
    if (symtab && strtab > symtab && strtab <= im.size()) {
        size_t n = (strtab - symtab) / 24;
        for (size_t i = 0; i < n; ++i) {
            uint64_t so = symtab + i * 24;
            Sym s;
            uint32_t nameoff = rd32(im, so);
            s.info = im[so + 4]; s.shndx = uint16_t(im[so + 6] | (im[so + 7] << 8)); s.value = rd64(im, so + 8);
            if (strtab + nameoff < im.size()) s.name = reinterpret_cast<const char*>(&im[strtab + nameoff]);
            di.syms.push_back(std::move(s));
        }
    }
    if (init) di.init_funcs.push_back(m.base + init);
    if (fini) di.init_funcs.push_back(m.base + fini);
    (void)initarr; (void)initarrsz; (void)finiarr; (void)finiarrsz;   // pointers in them are relocated data, found by the pointer scan
    return true;
}

} // namespace

// ------------------------------------------------------------------------------------------------
namespace {

struct Analyzer {
    Program& p;
    std::vector<std::vector<uint8_t>> covered;       // per module, per text word
    std::unordered_map<uint64_t, Origin> entries;    // known function entries (address -> origin)
    std::unordered_set<uint64_t> noreturn;
    std::vector<uint64_t> worklist;                  // entries to (re)scan
    std::unordered_map<uint64_t, size_t> fn_index;   // entry -> index into fns
    std::vector<std::vector<uint32_t>> owner;        // per module word: entry of the first function that covered it
    std::unordered_set<uint64_t> bad_entries;        // candidates rejected (data)

    explicit Analyzer(Program& prog) : p(prog) { covered.resize(p.mods.size()); owner.resize(p.mods.size()); for (size_t i = 0; i < p.mods.size(); ++i) { covered[i].assign((p.mods[i].text_end - p.mods[i].text_begin) / 4, 0); owner[i].assign(covered[i].size(), 0); } }

    size_t mod_index(uint64_t a) const { for (size_t i = 0; i < p.mods.size(); ++i) if (p.mods[i].contains(a)) return i; return size_t(-1); }
    bool is_covered(uint64_t a) const {
        size_t mi = mod_index(a);
        if (mi == size_t(-1) || !p.mods[mi].in_text(a)) return false;
        return covered[mi][(a - p.mods[mi].text_begin) / 4];
    }
    uint32_t owner_of(uint64_t a) const { size_t mi = mod_index(a); return owner[mi][(a - p.mods[mi].text_begin) / 4]; }
    void mark(uint64_t a, uint64_t fn) { size_t mi = mod_index(a); size_t w = (a - p.mods[mi].text_begin) / 4; covered[mi][w] = 1; if (!owner[mi][w]) owner[mi][w] = uint32_t(fn); }
    void mark_unused(uint64_t a) { size_t mi = mod_index(a); covered[mi][(a - p.mods[mi].text_begin) / 4] = 1; }

    bool add_entry(uint64_t a, Origin o) {
        if ((a & 3) || !p.in_text(a)) return false;
        if (bad_entries.count(a)) return false;
        if (entries.emplace(a, o).second) { worklist.push_back(a); queued.insert(a); return true; }
        return false;
    }

    uint64_t read_img(uint64_t addr, unsigned size, bool sign) const {
        const Module* m = p.module_of(addr);
        if (!m || addr + size > m->base + m->image.size()) return ~0ull;
        uint64_t v = 0; std::memcpy(&v, &m->image[addr - m->base], size);
        if (sign && size < 8) { unsigned sh = 64 - size * 8; v = uint64_t(int64_t(v << sh) >> sh); }
        return v;
    }

    // ---- jump table recovery --------------------------------------------------------------------
    struct AV {
        enum K { Unk, Const, Load, Expr } k = Unk;
        uint64_t c = 0;                   // Const value; Load: table base; Expr: constant base
        unsigned esz = 0, lshift = 0; bool sgn = false;     // Load element size / index shift / sign
        uint64_t tbl = 0; unsigned tesz = 0, tshift = 0; bool tsgn = false;   // Expr: its load
        unsigned ext = 3, sh = 0;
    };

    bool resolve_jump_table(uint64_t br_pc, unsigned rn, std::vector<uint64_t>& out, uint64_t fn_entry) {
        fn_entry_hint = fn_entry;
        if (resolve_jt(br_pc, rn, out, 0)) return true;
        out.clear();
        return br_pc - fn_entry <= 0x4000 && resolve_jt(br_pc, rn, out, fn_entry);
    }
    // sim_from != 0: simulate registers linearly from that address (the table base may be set up in an earlier block)
    uint64_t fn_entry_hint = 0;
    bool table_bounded = false;     // the last resolved table had a bound check; an unbounded one is a read of a pointer table that may hold more entries than were recognised
    bool resolve_jt(uint64_t br_pc, unsigned rn, std::vector<uint64_t>& out, uint64_t sim_from) {
        // find block start: walk back until a control-flow instruction
        uint64_t start = br_pc;
        for (int k = 0; k < 40; ++k) {
            uint64_t prev = start - 4;
            uint32_t w;
            if (!p.fetch(prev, w)) break;
            Insn i = a64::decode(w, prev);
            if (a64::ends_block(i) || i.op == Op::BCond || i.op == Op::CBZ || i.op == Op::TBZ || i.op == Op::BL || i.op == Op::BLR) break;
            start = prev;
        }
        const uint64_t block_start = start;
        if (sim_from) start = sim_from;
        AV regs[32];
        auto get = [&](unsigned r) -> AV { return r == 31 ? AV{AV::Const, 0} : regs[r]; };
        for (uint64_t pc = start; pc < br_pc; pc += 4) {
            uint32_t w; p.fetch(pc, w);
            Insn i = a64::decode(w, pc);
            auto setr = [&](unsigned r, const AV& v) { if (r != 31) regs[r] = v; };
            auto kill = [&](unsigned r) { if (r != 31) regs[r] = AV{}; };
            switch (i.op) {
            case Op::Adr: setr(i.rd, AV{AV::Const, uint64_t(i.imm)}); break;
            case Op::MovWide: {
                if (i.sub == 2) setr(i.rd, AV{AV::Const, uint64_t(i.imm) << i.amt});
                else if (i.sub == 0) setr(i.rd, AV{AV::Const, ~(uint64_t(i.imm) << i.amt) & (i.sf ? ~0ull : 0xFFFFFFFFull)});
                else { AV a = get(i.rd); if (a.k == AV::Const) setr(i.rd, AV{AV::Const, (a.c & ~(0xFFFFull << i.amt)) | (uint64_t(i.imm) << i.amt)}); else kill(i.rd); }
                break;
            }
            case Op::AddSubImm: {
                AV a = get(i.rn);
                if (!i.s && a.k == AV::Const) setr(i.rd, AV{AV::Const, i.sub ? a.c - uint64_t(i.imm) : a.c + uint64_t(i.imm)});
                else if (i.rd != 31 || i.s) kill(i.rd);
                if (i.s) {}
                break;
            }
            case Op::LdStImm: {
                if (i.vec || !i.load) { if (i.mode) kill(i.rn); break; }
                AV b = get(i.rn);
                if (b.k == AV::Const && i.mode == 0) {
                    uint64_t v = read_img(b.c + uint64_t(i.imm), 1u << i.size, i.sgn);
                    if (v != ~0ull || true) { AV r{AV::Const, i.sf64 || !i.sgn ? v : (v & 0xFFFFFFFFull)}; if (v == ~0ull) r = AV{}; setr(i.rd, r); }
                } else kill(i.rd);
                break;
            }
            case Op::LdStReg: {
                if (i.vec || !i.load) break;
                AV b = get(i.rn);
                if (b.k == AV::Const) {
                    AV r; r.k = AV::Load; r.c = b.c; r.esz = 1u << i.size; r.sgn = i.sgn; r.lshift = i.amt;
                    if (i.ext == 6 || i.ext == 2 || i.ext == 3 || i.ext == 7) setr(i.rd, r); else kill(i.rd);
                    // the index register (rm) is the unknown part: signedness of the index extension is irrelevant for in-range indexes
                } else kill(i.rd);
                break;
            }
            case Op::AddSubShift: case Op::AddSubExt: {
                if (i.sub || i.s) { kill(i.rd); break; }
                AV a = get(i.rn), b = get(i.rm);
                unsigned ext = 3, sh = i.amt;
                if (i.op == Op::AddSubShift) { if (i.shtype != 0) { kill(i.rd); break; } }
                else ext = i.ext;
                if (a.k == AV::Const && b.k == AV::Load) {
                    AV r; r.k = AV::Expr; r.c = a.c; r.tbl = b.c; r.tesz = b.esz; r.tshift = b.lshift; r.tsgn = b.sgn; r.ext = ext; r.sh = sh;
                    setr(i.rd, r);
                } else if (a.k == AV::Load && b.k == AV::Const && i.op == Op::AddSubShift && i.amt == 0) {
                    AV r; r.k = AV::Expr; r.c = b.c; r.tbl = a.c; r.tesz = a.esz; r.tshift = a.lshift; r.tsgn = a.sgn; r.ext = 3; r.sh = 0;
                    setr(i.rd, r);
                } else if (a.k == AV::Const && b.k == AV::Const && i.op == Op::AddSubShift) {
                    setr(i.rd, AV{AV::Const, a.c + (b.c << i.amt)});
                } else kill(i.rd);
                break;
            }
            case Op::LogicShift:
                if (i.sub == 1 && i.rn == 31 && !i.inv && i.amt == 0) { setr(i.rd, get(i.rm)); break; }   // mov
                kill(i.rd); break;
            default: {
                // any other write to a general register invalidates it conservatively
                switch (i.op) {
                case Op::LogicImm: case Op::Bitfield: case Op::Extr: case Op::ShiftVar: case Op::CondSel: case Op::Dp1: case Op::Dp2: case Op::Dp3:
                case Op::AddSubCarry: case Op::Crc32: case Op::Mrs: case Op::FmovGp: case Op::FpToInt: kill(i.rd); break;
                default: break;
                }
                if (i.op == Op::LdLit && !i.vec) kill(i.rd);
                break;
            }
            }
            if (i.op == Op::LogicImm && i.sub == 1 && i.rn == 31) {   // mov xd, #bitmask
                if (i.rd != 31) regs[i.rd] = AV{AV::Const, uint64_t(i.imm)};
            }
        }
        AV t = get(rn);
        if (t.k != AV::Load && t.k != AV::Expr) return false;
        // bound
        int64_t count = -1;
        {
            uint64_t pc = block_start;
            int seen_b = 0;
            for (int k = 0; k < 14 && count < 0; ++k) {
                pc -= 4;
                uint32_t w; if (!p.fetch(pc, w)) break;
                Insn i = a64::decode(w, pc);
                if (i.op == Op::BCond && seen_b == 0 && (i.cond == 8 || i.cond == 9 || i.cond == 2 || i.cond == 3 || i.cond == 12 || i.cond == 13 || i.cond == 10 || i.cond == 11)) {
                    // scan back for the compare
                    uint64_t q = pc;
                    for (int j = 0; j < 8; ++j) {
                        q -= 4;
                        uint32_t w2; if (!p.fetch(q, w2)) break;
                        Insn c = a64::decode(w2, q);
                        if (c.op == Op::AddSubImm && c.s && c.sub) {
                            int64_t K = c.imm;
                            count = (i.cond == 8 || i.cond == 9 || i.cond == 12 || i.cond == 13) ? K + 1 : K;
                            if (i.cond == 10 || i.cond == 11) count = K;
                            break;
                        }
                        if (a64::ends_block(c)) break;
                    }
                    seen_b = 1;
                } else if (a64::ends_block(i) && i.op != Op::B) break;
            }
        }
        table_bounded = count >= 0;
        const unsigned tesz_ = t.k == AV::Load ? t.esz : t.tesz;
        const uint64_t cap = count >= 0 ? uint64_t(count) : (tesz_ == 1 ? 256 : 4096);
        if (count == 0) return false;
        for (uint64_t idx = 0; idx < cap; ++idx) {
            uint64_t v;
            if (t.k == AV::Load) {
                v = read_img(t.c + (idx << t.lshift), t.esz, t.sgn);
            } else {
                uint64_t e = read_img(t.tbl + (idx << t.tshift), t.tesz, t.tsgn);
                if (e == ~0ull) break;
                v = t.c + nxrt::ops::extend_val(e, t.ext, t.sh);
            }
            bool plausible = v != ~0ull && !(v & 3) && p.in_text(v);
            if (plausible && count < 0 && (v < fn_entry_hint || v > br_pc + 0x4000)) plausible = false;   // unbounded table: stay near the function
            if (!plausible) { if (count >= 0) return false; break; }
            out.push_back(v);
        }
        if (out.empty()) return false;
        return true;
    }

    // ---- function scan --------------------------------------------------------------------------
    struct ScanResult { std::vector<uint64_t> pcs; std::map<uint64_t, std::vector<uint64_t>> tables; std::set<uint64_t> itail; bool exits = false; size_t undecodable = 0; std::vector<uint64_t> calls, tails; size_t indirect_calls = 0; size_t data_after_call = 0; };

    void scan(uint64_t entry, ScanResult& r) {
        std::unordered_set<uint64_t> seen;
        std::vector<uint64_t> stack{entry};
        for (auto pr = p.eh_pads.equal_range(entry); pr.first != pr.second; ++pr.first) if (p.in_text(pr.first->second)) stack.push_back(pr.first->second);   // landing pads: entered by the unwinder only
        const bool near_ok = true; (void)near_ok;
        auto is_tail_target = [&](uint64_t t) {
            if (t == entry) return false;
            if (entries.count(t)) return true;
            if (t < entry || t >= entry + 0x40000) return true;
            return false;
        };
        while (!stack.empty()) {
            uint64_t pc = stack.back(); stack.pop_back();
            for (;;) {
                if (!seen.insert(pc).second) break;
                uint32_t w;
                if (!p.fetch(pc, w)) { r.exits = true; break; }       // ran off the text: treated as an exit
                Insn i = a64::decode(w, pc);
                r.pcs.push_back(pc);
                auto push_target = [&](uint64_t t) -> bool {       // returns true if intra-function
                    if (!p.in_text(t) || (t & 3)) { r.tails.push_back(t); r.exits = true; return false; }
                    if (is_tail_target(t)) { r.tails.push_back(t); return false; }
                    uint32_t ow = owner_of(t);
                    if (ow && ow != uint32_t(entry)) { r.tails.push_back(t); return false; }     // code already owned by another function: shared tail
                    stack.push_back(t); return true;
                };
                switch (i.op) {
                case Op::Undef: if (i.sub != 1) ++r.undecodable; goto next_path;
                case Op::B: {
                    uint64_t t = uint64_t(i.imm);
                    if (!push_target(t)) { if (!noreturn.count(t)) r.exits = true; }
                    goto next_path;
                }
                case Op::BCond: case Op::CBZ: case Op::TBZ: {
                    uint64_t t = uint64_t(i.imm);
                    if (!push_target(t)) { if (!noreturn.count(t)) r.exits = true; }
                    break;
                }
                case Op::BL: {
                    uint64_t t = uint64_t(i.imm);
                    r.calls.push_back(t);
                    if (noreturn.count(t)) goto next_path;
                    {   // inline data after the call (the callee consumes it through lr): the return address is not code
                        uint32_t nw;
                        if (p.fetch(pc + 4, nw)) { Insn ni = a64::decode(nw, pc + 4); if (ni.op == Op::Undef) { ++r.data_after_call; goto next_path; } }
                    }
                    break;
                }
                case Op::BLR: ++r.indirect_calls; break;
                case Op::BR: {
                    std::vector<uint64_t> tg;
                    if (i.rn != 30 && resolve_jump_table(pc, i.rn, tg, entry)) {
                        r.tables[pc] = tg;
                        // control also leaves the function when the table is not bounded (any other index is dispatched dynamically) or when a target is another function
                        if (!table_bounded) r.exits = true;
                        for (uint64_t t : tg) {
                            if (t != entry && entries.count(t)) { r.tails.push_back(t); if (!noreturn.count(t)) r.exits = true; }
                            else stack.push_back(t);
                        }
                    } else if (i.rn == 30) r.exits = true;
                    else { r.itail.insert(pc); r.exits = true; }
                    goto next_path;
                }
                case Op::RET: r.exits = true; goto next_path;
                case Op::Brk: goto next_path;
                default: break;
                }
                pc += 4;
                if (entries.count(pc) && pc != entry) {       // flows into another function: a tail call
                    r.tails.push_back(pc); r.exits = true;
                    break;
                }
            }
        next_path:;
        }
        std::sort(r.pcs.begin(), r.pcs.end());
    }

    void commit(uint64_t entry, ScanResult& r, bool first) {
        Function f;
        f.entry = entry; f.origin = entries[entry];
        f.pcs = std::move(r.pcs); f.tables = std::move(r.tables); f.indirect_tail = std::move(r.itail);
        for (auto pr = p.eh_pads.equal_range(entry); pr.first != pr.second; ++pr.first) if (std::binary_search(f.pcs.begin(), f.pcs.end(), pr.first->second)) f.pads.push_back(pr.first->second);
        std::sort(f.pads.begin(), f.pads.end()); f.pads.erase(std::unique(f.pads.begin(), f.pads.end()), f.pads.end());
        f.noreturn = !r.exits;
        for (uint64_t pc : f.pcs) mark(pc, entry);
        for (uint64_t t : r.calls) add_entry(t, Origin::BlTarget);
        for (uint64_t t : r.tails) add_entry(t, Origin::TailCall);
        if (first) { fn_index[entry] = p.fns.size(); p.fns.push_back(std::move(f)); }
        else p.fns[fn_index[entry]] = std::move(f);
    }

    // Callers map for noreturn propagation: callee -> functions that call or tail call it.
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> callers;
    std::unordered_set<uint64_t> queued;           // entries currently in the worklist

    // Coverage is only ever added while functions are rescanned; rebuild it from the final function bodies
    // (a rescan that stops at a newly known noreturn call uncovers the words after it).
    void rebuild_cover() {
        for (size_t i = 0; i < covered.size(); ++i) { std::fill(covered[i].begin(), covered[i].end(), 0); std::fill(owner[i].begin(), owner[i].end(), 0); }
        for (auto& f : p.fns) for (uint64_t pc : f.pcs) mark(pc, f.entry);
    }

    // PLT stub `adrp x16,P; ldr x17,[x16,#o]; add x16,x16,#o; br x17` whose GOT slot is bound to a noreturn symbol.
    bool plt_noreturn(uint64_t t) {
        uint32_t w[4]; Insn i[4];
        for (int k = 0; k < 4; ++k) { if (!p.fetch(t + 4 * k, w[k])) return false; i[k] = a64::decode(w[k], t + 4 * k); }
        if (i[0].op != Op::Adr || i[0].rd != 16 || i[1].op != Op::LdStImm || !i[1].load || i[1].rn != 16 || i[1].rd != 17 || i[3].op != Op::BR || i[3].rn != 17) return false;
        auto it = p.got_names.find(uint64_t(i[0].imm) + uint64_t(i[1].imm));
        if (it == p.got_names.end()) return false;
        const std::string& n = it->second;
        static const char* exact[] = {"abort", "exit", "_exit", "_Exit", "quick_exit", "longjmp", "_longjmp", "siglongjmp", "__stack_chk_fail", "__cxa_throw",
            "__cxa_rethrow", "__cxa_bad_cast", "__cxa_bad_typeid", "__cxa_pure_virtual", "__cxa_call_unexpected", "__cxa_deleted_virtual", "_ZSt9terminatev",
            "_ZSt10unexpectedv", "__assert_fail", "__assert", "_ZSt17__throw_bad_allocv", "_ZSt25__throw_bad_function_callv", "__cxa_end_cleanup", "_Unwind_Resume"};
        for (const char* e : exact) if (n == e) return true;
        if (n.rfind("_ZN2nn4diag6detail", 0) == 0 && (n.find("Abort") != std::string::npos || n.find("UnexpectedDefault") != std::string::npos)) return true;
        return n.rfind("_ZSt19__throw_", 0) == 0 || n.rfind("_ZSt20__throw_", 0) == 0 || n.rfind("_ZSt21__throw_", 0) == 0 || n.rfind("_ZSt24__throw_", 0) == 0 ||
               n.rfind("_ZSt16__throw_", 0) == 0 || n.rfind("_ZSt17__throw_", 0) == 0 || n.rfind("_ZSt18__throw_", 0) == 0;
    }

    void run_worklist() {
        while (!worklist.empty()) {
            uint64_t e = worklist.back(); worklist.pop_back(); queued.erase(e);
            auto it = fn_index.find(e);
            bool first = it == fn_index.end();
            ScanResult r;
            scan(e, r);
            if (std::getenv("NX_TRACE")) { static size_t cnt = 0; if (++cnt % 2000 == 0 || r.pcs.size() > 20000) std::fprintf(stderr, "scan #%zu entry %llx size %zu worklist %zu fns %zu\n", cnt, (unsigned long long)e, r.pcs.size(), worklist.size(), p.fns.size()); }
            Origin org = entries[e];
            if (first && r.undecodable && (org == Origin::PointerTable || org == Origin::CodeAddress || org == Origin::PrologueScan)) {
                entries.erase(e); bad_entries.insert(e);       // a data word that merely looks like a code pointer
                continue;
            }
            bool was_nr = !first && p.fns[it->second].noreturn;
            std::vector<uint64_t> targets = r.calls; targets.insert(targets.end(), r.tails.begin(), r.tails.end());
            bool now_nr = (!r.exits && !r.pcs.empty()) || plt_noreturn(e);
            // tail callee that never returns contributes no exit: handled by the optimistic fixpoint below
            commit(e, r, first);
            if (now_nr) p.fns[fn_index[e]].noreturn = true;
            for (uint64_t t : targets) callers[t].insert(e);
            if (now_nr && !was_nr) {
                noreturn.insert(e);
                for (uint64_t c : callers[e]) if (fn_index.count(c) && queued.insert(c).second) worklist.push_back(c);   // rescan callers: the fallthrough after the call disappears
            }
            p.stats.indirect_calls += 0;
        }
    }
};

} // namespace

void discover(Program& p) {
    Analyzer a(p);
    // seeds
    for (auto& m : p.mods) a.add_entry(m.text_begin, Origin::Entry);
    for (auto& e : p.exports) if (p.in_text(e.addr)) a.add_entry(e.addr, Origin::DynSym);
    for (uint64_t f : p.eh_fdes) a.add_entry(f, Origin::Eh);
    a.run_worklist();
    auto resplit = [&]() {
        // functions that swallowed the entry of another function (it was discovered later): rescan them
        for (int pass = 0; pass < 6; ++pass) {
            size_t n = 0;
            for (auto& f : p.fns) {
                for (uint64_t pc : f.pcs) if (pc != f.entry && a.entries.count(pc)) { if (a.queued.insert(f.entry).second) a.worklist.push_back(f.entry); ++n; break; }
            }
            if (!n) break;
            a.run_worklist();
        }
    };
    resplit();
    for (int round = 0; round < 8; ++round) {
        size_t before = p.fns.size();
        // pointer scan over rodata/data of every module
        for (auto& m : p.mods) {
            uint64_t lo = m.text_end - m.base, hi = m.image.size();
            for (uint64_t off = (lo + 7) & ~7ull; off + 8 <= hi; off += 8) {
                uint64_t v = rd64(m.image, off);
                if ((v & 3) || !p.in_text(v)) continue;
                if (a.is_covered(v)) continue;
                a.add_entry(v, Origin::PointerTable);
            }
        }
        // code addresses materialized by adrp/add and adr
        for (size_t fi = 0; fi < p.fns.size(); ++fi) {
            std::unordered_map<unsigned, uint64_t> page;
            const Function& f = p.fns[fi];
            for (uint64_t pc : f.pcs) {
                uint32_t w; p.fetch(pc, w);
                Insn i = a64::decode(w, pc);
                if (i.op == Op::Adr) {
                    if (p.in_text(uint64_t(i.imm)) && !(i.imm & 3) && !a.is_covered(uint64_t(i.imm))) a.add_entry(uint64_t(i.imm), Origin::CodeAddress);
                    page[i.rd] = uint64_t(i.imm);
                } else if (i.op == Op::AddSubImm && !i.sub && !i.s) {
                    auto it = page.find(i.rn);
                    if (it != page.end()) {
                        uint64_t v = it->second + uint64_t(i.imm);
                        if (!(v & 3) && p.in_text(v) && !a.is_covered(v)) a.add_entry(v, Origin::CodeAddress);
                        page[i.rd] = v;
                    } else page.erase(i.rd);
                } else if (i.rd != 31) page.erase(i.rd);
            }
        }
        a.run_worklist();
        resplit();
        a.rebuild_cover();
        // prologue scan of uncovered text
        for (size_t mi = 0; mi < p.mods.size(); ++mi) {
            auto& m = p.mods[mi];
            for (uint64_t pc = m.text_begin; pc < m.text_end; pc += 4) {
                if (a.covered[mi][(pc - m.text_begin) / 4]) continue;
                uint32_t w; p.fetch(pc, w);
                Insn i = a64::decode(w, pc);
                bool prologue = false;
                if (i.op == Op::LdStPair && !i.load && i.mode == 2 && i.rn == 31 && !i.vec && i.imm < 0) prologue = true;      // stp ..., [sp, #-N]!
                if (i.op == Op::LdStPair && !i.load && i.mode == 2 && i.rn == 31 && i.vec && i.imm < 0) prologue = true;
                if (i.op == Op::AddSubImm && i.sub && !i.s && i.rd == 31 && i.rn == 31) prologue = true;                       // sub sp, sp, #N
                if (!prologue) continue;
                // the word before must be code end / padding, not a covered mid-function instruction
                uint32_t pw = 0;
                if (pc > m.text_begin && a.covered[mi][(pc - 4 - m.text_begin) / 4]) {
                    p.fetch(pc - 4, pw);
                    Insn pi = a64::decode(pw, pc - 4);
                    if (!(a64::ends_block(pi))) continue;
                }
                if (a.entries.count(pc)) continue;
                // trial scan: reject if it runs into undecodable words
                Analyzer::ScanResult r;
                a.entries[pc] = Origin::PrologueScan;
                a.scan(pc, r);
                a.entries.erase(pc);
                if (r.undecodable) { a.bad_entries.insert(pc); continue; }
                a.add_entry(pc, Origin::PrologueScan);
                a.run_worklist();
            }
        }
        a.rebuild_cover();
        // gap scan: the first decodable instruction of every uncovered run (code only reachable through pointers
        // computed at run time, e.g. lazy-binding stubs). Rejected if the trial scan hits an undecodable word.
        for (size_t mi = 0; mi < p.mods.size(); ++mi) {
            auto& m = p.mods[mi];
            uint64_t pc = m.text_begin;
            while (pc < m.text_end) {
                if (a.covered[mi][(pc - m.text_begin) / 4]) { pc += 4; continue; }
                uint64_t run = pc;
                while (run < m.text_end && !a.covered[mi][(run - m.text_begin) / 4]) run += 4;
                uint64_t cand = pc;
                for (; cand < run; cand += 4) {
                    uint32_t w; p.fetch(cand, w);
                    Insn i = a64::decode(w, cand);
                    bool pad = (i.op == Op::Undef && i.sub == 1) || (i.op == Op::Hint && i.sub == 0);
                    if (!pad) break;
                }
                pc = run;
                if (cand >= run || a.entries.count(cand) || a.bad_entries.count(cand)) continue;
                Analyzer::ScanResult r;
                a.entries[cand] = Origin::GapScan;
                a.scan(cand, r);
                a.entries.erase(cand);
                if (r.undecodable || r.pcs.empty() || (r.pcs.size() < 2 && !(r.tails.size() == 1 || r.exits))) { a.bad_entries.insert(cand); continue; }
                a.add_entry(cand, Origin::GapScan);
                a.run_worklist();
            }
        }
        if (p.fns.size() == before) break;
    }
    // finalize
    std::sort(p.fns.begin(), p.fns.end(), [](const Function& x, const Function& y) { return x.entry < y.entry; });
    p.by_entry.clear();
    for (size_t i = 0; i < p.fns.size(); ++i) p.by_entry[p.fns[i].entry] = i;
    Stats& s = p.stats;
    s = Stats{};
    for (auto& m : p.mods) s.text_words += (m.text_end - m.text_begin) / 4;
    s.relocs = 0; for (auto& m : p.mods) s.relocs += m.n_relocs;
    for (auto& f : p.fns) {
        ++s.by_origin[size_t(f.origin)];
        s.insns_total += f.pcs.size();
        s.jump_tables += f.tables.size();
        for (auto& t : f.tables) s.jump_table_targets += t.second.size();
        s.indirect_tail_calls += f.indirect_tail.size();
        for (uint64_t pc : f.pcs) {
            uint32_t w; p.fetch(pc, w);
            Insn i = a64::decode(w, pc);
            if (i.op == Op::Undef && i.sub != 1) { if (w == 0xe7ffdefeu) ++s.trap_words; else ++s.undecodable_reached; }
            if (i.op == Op::BLR) ++s.indirect_calls;
        }
    }
    for (size_t mi = 0; mi < p.mods.size(); ++mi)
        for (uint8_t c : a.covered[mi]) { if (c) ++s.insns_unique; else ++s.text_words_unreached; }
}

bool analyze(const std::string& dir, const std::vector<std::string>& names, Program& out, std::string& err, const std::vector<NroSpec>& nros) {
    std::vector<nxrt::LoadedModule> lm(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
        lm[i].name = names[i];
        if (!nxrt::read_nso(dir + "/" + names[i], lm[i].nso, err)) return false;
    }
    nxrt::layout_modules(lm);
    for (const NroSpec& ns : nros) {   // plugins keep the base they were given; their names show in the module table
        nxrt::LoadedModule l; l.name = ns.name; l.base = ns.base;
        if (!nxrt::read_nro(ns.path, l.nso, err)) return false;
        lm.push_back(std::move(l));
    }
    out.mods.clear();
    for (size_t li = 0; li < lm.size(); ++li) {
        auto& l = lm[li];
        Module m;
        m.dynamic = li >= names.size();
        { static const char* hx = "0123456789abcdef"; for (int b = 0; b < 32; ++b) { m.build_id += hx[l.nso.build_id[b] >> 4]; m.build_id += hx[l.nso.build_id[b] & 15]; } }
        m.name = l.name; m.base = l.base;
        const auto& n = l.nso;
        m.text_begin = l.base + n.text.mem_offset; m.text_end = m.text_begin + n.text.data.size();
        m.end = l.base + n.image_size();
        size_t filesz = n.data.mem_offset + n.data.data.size();
        m.image.assign(std::max<size_t>(filesz, n.rodata.mem_offset + n.rodata.data.size()) + 16, 0);
        std::memcpy(&m.image[n.text.mem_offset], n.text.data.data(), n.text.data.size());
        std::memcpy(&m.image[n.rodata.mem_offset], n.rodata.data.data(), n.rodata.data.size());
        std::memcpy(&m.image[n.data.mem_offset], n.data.data.data(), n.data.data.size());
        out.mods.push_back(std::move(m));
    }
    // exports and relocations
    std::vector<DynInfo> dyn(out.mods.size());
    std::unordered_map<std::string, uint64_t> global;
    for (size_t i = 0; i < out.mods.size(); ++i) {
        uint32_t mod0 = lm[i].nso.mod0_offset;
        if (!parse_dynamic(out.mods[i], mod0, dyn[i])) { err = "module " + out.mods[i].name + ": no valid MOD0 / dynamic section"; return false; }
        for (auto& s : dyn[i].syms) {
            if (s.shndx == 0 || s.name.empty()) continue;
            uint8_t bind = s.info >> 4;
            uint64_t addr = out.mods[i].base + s.value;
            out.exports.push_back({s.name, addr});
            if ((bind == 1 || bind == 2) && !out.mods[i].dynamic) global.emplace(s.name, addr);
        }
        for (uint64_t f : dyn[i].init_funcs) out.exports.push_back({"__init_" + out.mods[i].name, f});
    }
    for (size_t i = 0; i < out.mods.size(); ++i) {
        Module& m = out.mods[i];
        auto apply = [&](uint64_t tab, uint64_t sz) {
            for (uint64_t o = tab; o + 24 <= tab + sz && o + 24 <= m.image.size(); o += 24) {
                uint64_t off = rd64(m.image, o), info = rd64(m.image, o + 8); int64_t add = int64_t(rd64(m.image, o + 16));
                uint32_t type = uint32_t(info), symi = uint32_t(info >> 32);
                if (off + 8 > m.image.size()) continue;
                uint64_t val;
                if (type == 1027) val = m.base + uint64_t(add);
                else if (type == 257 || type == 1025 || type == 1026) {
                    if (symi >= dyn[i].syms.size()) continue;
                    const Sym& s = dyn[i].syms[symi];
                    uint64_t S;
                    if (s.shndx != 0) S = m.base + s.value;
                    else { auto it = global.find(s.name); if (it == global.end()) continue; S = it->second; }
                    val = S + (type == 257 ? uint64_t(add) : 0);
                } else continue;
                std::memcpy(&m.image[off], &val, 8);
                ++m.n_relocs;
                if (type != 1027 && symi < dyn[i].syms.size() && !dyn[i].syms[symi].name.empty()) out.got_names[m.base + off] = dyn[i].syms[symi].name;
            }
        };
        apply(dyn[i].rela, dyn[i].relasz);
        apply(dyn[i].jmprel, dyn[i].pltrelsz);
        if (dyn[i].relr) {   // RELR: an even entry is the address of a relative relocation, an odd one a bitmap of the 63 words after it
            uint64_t where = 0;
            auto rel = [&](uint64_t off) {
                if (off + 8 > m.image.size()) return;
                uint64_t val = m.base + rd64(m.image, off);
                std::memcpy(&m.image[off], &val, 8);
                ++m.n_relocs;
            };
            for (uint64_t o = dyn[i].relr; o + 8 <= dyn[i].relr + dyn[i].relrsz && o + 8 <= m.image.size(); o += 8) {
                uint64_t e = rd64(m.image, o);
                if ((e & 1) == 0) { rel(e); where = e + 8; }
                else { for (unsigned b = 0; (e >> 1) >> b; ++b) if (((e >> 1) >> b) & 1) rel(where + 8ull * b); where += 8ull * 63; }
            }
        }
    }
    size_t eh_fdes = 0;
    for (size_t i = 0; i < out.mods.size(); ++i) {       // C++ exception tables: function starts and landing pads
        EhInfo eh;
        if (!read_eh(out.mods[i], lm[i].nso.mod0_offset, eh)) continue;
        out.eh_fdes.insert(eh.fde_starts.begin(), eh.fde_starts.end());
        for (auto& pr : eh.pads) out.eh_pads.insert(pr);
        eh_fdes += eh.n_fdes;
    }
    out.entry = out.mods[0].text_begin;
    discover(out);
    out.stats.eh_fdes = eh_fdes;
    for (auto& pr : out.eh_pads) {
        auto it = out.by_entry.find(pr.first);
        bool found = false;
        if (it != out.by_entry.end()) for (uint64_t a : out.fns[it->second].pads) if (a == pr.second) found = true;
        if (found) ++out.stats.eh_pads; else ++out.stats.eh_pads_lost;
    }
    return true;
}

} // namespace nxa
