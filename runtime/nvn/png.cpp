#include "png.hpp"
#include <algorithm>
#include <cstdio>
#include <vector>
namespace nxrt::nvn {
namespace {
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0) {
    static uint32_t t[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t x = i; for (int k = 0; k < 8; k++) x = (x & 1) ? 0xEDB88320u ^ (x >> 1) : x >> 1; t[i] = x; } init = true; }
    c = ~c; for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 255] ^ (c >> 8); return ~c;
}
void be32(std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s)); }
void chunk(FILE* f, const char* type, const std::vector<uint8_t>& d) {
    std::vector<uint8_t> b; be32(b, uint32_t(d.size())); b.insert(b.end(), type, type + 4); b.insert(b.end(), d.begin(), d.end());
    be32(b, crc32(b.data() + 4, b.size() - 4));
    std::fwrite(b.data(), 1, b.size(), f);
}
}
bool write_png(const std::string& path, uint32_t w, uint32_t h, const uint8_t* rgba) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr; be32(ihdr, w); be32(ihdr, h); ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    chunk(f, "IHDR", ihdr);
    std::vector<uint8_t> raw; raw.reserve((size_t(w) * 4 + 1) * h);
    for (uint32_t y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), rgba + size_t(y) * w * 4, rgba + size_t(y + 1) * w * 4); }
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t pos = 0; uint32_t a = 1, b = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    while (pos < raw.size() || raw.empty()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n >= raw.size() ? 1 : 0); z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + long(pos), raw.begin() + long(pos + n)); pos += n;
        if (raw.empty()) break;
    }
    be32(z, (b << 16) | a);
    chunk(f, "IDAT", z); chunk(f, "IEND", {});
    return std::fclose(f) == 0;
}
}
