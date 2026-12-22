#include "nxrt/ipc.hpp"
#include <cstring>

namespace nxrt {

namespace {
struct Rd {
    const uint8_t* p; size_t size, pos = 0; bool bad = false;
    uint32_t u32() { if (pos + 4 > size) { bad = true; return 0; } uint32_t v; std::memcpy(&v, p + pos, 4); pos += 4; return v; }
    uint64_t u64() { uint64_t lo = u32(); uint64_t hi = u32(); return lo | (hi << 32); }
};
void put32(std::vector<uint8_t>& v, uint32_t x) { uint8_t b[4]; std::memcpy(b, &x, 4); v.insert(v.end(), b, b + 4); }
}

bool ipc_parse(const uint8_t* msg, size_t size, uint64_t addr, IpcMessage& o, std::string& err) {
    Rd r{msg, size};
    uint32_t w0 = r.u32(), w1 = r.u32();
    o = IpcMessage{};
    o.type = w0 & 0xFFFF;
    uint32_t nx = (w0 >> 16) & 0xF, na = (w0 >> 20) & 0xF, nb = (w0 >> 24) & 0xF, nw = (w0 >> 28) & 0xF;
    uint32_t words = w1 & 0x3FF;
    o.recv_list_flags = (w1 >> 10) & 0xF;
    if (w1 >> 31) {
        uint32_t hd = r.u32();
        o.has_pid = hd & 1;
        uint32_t ncopy = (hd >> 1) & 0xF, nmove = (hd >> 5) & 0xF;
        if (o.has_pid) o.pid = r.u64();
        for (uint32_t i = 0; i < ncopy; i++) o.copy_handles.push_back(r.u32());
        for (uint32_t i = 0; i < nmove; i++) o.move_handles.push_back(r.u32());
    }
    for (uint32_t i = 0; i < nx; i++) {
        uint32_t a = r.u32(), lo = r.u32();
        IpcBufDesc d;
        d.counter = (a & 0x3F) | (((a >> 9) & 7) << 6);
        d.size = a >> 16;
        d.addr = lo | (uint64_t((a >> 12) & 0xF) << 32) | (uint64_t((a >> 6) & 7) << 36);
        o.x.push_back(d);
    }
    auto rd_map = [&](uint32_t n, std::vector<IpcBufDesc>& dst) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t sz = r.u32(), lo = r.u32(), pk = r.u32();
            IpcBufDesc d;
            d.size = sz | (uint64_t((pk >> 24) & 0xF) << 32);
            d.addr = lo | (uint64_t((pk >> 28) & 0xF) << 32) | (uint64_t((pk >> 2) & 7) << 36);
            d.flags = pk & 3;
            dst.push_back(d);
        }
    };
    rd_map(na, o.a); rd_map(nb, o.b); rd_map(nw, o.w);
    if (r.bad) { err = "IPC message truncated in descriptors"; return false; }
    // CMIF raw data is aligned to 16 bytes of the message address; the word count includes the padding.
    size_t rawbytes = size_t(words) * 4;
    size_t pad0 = 0;
    if (o.type < 8 && o.type != IPC_Close) { pad0 = (16 - ((addr + r.pos) & 0xF)) & 0xF; }
    size_t list_pos = r.pos + rawbytes;
    if (rawbytes) {
        if (pad0 > rawbytes) { err = "IPC raw data smaller than its alignment padding"; return false; }
        if (r.pos + rawbytes > size) { err = "IPC raw data exceeds message"; return false; }
        o.raw.assign(msg + r.pos + pad0, msg + r.pos + rawbytes);
    }
    uint32_t nc = o.recv_list_flags >= 2 ? o.recv_list_flags - 2 : 0;
    if (o.recv_list_flags == 2) nc = 1;
    if (o.recv_list_flags == 1) { err = "IPC inline receive list (flags=1) is not supported"; return false; }
    Rd c{msg, size, list_pos};
    for (uint32_t i = 0; i < nc; i++) {
        uint32_t lo = c.u32(), hi = c.u32();
        IpcBufDesc d; d.addr = lo | (uint64_t(hi & 0xFFFF) << 32); d.size = hi >> 16;
        o.c.push_back(d);
    }
    if (c.bad) { err = "IPC message truncated in receive list"; return false; }
    return true;
}

