// IPC codec tests. Every expected value is computed by hand from the switchbrew layout, not by
// running the encoder.
#include "check.hpp"
#include "nxrt/ipc.hpp"
#include <cstring>
#include <vector>

using namespace nxrt;

static void put32(std::vector<uint8_t>& v, uint32_t x) { uint8_t b[4]; std::memcpy(b, &x, 4); v.insert(v.end(), b, b + 4); }
static uint32_t get32(const std::vector<uint8_t>& v, size_t o) { uint32_t x; std::memcpy(&x, &v[o], 4); return x; }

static void test_request_all_descriptors() {
    std::vector<uint8_t> m;
    put32(m, 0x01110004);        // type 4, 1 X, 1 A, 1 B, 0 W
    put32(m, 0x80000807);        // 7 raw words, recv list flags 2 (one C), handle descriptor present
    put32(m, 0x23);              // pid, 1 copy, 1 move
    put32(m, 0x55667788); put32(m, 0x11223344);   // pid
    put32(m, 0xAAAA0001);        // copy handle
    put32(m, 0xBBBB0002);        // move handle
    // X: counter 0x45 (low6=5, high3=1 at bit 9), addr 0x6881234560 (bits38:36=6 at bit 6, bits35:32=8 at bit 12), size 0x1234
    put32(m, 0x12348385); put32(m, 0x81234560);
    // A: size 0x100000010, addr 0x234567000, flags 1
    put32(m, 0x00000010); put32(m, 0x34567000); put32(m, 0x21000001);
    // B: size 0x40, addr 0x3F00002000, flags 3
    put32(m, 0x00000040); put32(m, 0x00002000); put32(m, 0xF000000F);
    // 4 bytes padding (raw data at 64), then SFCI
    put32(m, 0);
    put32(m, 0x49434653); put32(m, 0); put32(m, 0x1234); put32(m, 0xCAFE);
    put32(m, 0x11111111); put32(m, 0x22222222);
    // C: addr 0x123456780, size 0x100
    put32(m, 0x23456780); put32(m, 0x01000001);
    m.resize(0x100, 0);
    IpcMessage msg; std::string err;
    CHECK(ipc_parse(m.data(), m.size(), 0x1000, msg, err));
    CHECK_EQ(msg.type, 4u);
    CHECK(msg.has_pid);
    CHECK_EQ(msg.pid, 0x1122334455667788ull);
    CHECK_EQ(msg.copy_handles.size(), 1u); CHECK_EQ(msg.copy_handles[0], 0xAAAA0001u);
    CHECK_EQ(msg.move_handles.size(), 1u); CHECK_EQ(msg.move_handles[0], 0xBBBB0002u);
    CHECK_EQ(msg.x.size(), 1u);
    CHECK_EQ(msg.x[0].counter, 0x45u); CHECK_EQ(msg.x[0].size, 0x1234u); CHECK_EQ(msg.x[0].addr, 0x6881234560ull);
    CHECK_EQ(msg.a.size(), 1u);
    CHECK_EQ(msg.a[0].size, 0x100000010ull); CHECK_EQ(msg.a[0].addr, 0x234567000ull); CHECK_EQ(msg.a[0].flags, 1u);
    CHECK_EQ(msg.b.size(), 1u);
    CHECK_EQ(msg.b[0].size, 0x40ull); CHECK_EQ(msg.b[0].addr, 0x3F00002000ull); CHECK_EQ(msg.b[0].flags, 3u);
    CHECK_EQ(msg.w.size(), 0u);
    CHECK_EQ(msg.c.size(), 1u);
    CHECK_EQ(msg.c[0].addr, 0x123456780ull); CHECK_EQ(msg.c[0].size, 0x100ull);
    CHECK_EQ(msg.raw.size(), 24u);
    CmifRequest req;
    CHECK(cmif_parse_request(msg, false, req, err));
    CHECK_EQ(req.cmd_id, 0x1234u); CHECK_EQ(req.token, 0xCAFEu);
    CHECK_EQ(req.payload.size(), 8u);
    CHECK_EQ(get32(req.payload, 0), 0x11111111u); CHECK_EQ(get32(req.payload, 4), 0x22222222u);
}

