// VP9 header composition: the boolean encoder against the specification's decoder, the probability delta coding for every
// (old, new) pair, and the frame context bookkeeping of the composer.
#include "../src/video/vp9_header.hpp"
#include <cstdio>
#include <cstdlib>
#include <random>
using namespace nxrt::vp9;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

// A bit reader over the byte stream matching the spec exactly (bit by bit).
struct BoolDecoder {
    const std::vector<uint8_t>& d; size_t bitpos = 8; uint32_t value, range = 255;
    explicit BoolDecoder(const std::vector<uint8_t>& b) : d(b), value(b[0]) {}
    uint32_t nextbit() { size_t byte = bitpos >> 3; uint32_t b = byte < d.size() ? (d[byte] >> (7 - (bitpos & 7))) & 1 : 0; bitpos++; return b; }
    bool read(int p) {
        uint32_t split = 1 + (((range - 1) * uint32_t(p)) >> 8); bool r;
        if (value < split) { range = split; r = false; } else { range -= split; value -= split; r = true; }
        while (range < 128) { range <<= 1; value = (value << 1) | nextbit(); }
        return r;
    }
    uint32_t literal(int n) { uint32_t v = 0; while (n--) v = (v << 1) | read(128); return v; }
};

int main() {
    // boolean encoder == spec decoder, random bits and probabilities (long runs of likely symbols exercise the carry)
    std::mt19937 rng(7);
    for (int round = 0; round < 50; round++) {
        BoolEncoder e; std::vector<std::pair<bool, int>> seq;
        for (int i = 0; i < 4000; i++) {
            int p = 1 + int(rng() % 255); bool bit = (rng() % 256) >= uint32_t(p) ? true : (rng() % 16 == 0);
            if (round % 5 == 0) { p = 252; bit = rng() % 40 == 0; }
            seq.emplace_back(bit, p); e.put(bit, p);
        }
        std::vector<uint8_t> out = e.finish();
        BoolDecoder d(out); CHECK(d.read(128) == false);       // marker bit
        for (auto& [bit, p] : seq) CHECK(d.read(p) == bit);
    }
    // delta coding: every pair is representable and the subexponential code decodes to the index
    for (int old = 1; old <= 255; old++) for (int nw = 1; nw <= 255; nw++) {
        if (nw == old) continue;
        int d = remap_prob_index(nw, old);
        CHECK(inv_remap_prob(d, old) == nw);
    }
    // frame contexts: a key frame resets them, so the same key frame composes to the same bytes
    Composer c; Frame f; f.key = true; f.show = true; f.width = 1920; f.height = 1080; f.tx_mode = 4; f.base_q = 60; f.first_level = 10;
    f.probs = default_probs(); f.probs.skip[1] = 200; f.probs.tx16[2] = 33;
    const uint8_t tiles[4] = {1, 2, 3, 4};
    auto key1 = c.compose(f, tiles, 4);
    CHECK(key1.size() > 10 && (key1[0] >> 6) == 2);            // frame marker
    CHECK(key1[key1.size() - 1] == 4 && key1[key1.size() - 4] == 1);
    CHECK(c.compose(f, tiles, 4) == key1);
    // an inter frame signals its differences once; the frame context it refreshes makes the next identical table cost nothing
    Frame g = f; g.key = false; g.sign_bias[1] = g.sign_bias[2] = g.sign_bias[3] = 0; g.probs.y_mode[5] = 3; g.probs.coef[100] = 77;
    auto first = c.compose(g, tiles, 4), second = c.compose(g, tiles, 4);
    CHECK(second.size() < first.size());
    std::puts("vp9_header_test OK");
    return 0;
}