size_t ipc_encode_response(const IpcResponse& r, uint64_t addr, uint8_t* out, size_t cap) {
    std::vector<uint8_t> v;
    bool hd = !r.copy_handles.empty() || !r.move_handles.empty();
    uint32_t w0 = 0;
    size_t pos = 8 + (hd ? 4 + 4 * (r.copy_handles.size() + r.move_handles.size()) : 0);
    size_t pad0 = (16 - ((addr + pos) & 0xF)) & 0xF;
    size_t rawlen = (r.raw.size() + 3) & ~size_t(3);
    // The kernel counts the padding in front of the raw data and 16 - pad0 behind it (same as HW).
    size_t pad1 = 0x10 - pad0;
    uint32_t words = uint32_t((pad0 + rawlen + pad1) / 4);
    uint32_t w1 = (words & 0x3FF) | (hd ? 1u << 31 : 0);
    put32(v, w0); put32(v, w1);
    if (hd) {
        put32(v, uint32_t(r.copy_handles.size() << 1) | uint32_t(r.move_handles.size() << 5));
        for (auto h : r.copy_handles) put32(v, h);
        for (auto h : r.move_handles) put32(v, h);
    }
    v.insert(v.end(), pad0, 0);
    v.insert(v.end(), r.raw.begin(), r.raw.end());
    v.insert(v.end(), rawlen - r.raw.size() + pad1, 0);
    if (v.size() > cap) return 0;
    std::memcpy(out, v.data(), v.size());
    return v.size();
}

size_t ipc_encode_tipc_response(const IpcResponse& r, uint32_t type, uint32_t result, uint8_t* out, size_t cap) {
    std::vector<uint8_t> v;
    bool hd = !r.copy_handles.empty() || !r.move_handles.empty();
    size_t rawlen = (4 + r.raw.size() + 3) & ~size_t(3);
    put32(v, type & 0xFFFF);
    put32(v, uint32_t(rawlen / 4) | (hd ? 1u << 31 : 0));
    if (hd) {
        put32(v, uint32_t(r.copy_handles.size() << 1) | uint32_t(r.move_handles.size() << 5));
        for (auto h : r.copy_handles) put32(v, h);
        for (auto h : r.move_handles) put32(v, h);
    }
    put32(v, result);
    v.insert(v.end(), r.raw.begin(), r.raw.end());
    v.resize(v.size() + (rawlen - 4 - r.raw.size()), 0);
    if (v.size() > cap) return 0;
    std::memcpy(out, v.data(), v.size());
    return v.size();
}

bool cmif_parse_request(const IpcMessage& m, bool domain, CmifRequest& o, std::string& err) {
    o = CmifRequest{};
    const auto& raw = m.raw;
    size_t pos = 0;
    uint32_t dom_data = 0;
    if (domain) {
        if (raw.size() < 16) { err = "domain message without domain header"; return false; }
        o.domain = true;
        o.domain_cmd = raw[0];
        uint8_t nin = raw[1];
        uint16_t dsz; std::memcpy(&dsz, &raw[2], 2);
        std::memcpy(&o.object_id, &raw[4], 4);
        pos = 16;
        dom_data = dsz;
        if (o.domain_cmd == DOMAIN_Close) return true;
        if (o.domain_cmd != DOMAIN_SendMessage) { err = "unknown domain command " + std::to_string(o.domain_cmd); return false; }
        if (pos + dom_data + size_t(nin) * 4 > raw.size()) { err = "domain message shorter than its header claims"; return false; }
        for (uint8_t i = 0; i < nin; i++) { uint32_t id; std::memcpy(&id, &raw[pos + dom_data + 4 * i], 4); o.in_objects.push_back(id); }
    }
    if (raw.size() < pos + 16) { err = "CMIF message shorter than the SFCI header"; return false; }
    uint32_t magic; std::memcpy(&magic, &raw[pos], 4);
    if (magic != kSfci) { err = "CMIF request without SFCI magic"; return false; }
    std::memcpy(&o.cmd_id, &raw[pos + 8], 4);
    std::memcpy(&o.token, &raw[pos + 12], 4);
    size_t end = domain ? pos + dom_data : raw.size();
    if (end < pos + 16) { err = "domain data size smaller than SFCI"; return false; }
    o.payload.assign(raw.begin() + pos + 16, raw.begin() + end);
    return true;
}

void cmif_build_response(IpcResponse& r, bool domain, uint32_t result, const std::vector<uint8_t>& payload,
                         const std::vector<uint32_t>& objs) {
    r.raw.clear();
    if (domain) { put32(r.raw, uint32_t(objs.size())); put32(r.raw, 0); put32(r.raw, 0); put32(r.raw, 0); }
    put32(r.raw, kSfco); put32(r.raw, 0); put32(r.raw, result); put32(r.raw, 0);
    r.raw.insert(r.raw.end(), payload.begin(), payload.end());
    if (domain) for (auto id : objs) put32(r.raw, id);
}

} // namespace nxrt
