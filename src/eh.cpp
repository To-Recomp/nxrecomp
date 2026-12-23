#include "eh.hpp"
#include <cstring>

namespace nxa {
namespace {

struct Reader {
    const Module& m; uint64_t pos;
    bool ok = true;
    bool avail(uint64_t n) const { return pos >= m.base && pos + n <= m.base + m.image.size(); }
    uint64_t fixed(unsigned n) { if (!avail(n)) { ok = false; return 0; } uint64_t v = 0; std::memcpy(&v, &m.image[pos - m.base], n); pos += n; return v; }
    uint64_t uleb() {
        uint64_t v = 0; unsigned sh = 0;
        for (;;) { if (!avail(1) || sh > 63) { ok = false; return 0; } uint8_t b = m.image[pos++ - m.base]; v |= uint64_t(b & 0x7f) << sh; sh += 7; if (!(b & 0x80)) break; }
        return v;
    }
    int64_t sleb() {
        uint64_t v = 0; unsigned sh = 0; uint8_t b = 0;
        for (;;) { if (!avail(1) || sh > 63) { ok = false; return 0; } b = m.image[pos++ - m.base]; v |= uint64_t(b & 0x7f) << sh; sh += 7; if (!(b & 0x80)) break; }
        if (sh < 64 && (b & 0x40)) v |= ~0ull << sh;
        return int64_t(v);
    }
};

} // namespace

bool read_eh_pointer(const Module& m, uint8_t enc, uint64_t& pos, uint64_t datarel, uint64_t& value) {
    if (enc == 0xff) { value = 0; return true; }
    Reader r{m, pos};
    const uint64_t field = pos;
    uint64_t v;
    switch (enc & 0x0f) {
    case 0x00: v = r.fixed(8); break;
    case 0x01: v = r.uleb(); break;
    case 0x02: v = r.fixed(2); break;
    case 0x03: v = r.fixed(4); break;
    case 0x04: v = r.fixed(8); break;
    case 0x09: v = uint64_t(r.sleb()); break;
    case 0x0a: v = uint64_t(int64_t(int16_t(r.fixed(2)))); break;
    case 0x0b: v = uint64_t(int64_t(int32_t(r.fixed(4)))); break;
    case 0x0c: v = r.fixed(8); break;
    default: return false;
    }
    if (!r.ok) return false;
    switch (enc & 0x70) {
    case 0x00: break;
    case 0x10: v += field; break;
    case 0x30: v += datarel; break;
    default: return false;
    }
    if (enc & 0x80) {          // indirect: the value is the address of the pointer
        Reader q{m, v}; v = q.fixed(8); if (!q.ok) return false;
    }
    pos = r.pos; value = v;
    return true;
}

namespace {

// One FDE: records its start and the landing pads of its LSDA.
bool read_fde(const Module& m, uint64_t fde, EhInfo& out) {
    Reader r{m, fde};
    uint64_t len = r.fixed(4);
    if (len == 0 || len == 0xffffffffull) return false;
    const uint64_t body = r.pos, end = body + len;
    uint64_t cie_field = r.pos; uint32_t back = uint32_t(r.fixed(4));
    if (!r.ok || back == 0) return false;
    uint64_t cie = cie_field - back;
    // CIE: length, id, version, augmentation, code/data alignment, return address register, augmentation data
    Reader c{m, cie};
    uint64_t clen = c.fixed(4); if (clen == 0 || clen == 0xffffffffull) return false;
    c.fixed(4);                                                    // CIE id
    uint8_t ver = uint8_t(c.fixed(1));
    std::string aug;
    for (;;) { uint8_t ch = uint8_t(c.fixed(1)); if (!c.ok) return false; if (!ch) break; aug += char(ch); if (aug.size() > 8) return false; }
    if (ver >= 4) c.fixed(2);                                       // address size, segment size
    c.uleb(); c.sleb();
    if (ver == 1) c.fixed(1); else c.uleb();
    uint8_t fde_enc = 0, lsda_enc = 0xff;
    if (!aug.empty() && aug[0] == 'z') {
        uint64_t alen = c.uleb(); uint64_t aend = c.pos + alen;
        for (size_t i = 1; i < aug.size() && c.ok; ++i) {
            if (aug[i] == 'R') fde_enc = uint8_t(c.fixed(1));
            else if (aug[i] == 'L') lsda_enc = uint8_t(c.fixed(1));
            else if (aug[i] == 'P') { uint8_t pe = uint8_t(c.fixed(1)); uint64_t pv; if (!read_eh_pointer(m, pe, c.pos, 0, pv)) return false; }
            else if (aug[i] == 'S' || aug[i] == 'B') {}
            else return false;
        }
        c.pos = aend;
    } else if (!aug.empty()) return false;
    if (!c.ok) return false;
    // FDE: pc_begin, pc_range, augmentation data (LSDA pointer)
    uint64_t pc_begin, pc_range;
    if (!read_eh_pointer(m, fde_enc, r.pos, 0, pc_begin)) return false;
    if (!read_eh_pointer(m, uint8_t(fde_enc & 0x0f), r.pos, 0, pc_range)) return false;
    out.fde_starts.insert(pc_begin);
    ++out.n_fdes;
    if (aug.empty() || aug[0] != 'z') return true;
    uint64_t alen = r.uleb(); uint64_t aend = r.pos + alen;
    if (!r.ok || lsda_enc == 0xff || alen == 0) return true;
    uint64_t lsda;
    if (!read_eh_pointer(m, lsda_enc, r.pos, 0, lsda)) return false;
    (void)aend; (void)end;
    if (lsda == 0) return true;
    // LSDA: landing-pad base, type-table encoding, call-site encoding and length, then the call-site records
    Reader l{m, lsda};
    uint8_t lp_enc = uint8_t(l.fixed(1));
    uint64_t lpstart = pc_begin;
    if (lp_enc != 0xff && !read_eh_pointer(m, lp_enc, l.pos, 0, lpstart)) return false;
    uint8_t tt_enc = uint8_t(l.fixed(1));
    if (tt_enc != 0xff) l.uleb();
    uint8_t cs_enc = uint8_t(l.fixed(1));
    uint64_t cs_len = l.uleb();
    if (!l.ok) return false;
    ++out.n_lsda;
    uint64_t cs_end = l.pos + cs_len;
    while (l.pos < cs_end) {
        uint64_t start, length, pad;
        if (!read_eh_pointer(m, uint8_t(cs_enc & 0x0f), l.pos, 0, start) || !read_eh_pointer(m, uint8_t(cs_enc & 0x0f), l.pos, 0, length) ||
            !read_eh_pointer(m, uint8_t(cs_enc & 0x0f), l.pos, 0, pad)) return false;
        l.uleb();                                                    // action
        if (!l.ok) return false;
        if (pad) out.pads.emplace(pc_begin, lpstart + pad);
    }
    return true;
}

} // namespace

bool read_eh(const Module& m, uint32_t mod0, EhInfo& out) {
    Reader r{m, m.base + mod0};
    if (!r.avail(24) || std::memcmp(&m.image[mod0], "MOD0", 4) != 0) return false;
    int32_t hdr_off, hdr_end;
    std::memcpy(&hdr_off, &m.image[mod0 + 16], 4); std::memcpy(&hdr_end, &m.image[mod0 + 20], 4);
    if (hdr_off <= 0 || hdr_end <= hdr_off) return false;
    const uint64_t hdr = m.base + uint64_t(int64_t(mod0) + hdr_off);
    Reader h{m, hdr};
    if (h.fixed(1) != 1) return false;
    uint8_t ptr_enc = uint8_t(h.fixed(1)), cnt_enc = uint8_t(h.fixed(1)), tab_enc = uint8_t(h.fixed(1));
    uint64_t eh_frame, count;
    if (!h.ok || !read_eh_pointer(m, ptr_enc, h.pos, hdr, eh_frame) || !read_eh_pointer(m, cnt_enc, h.pos, hdr, count)) return false;
    if (tab_enc == 0xff) return false;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t loc, fde;
        if (!read_eh_pointer(m, tab_enc, h.pos, hdr, loc) || !read_eh_pointer(m, tab_enc, h.pos, hdr, fde)) { ++out.n_bad; break; }
        if (!read_fde(m, fde, out)) ++out.n_bad;
    }
    return true;
}

} // namespace nxa
