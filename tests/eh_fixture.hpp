// A hand-built module with C++ exception tables (MOD0, .eh_frame_hdr, a CIE "zPLR", FDEs and LSDAs) and A64 code that throws the way the Itanium unwinder
// ends an unwind: restore sp, load a landing-pad address, `br` to it. Shared by eh_gen (writes the C++ for the code) and eh_test (analysis checks and run).
//
//   TOP  0x10000: bl F                       returns what F returns
//   F    0x10100: bl M; x0 = 1; ret          landing pad 0x10114: x0 = 42; ret
//   M    0x10200: bl G; x0 = 2; ret          landing pad 0x10214: x0 = 7;  ret   (a pad that is not the target: the exception must pass through M)
//   G    0x10300: sp -= 32; x30 = 0x10114; mov sp, (sp + 48) (back into F's frame); ret   (the libunwind jumpto ending: `mov sp, xN ; ret`)
//   G2   0x10400: sp -= 32; sp += 48; br 0x10108, which is no landing pad
#pragma once
#include "analysis.hpp"
#include "eh.hpp"
#include <cstdint>
#include <cstring>

namespace ehfix {

constexpr uint64_t kBase = 0x10000, kTop = 0x10000, kF = 0x10100, kPadF = 0x10114, kM = 0x10200, kPadM = 0x10214, kG = 0x10300, kG2 = 0x10400, kNotPad = 0x10108;
constexpr uint32_t kMod0 = 0x800, kHdr = 0x900, kFrame = 0xa00, kLsda = 0xc00;

inline uint32_t bl(uint64_t pc, uint64_t t) { return 0x94000000u | uint32_t(((t - pc) >> 2) & 0x3ffffff); }

inline nxa::Module make_module() {
    nxa::Module m;
    m.name = "eh"; m.base = kBase; m.text_begin = kBase; m.text_end = kBase + 0x500; m.end = kBase + 0x2000;
    m.image.assign(0x1000, 0);
    auto w32 = [&](uint64_t off, uint32_t v) { std::memcpy(&m.image[off], &v, 4); };
    auto code = [&](uint64_t a, uint32_t w) { w32(a - kBase, w); };
    const uint32_t stp = 0xa9bf7bfd, ldp = 0xa8c17bfd, ret = 0xd65f03c0, br16 = 0xd61f0200;
    code(kTop, stp); code(kTop + 4, bl(kTop + 4, kF)); code(kTop + 8, ldp); code(kTop + 12, ret);
    code(kF, stp); code(kF + 4, bl(kF + 4, kM)); code(kF + 8, 0xd2800020); code(kF + 12, ldp); code(kF + 16, ret);
    code(kPadF, 0xd2800540); code(kPadF + 4, ldp); code(kPadF + 8, ret);
    code(kM, stp); code(kM + 4, bl(kM + 4, kG)); code(kM + 8, 0xd2800040); code(kM + 12, ldp); code(kM + 16, ret);
    code(kPadM, 0xd28000e0); code(kPadM + 4, ldp); code(kPadM + 8, ret);
    code(kG, 0xd10083ff); code(kG + 4, 0xd2a00030); code(kG + 8, 0xf2802290); code(kG + 12, 0xaa1003fe); code(kG + 16, 0x9100c3f1); code(kG + 20, 0x9100023f); code(kG + 24, ret);
    code(kG2, 0xd10083ff); code(kG2 + 4, 0xd2a00030); code(kG2 + 8, 0xf2802110); code(kG2 + 12, 0x9100c3ff); code(kG2 + 16, br16);   // 0x10108
    // MOD0: offsets are relative to the MOD0 address
    std::memcpy(&m.image[kMod0], "MOD0", 4);
    w32(kMod0 + 4, 0x100); w32(kMod0 + 8, 0x200); w32(kMod0 + 12, 0x200); w32(kMod0 + 16, kHdr - kMod0); w32(kMod0 + 20, kHdr + 0x40 - kMod0); w32(kMod0 + 24, 0);
    // .eh_frame: CIE "zPLR" (personality udata4, LSDA and FDE pointers pcrel sdata4), FDEs for F and M
    uint64_t o = kFrame;
    const uint64_t cie = o;
    w32(o, 0); o += 4;                                    // length patched below
    w32(o, 0); o += 4;                                    // CIE id
    m.image[o++] = 1;                                     // version
    std::memcpy(&m.image[o], "zPLR", 5); o += 5;
    m.image[o++] = 4; m.image[o++] = 0x78; m.image[o++] = 30;   // code alignment 4, data alignment -8, return register x30
    m.image[o++] = 7;                                     // augmentation data length
    m.image[o++] = 0x03; w32(o, 0x1234); o += 4;          // personality
    m.image[o++] = 0x1b; m.image[o++] = 0x1b;             // LSDA encoding, FDE encoding
    while ((o - cie) % 8) m.image[o++] = 0;
    w32(cie, uint32_t(o - cie - 4));
    auto fde = [&](uint64_t pc, uint64_t range, uint64_t lsda) {
        const uint64_t at = o;
        w32(o, 0); o += 4;
        w32(o, uint32_t(o - cie)); o += 4;                // CIE pointer: distance back from this field
        w32(o, uint32_t(int32_t(int64_t(pc) - int64_t(kBase + o)))); o += 4;          // pc_begin, pcrel
        w32(o, uint32_t(range)); o += 4;
        m.image[o++] = 4;                                 // augmentation data length
        w32(o, lsda ? uint32_t(int32_t(int64_t(kBase + lsda) - int64_t(kBase + o))) : 0u); o += 4;
        while ((o - at) % 8) m.image[o++] = 0;
        w32(at, uint32_t(o - at - 4));
        return at;
    };
    const uint64_t fdeF = fde(kF, 0x20, kLsda), fdeM = fde(kM, 0x20, kLsda + 0x20);
    w32(o, 0);                                            // terminator
    // LSDAs: no landing-pad base, no type table, uleb call-site encoding, one call site `bl` -> pad
    auto lsda = [&](uint64_t at, uint64_t start, uint64_t pad) {
        m.image[at] = 0xff; m.image[at + 1] = 0xff; m.image[at + 2] = 0x01; m.image[at + 3] = 4;
        m.image[at + 4] = uint8_t(start); m.image[at + 5] = 4; m.image[at + 6] = uint8_t(pad); m.image[at + 7] = 0;
    };
    lsda(kLsda, 0x4, 0x14);                               // F: call at +4, pad at +0x14 (0x10114)
    lsda(kLsda + 0x20, 0x4, 0x14);                        // M: call at +4, pad at +0x14 (0x10214)
    // .eh_frame_hdr: pcrel sdata4 frame pointer, udata4 count, datarel sdata4 table
    o = kHdr;
    m.image[o++] = 1; m.image[o++] = 0x1b; m.image[o++] = 0x03; m.image[o++] = 0x3b;
    w32(o, uint32_t(int32_t(int64_t(kFrame) - int64_t(o)))); o += 4;
    w32(o, 2); o += 4;
    w32(o, uint32_t(int32_t(int64_t(kF) - int64_t(kBase + kHdr)))); o += 4; w32(o, uint32_t(int32_t(int64_t(fdeF) - int64_t(kHdr)))); o += 4;
    w32(o, uint32_t(int32_t(int64_t(kM) - int64_t(kBase + kHdr)))); o += 4; w32(o, uint32_t(int32_t(int64_t(fdeM) - int64_t(kHdr)))); o += 4;
    return m;
}

inline nxa::Program make_program() {
    nxa::Program p;
    p.mods.push_back(make_module());
    nxa::EhInfo eh;
    nxa::read_eh(p.mods[0], kMod0, eh);
    p.eh_fdes.insert(eh.fde_starts.begin(), eh.fde_starts.end());
    for (auto& pr : eh.pads) p.eh_pads.insert(pr);
    p.entry = kBase;
    nxa::discover(p);
    return p;
}

} // namespace ehfix
