#include "nxrt/nso.hpp"
#include <cstdio>
#include <cstring>
#include <fstream>

namespace nxrt {
namespace {
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }  // little endian host assumed
}

bool lz4_block_decompress(const uint8_t* src, size_t ssize, uint8_t* dst, size_t usize) {
    size_t i = 0, o = 0;
    while (i < ssize) {
        uint8_t token = src[i++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do { if (i >= ssize) return false; b = src[i++]; lit += b; } while (b == 255);
        }
        if (i + lit > ssize || o + lit > usize) return false;
        std::memcpy(dst + o, src + i, lit); i += lit; o += lit;
        if (i >= ssize) break;                       // last sequence has literals only
        if (i + 2 > ssize) return false;
        size_t off = src[i] | (size_t(src[i + 1]) << 8); i += 2;
        size_t m = token & 15;
        if (m == 15) {
            uint8_t b;
            do { if (i >= ssize) return false; b = src[i++]; m += b; } while (b == 255);
        }
        m += 4;
        if (off == 0 || off > o || o + m > usize) return false;
        for (size_t k = 0; k < m; ++k, ++o) dst[o] = dst[o - off];   // overlap-safe byte copy
    }
    return o == usize;
}

bool parse_nso(const std::vector<uint8_t>& f, Nso& n, std::string& err) {
    if (f.size() < 0x100 || std::memcmp(f.data(), "NSO0", 4) != 0) { err = "not an NSO0 file"; return false; }
    uint32_t flags = rd32(&f[0xC]);
    NsoSegment* seg[3] = {&n.text, &n.rodata, &n.data};
    for (int s = 0; s < 3; ++s) {
        uint32_t fo = rd32(&f[0x10 + s * 16]), mo = rd32(&f[0x14 + s * 16]), sz = rd32(&f[0x18 + s * 16]);
        uint32_t cs = rd32(&f[0x60 + s * 4]);
        bool compressed = (flags >> s) & 1;
        size_t stored = compressed ? cs : sz;
        if (size_t(fo) + stored > f.size()) { err = "segment out of file"; return false; }
        seg[s]->mem_offset = mo;
        seg[s]->data.resize(sz);
        if (compressed) {
            if (!lz4_block_decompress(&f[fo], cs, seg[s]->data.data(), sz)) { err = "LZ4 stream is corrupt"; return false; }
        } else {
            std::memcpy(seg[s]->data.data(), &f[fo], sz);
        }
    }
    n.bss_size = rd32(&f[0x3C]);
    std::memcpy(n.build_id, &f[0x40], 32);
    if (n.text.data.size() >= 8) {
        uint32_t m = rd32(&n.text.data[4]);
        if (m + 8 <= n.text.data.size() + n.rodata.mem_offset &&  m < n.data.mem_offset + n.data.data.size() + n.bss_size)
            n.mod0_offset = m;
    }
    // .dynsym / .dynstr ranges are stored as (offset,size) pairs relative to rodata in the header.
    n.dynstr_offset = rd32(&f[0x98]); n.dynstr_size = rd32(&f[0x9C]);
    n.dynsym_offset = rd32(&f[0xA0]); n.dynsym_size = rd32(&f[0xA4]);
    return true;
}

bool read_nso(const std::string& path, Nso& n, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse_nso(f, n, err);
}

bool parse_nro(const std::vector<uint8_t>& f, Nso& n, std::string& err) {
    if (f.size() < 0x70 || std::memcmp(&f[0x10], "NRO0", 4) != 0) { err = "not an NRO0 file"; return false; }
    NsoSegment* seg[3] = {&n.text, &n.rodata, &n.data};
    uint32_t expect = 0;
    for (int s = 0; s < 3; ++s) {
        uint32_t off = rd32(&f[0x20 + s * 8]), sz = rd32(&f[0x24 + s * 8]);
        if (off != expect || size_t(off) + sz > f.size()) { err = "NRO segments are not contiguous or are cut short"; return false; }
        expect = off + sz;
        seg[s]->mem_offset = off;
        seg[s]->data.assign(f.begin() + off, f.begin() + off + sz);
    }
    n.bss_size = rd32(&f[0x38]);
    std::memcpy(n.build_id, &f[0x40], 32);
    uint32_t m = rd32(&f[4]);
    if (m + 8 <= expect && std::memcmp(&f[m], "MOD0", 4) == 0) n.mod0_offset = m;
    else { err = "NRO has no MOD0 header"; return false; }
    return true;
}

bool read_nro(const std::string& path, Nso& n, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse_nro(f, n, err);
}

uint32_t Nso::image_size() const {
    uint32_t end = data.mem_offset + uint32_t(data.data.size()) + bss_size;
    return (end + 0xFFF) & ~0xFFFu;
}

void layout_modules(std::vector<LoadedModule>& mods, uint64_t first_base) {
    uint64_t at = first_base;
    for (auto& m : mods) { m.base = at; at += m.nso.image_size(); }
}

} // namespace nxrt
