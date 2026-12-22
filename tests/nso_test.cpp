// Hand-built NSO0 and LZ4 streams; every expected value is computed by hand, not by the code under test.
#include "nxrt/nso.hpp"
#include <cstdio>
#include <cstring>
#include <vector>
using namespace nxrt;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static void put32(std::vector<uint8_t>& v, size_t o, uint32_t x) { std::memcpy(&v[o], &x, 4); }

int main() {
    // LZ4: token 0x40 = 4 literals "abcd", then offset 4 match length 0+4=4 -> "abcdabcd", final token 0x10: 1 literal 'Z'.
    const uint8_t lz[] = {0x40, 'a', 'b', 'c', 'd', 0x04, 0x00, 0x10, 'Z'};
    uint8_t out[9];
    CHECK(lz4_block_decompress(lz, sizeof lz, out, 9));
    CHECK(std::memcmp(out, "abcdabcdZ", 9) == 0);
    // Overlapping match: 1 literal 'x', offset 1, match 4+3 = 7 -> "xxxxxxxx".
    const uint8_t ov[] = {0x13, 'x', 0x01, 0x00};
    uint8_t o2[8];
    CHECK(lz4_block_decompress(ov, sizeof ov, o2, 8));
    CHECK(std::memcmp(o2, "xxxxxxxx", 8) == 0);
    // Wrong decompressed size is rejected.
    uint8_t o3[7];
    CHECK(!lz4_block_decompress(ov, sizeof ov, o3, 7));
    // Offset past the start is rejected.
    const uint8_t bad[] = {0x10, 'a', 0x05, 0x00};
    uint8_t o4[16];
    CHECK(!lz4_block_decompress(bad, sizeof bad, o4, 6));

    // NSO0 with an uncompressed text (8 bytes: b + MOD0 offset 8), rodata 0x10 bytes, data 4 bytes, bss 0x20.
    std::vector<uint8_t> f(0x100 + 8 + 0x10 + 4, 0);
    std::memcpy(&f[0], "NSO0", 4);
    put32(f, 0x10, 0x100); put32(f, 0x14, 0x0000); put32(f, 0x18, 8);        // text
    put32(f, 0x20, 0x108); put32(f, 0x24, 0x1000); put32(f, 0x28, 0x10);     // rodata at 0x1000
    put32(f, 0x30, 0x118); put32(f, 0x34, 0x2000); put32(f, 0x38, 4);        // data at 0x2000
    put32(f, 0x3C, 0x20);                                                    // bss
    put32(f, 0x100 + 4, 8);                                                  // MOD0 offset 8 -> inside text? (size 8) so invalid
    Nso n; std::string e;
    CHECK(parse_nso(f, n, e));
    CHECK(n.text.data.size() == 8 && n.rodata.mem_offset == 0x1000 && n.data.mem_offset == 0x2000);
    CHECK(n.bss_size == 0x20);
    CHECK(n.image_size() == 0x3000);   // 0x2000 + 4 + 0x20 = 0x2024 -> 0x3000
    CHECK(n.mod0_offset == 8);

    std::vector<uint8_t> bad2 = f; bad2[0] = 'X';
    Nso n2; CHECK(!parse_nso(bad2, n2, e));

    std::vector<LoadedModule> mods(2);
    mods[0].nso = n; mods[1].nso = n;
    layout_modules(mods, 0x8000000);
    CHECK(mods[0].base == 0x8000000 && mods[1].base == 0x8003000);
    // NRO0: header inside the text segment, segments contiguous; text 0x1000, rodata 0x1000, data 0x1000, bss 0x40, MOD0 at 0x1000
    std::vector<uint8_t> nro(0x3000, 0);
    std::memcpy(&nro[0x10], "NRO0", 4);
    put32(nro, 4, 0x1000);
    put32(nro, 0x20, 0);      put32(nro, 0x24, 0x1000);
    put32(nro, 0x28, 0x1000); put32(nro, 0x2c, 0x1000);
    put32(nro, 0x30, 0x2000); put32(nro, 0x34, 0x1000);
    put32(nro, 0x38, 0x40);
    for (int i = 0; i < 32; i++) nro[0x40 + i] = uint8_t(i + 1);
    std::memcpy(&nro[0x1000], "MOD0", 4);
    Nso r;
    CHECK(parse_nro(nro, r, e));
    CHECK(r.text.mem_offset == 0 && r.text.data.size() == 0x1000 && r.rodata.mem_offset == 0x1000 && r.data.mem_offset == 0x2000);
    CHECK(r.bss_size == 0x40 && r.mod0_offset == 0x1000 && r.build_id[0] == 1 && r.build_id[31] == 32);
    CHECK(r.image_size() == 0x4000);   // 0x2000 + 0x1000 + 0x40 -> 0x4000
    std::vector<uint8_t> gap = nro; put32(gap, 0x28, 0x1800);
    CHECK(!parse_nro(gap, r, e));      // rodata does not follow text
    std::vector<uint8_t> nomod = nro; nomod[0x1000] = 'X';
    CHECK(!parse_nro(nomod, r, e));
    std::vector<uint8_t> notnro = nro; notnro[0x10] = 'X';
    CHECK(!parse_nro(notnro, r, e));
    if (!fails) std::printf("nso_test: ok\n");
    return fails ? 1 : 0;
}
