// host1x command stream parser: the engine sees (THI_METHOD0, THI_METHOD1) pairs however the writes are encoded.
#include "nxrt/video.hpp"
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>
using namespace nxrt;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

struct Recorder : VideoEngine {
    std::vector<std::pair<uint32_t, uint32_t>> calls;
    void method(uint32_t m, uint32_t a) override { calls.emplace_back(m, a); }
};

static uint32_t hdr(uint32_t op, uint32_t off, uint32_t val) { return (op << 28) | (off << 16) | val; }

int main() {
    Recorder r; Host1xStream s(&r);
    // SETCL to class 0xF0 (NVDEC), then INCR of two words at THI offset 0x10: METHOD0, METHOD1 -> one engine call
    const uint32_t a[] = {hdr(0, 0, 0xF0 << 6), hdr(1, 0x10, 2), 0x100, 0xDEAD};
    s.push(a, 4);
    CHECK(r.calls.size() == 1 && r.calls[0].first == 0x100 && r.calls[0].second == 0xDEAD);
    // immediate writes; a NONINCR run that rewrites METHOD1 three times; a MASK write of METHOD0 and METHOD1
    const uint32_t b[] = {hdr(4, 0x10, 0xC0), hdr(4, 0x11, 1),
                          hdr(4, 0x10, 0x80), hdr(2, 0x11, 3), 7, 8, 9,
                          hdr(3, 0x10, 0x3), 0x101, 0x55};
    s.push(b, sizeof(b) / 4);
    CHECK(r.calls.size() == 6);
    CHECK(r.calls[1] == std::make_pair(0xC0u, 1u));
    CHECK(r.calls[2] == std::make_pair(0x80u, 7u) && r.calls[3] == std::make_pair(0x80u, 8u) && r.calls[4] == std::make_pair(0x80u, 9u));
    CHECK(r.calls[5] == std::make_pair(0x101u, 0x55u));
    // a stream split across two command buffers continues where it stopped
    const uint32_t c1[] = {hdr(1, 0x10, 2), 0x170}, c2[] = {0x1234};
    s.push(c1, 2); s.push(c2, 1);
    CHECK(r.calls.size() == 7 && r.calls[6] == std::make_pair(0x170u, 0x1234u));
    // writes of the host1x class (syncpoint increments) reach no engine
    const uint32_t d[] = {hdr(0, 0, 0x01 << 6), hdr(4, 0x11, 5), hdr(0, 0, 0xF0 << 6)};
    s.push(d, 3);
    CHECK(r.calls.size() == 7);
    std::puts("host1x_test OK");
    return 0;
}