static void test_alignment_depends_on_address() {
    // Same message but placed at address 0x1008: header(8)+nothing => raw starts at 0x1010: pad0 = 8.
    std::vector<uint8_t> m;
    put32(m, 0x00000004); put32(m, 0x00000006);
    // message address 0x1008: raw starts at pos 8 = address 0x1010, aligned -> pad0 = 0, so raw = 24 bytes.
    put32(m, 0x49434653); put32(m, 0); put32(m, 9); put32(m, 0); put32(m, 0xABCDEF01); put32(m, 0x02);
    IpcMessage msg; std::string err;
    CHECK(ipc_parse(m.data(), m.size(), 0x1008, msg, err));
    CHECK_EQ(msg.raw.size(), 24u);
    CmifRequest req; CHECK(cmif_parse_request(msg, false, req, err));
    CHECK_EQ(req.cmd_id, 9u); CHECK_EQ(req.payload.size(), 8u); CHECK_EQ(get32(req.payload, 0), 0xABCDEF01u);
    // At address 0x1000 raw starts at 0x1008: pad0 = 8, so 24 bytes of words leave 16 bytes of raw.
    CHECK(ipc_parse(m.data(), m.size(), 0x1000, msg, err));
    CHECK_EQ(msg.raw.size(), 16u);
}

static void test_truncated() {
    std::vector<uint8_t> m;
    put32(m, 0x00100004); put32(m, 0x0);           // claims one X descriptor but has none
    IpcMessage msg; std::string err;
    CHECK(!ipc_parse(m.data(), m.size(), 0x1000, msg, err));
    CHECK(!err.empty());
}

static void test_response_with_handles() {
    IpcResponse r;
    r.copy_handles = {0x11}; r.move_handles = {0x22};
    cmif_build_response(r, false, 0, {0xEF, 0xBE, 0xAD, 0xDE}, {});
    std::vector<uint8_t> out(0x100);
    size_t n = ipc_encode_response(r, 0x1000, out.data(), out.size());
    // 8 header + 4 handle desc + 8 handles = 20; pad0 = 12 (raw to 0x1020); raw 20 bytes; pad1 = 4.
    CHECK_EQ(n, 56u);
    out.resize(n);
    CHECK_EQ(get32(out, 0), 0u);
    CHECK_EQ(get32(out, 4), 0x80000009u);
    CHECK_EQ(get32(out, 8), 0x22u);
    CHECK_EQ(get32(out, 12), 0x11u); CHECK_EQ(get32(out, 16), 0x22u);
    for (int i = 20; i < 32; i++) CHECK_EQ(out[i], 0u);
    CHECK_EQ(get32(out, 32), 0x4F434653u);
    CHECK_EQ(get32(out, 36), 0u); CHECK_EQ(get32(out, 40), 0u); CHECK_EQ(get32(out, 44), 0u);
    CHECK_EQ(get32(out, 48), 0xDEADBEEFu);
    CHECK_EQ(get32(out, 52), 0u);
}

static void test_response_no_handles_and_error() {
    IpcResponse r;
    cmif_build_response(r, false, 0x202, {}, {});
    std::vector<uint8_t> out(0x100);
    size_t n = ipc_encode_response(r, 0x1000, out.data(), out.size());
    // header 8 -> raw at 0x1008+8=0x1010 aligned? 0x1008 -> pad0 = 8; raw 16; pad1 = 8 => words = (8+16+8)/4 = 8
    CHECK_EQ(n, 8u + 8 + 16 + 8);
    CHECK_EQ(get32(out, 4), 8u);
    CHECK_EQ(get32(out, 16), 0x4F434653u);
    CHECK_EQ(get32(out, 24), 0x202u);
    // does not fit
    CHECK_EQ(ipc_encode_response(r, 0x1000, out.data(), 16), 0u);
}

static void test_domain() {
    IpcMessage msg;
    // domain header: SendMessage, 1 in-object, data size 0x18, object id 3
    uint8_t dh[16] = {1, 1, 0x18, 0, 3, 0, 0, 0};
    msg.raw.assign(dh, dh + 16);
    put32(msg.raw, 0x49434653); put32(msg.raw, 0); put32(msg.raw, 7); put32(msg.raw, 0);
    put32(msg.raw, 0x1111); put32(msg.raw, 0x2222);
    put32(msg.raw, 5);                               // input object id
    CmifRequest req; std::string err;
    CHECK(cmif_parse_request(msg, true, req, err));
    CHECK(req.domain); CHECK_EQ(req.domain_cmd, 1u); CHECK_EQ(req.object_id, 3u);
    CHECK_EQ(req.cmd_id, 7u); CHECK_EQ(req.payload.size(), 8u);
    CHECK_EQ(req.in_objects.size(), 1u); CHECK_EQ(req.in_objects[0], 5u);
    // close
    IpcMessage cl; uint8_t ch[16] = {2, 0, 0, 0, 9, 0, 0, 0};
    cl.raw.assign(ch, ch + 16);
    CHECK(cmif_parse_request(cl, true, req, err));
    CHECK_EQ(req.domain_cmd, 2u); CHECK_EQ(req.object_id, 9u);
    // a domain message whose data size exceeds the raw data is rejected
    IpcMessage bad; uint8_t bh[16] = {1, 0, 0x40, 0, 1, 0, 0, 0};
    bad.raw.assign(bh, bh + 16); put32(bad.raw, 0x49434653);
    CHECK(!cmif_parse_request(bad, true, req, err));
    // response
    IpcResponse r;
    cmif_build_response(r, true, 0, {1, 2, 3, 4}, {4, 9});
    CHECK_EQ(r.raw.size(), 16u + 16 + 4 + 8);
    CHECK_EQ(get32(r.raw, 0), 2u);                    // number of output objects
    CHECK_EQ(get32(r.raw, 16), 0x4F434653u);
    CHECK_EQ(get32(r.raw, 32), 0x04030201u);
    CHECK_EQ(get32(r.raw, 36), 4u); CHECK_EQ(get32(r.raw, 40), 9u);
}

static void test_tipc_response() {
    IpcResponse r; r.move_handles = {0x99}; r.raw = {0x34, 0x12, 0, 0};
    std::vector<uint8_t> out(0x100);
    size_t n = ipc_encode_tipc_response(r, 17, 0, out.data(), out.size());
    // header 8 + handle descriptor 4 + handle 4 + result 4 + payload 4 = 24; type kept, 2 data words
    CHECK_EQ(n, 24u); out.resize(n);
    CHECK_EQ(get32(out, 0), 17u); CHECK_EQ(get32(out, 4), 0x80000002u);
    CHECK_EQ(get32(out, 8), 0x20u); CHECK_EQ(get32(out, 12), 0x99u);
    CHECK_EQ(get32(out, 16), 0u); CHECK_EQ(get32(out, 20), 0x1234u);
    IpcResponse e; std::vector<uint8_t> o2(0x100);
    n = ipc_encode_tipc_response(e, 16, 0x415, o2.data(), o2.size());   // error: just the result word
    CHECK_EQ(n, 12u); CHECK_EQ(get32(o2, 4), 1u); CHECK_EQ(get32(o2, 8), 0x415u);
    // request parsing: raw data follows the descriptors without padding
    std::vector<uint8_t> m; put32(m, 17); put32(m, 2); put32(m, 0x65732b00); put32(m, 0x74);
    IpcMessage msg; std::string err;
    CHECK(ipc_parse(m.data(), m.size(), 0x1004, msg, err));
    CHECK_EQ(msg.type, 17u); CHECK_EQ(msg.raw.size(), 8u); CHECK_EQ(get32(msg.raw, 0), 0x65732b00u);
}

int main() {
    test_tipc_response();
    test_request_all_descriptors();
    test_alignment_depends_on_address();
    test_truncated();
    test_response_with_handles();
    test_response_no_handles_and_error();
    test_domain();
    TEST_MAIN_END();
}
