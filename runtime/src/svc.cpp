// Supervisor calls. Argument/result registers follow switchbrew's raw SVC ABI (x0..x7 in/out).
// Unimplemented numbers abort naming the SVC.
#include "nxrt/services.hpp"
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>

namespace nxrt {

namespace {
const char* svc_name(uint32_t n) {
    static const char* names[0x80] = {};
    static bool init = false;
    if (!init) {
        init = true;
        struct { int n; const char* s; } t[] = {
            {0x01,"SetHeapSize"},{0x02,"SetMemoryPermission"},{0x03,"SetMemoryAttribute"},{0x04,"MapMemory"},{0x05,"UnmapMemory"},
            {0x06,"QueryMemory"},{0x07,"ExitProcess"},{0x08,"CreateThread"},{0x09,"StartThread"},{0x0A,"ExitThread"},
            {0x0B,"SleepThread"},{0x0C,"GetThreadPriority"},{0x0D,"SetThreadPriority"},{0x0E,"GetThreadCoreMask"},
            {0x0F,"SetThreadCoreMask"},{0x10,"GetCurrentProcessorNumber"},{0x11,"SignalEvent"},{0x12,"ClearEvent"},
            {0x13,"MapSharedMemory"},{0x14,"UnmapSharedMemory"},{0x15,"CreateTransferMemory"},{0x16,"CloseHandle"},
            {0x17,"ResetSignal"},{0x18,"WaitSynchronization"},{0x19,"CancelSynchronization"},{0x1A,"ArbitrateLock"},
            {0x1B,"ArbitrateUnlock"},{0x1C,"WaitProcessWideKeyAtomic"},{0x1D,"SignalProcessWideKey"},{0x1E,"GetSystemTick"},
            {0x1F,"ConnectToNamedPort"},{0x20,"SendSyncRequestLight"},{0x21,"SendSyncRequest"},
            {0x22,"SendSyncRequestWithUserBuffer"},{0x23,"SendAsyncRequestWithUserBuffer"},{0x24,"GetProcessId"},
            {0x25,"GetThreadId"},{0x26,"Break"},{0x27,"OutputDebugString"},{0x28,"ReturnFromException"},{0x29,"GetInfo"},
            {0x2A,"FlushEntireDataCache"},{0x2B,"FlushDataCache"},{0x2C,"MapPhysicalMemory"},{0x2D,"UnmapPhysicalMemory"},
            {0x30,"GetResourceLimitLimitValue"},{0x31,"GetResourceLimitCurrentValue"},{0x32,"SetThreadActivity"},
            {0x33,"GetThreadContext3"},{0x34,"WaitForAddress"},{0x35,"SignalToAddress"},{0x36,"SynchronizePreemptionState"},
            {0x37,"GetResourceLimitPeakValue"},{0x40,"CreateSession"},{0x41,"AcceptSession"},{0x42,"ReplyAndReceiveLight"},
            {0x43,"ReplyAndReceive"},{0x44,"ReplyAndReceiveWithUserBuffer"},{0x45,"CreateEvent"},{0x53,"CreateInterruptEvent"},
            {0x70,"CreatePort"},{0x71,"ManageNamedPort"},{0x72,"ConnectToPort"},
        };
        for (auto& e : t) names[e.n] = e.s;
    }
    return n < 0x80 && names[n] ? names[n] : "?";
}
constexpr uint32_t kHeapAlign = 0x200000;
}

std::string Process::dump_threads() {
    static const char* kinds[] = {"running", "WaitSynchronization", "ArbitrateLock", "WaitProcessWideKey", "WaitForAddress", "SleepThread"};
    std::string out;
    std::lock_guard<std::mutex> lk(lock);
    for (auto& t : threads_) {
        if (!t->started || t->exited) continue;
        char b[256];
        std::snprintf(b, sizeof b, "  thread '%s' tid=%" PRIu64 " prio %d: %s (addr 0x%" PRIx64 ") last svc 0x%02X (%s) lr=0x%" PRIx64 "\n",
                      t->name.c_str(), t->tid, t->priority, kinds[int(t->wait)], t->wait_addr, t->last_svc, svc_name(t->last_svc), t->last_pc_hint);
        out += b;
        // guest call chain: lr, then the saved (x29, x30) pairs of the frame-pointer chain (racy read of a running thread, best effort)
        std::string chain = "      stack: lr=0x" + [&] { char x[24]; std::snprintf(x, sizeof x, "%" PRIx64, t->ctx.x[30]); return std::string(x); }();
        uint64_t fp = t->ctx.x[29];
        for (int d = 0; d < 12 && fp && (fp & 7) == 0 && mem.is_accessible(fp, 16, MP_R); d++) {
            uint64_t next = mem.read<uint64_t>(fp), ret = mem.read<uint64_t>(fp + 8);
            char x[32]; std::snprintf(x, sizeof x, " 0x%" PRIx64, ret); chain += x;
            if (next <= fp) break;
            fp = next;
        }
        out += chain + "\n";
    }
    return out;
}

void Process::note_ipc(const char* service, const char* command, uint64_t ns) {
    std::lock_guard<std::mutex> lk(ipc_prof_mtx_);
    auto& e = ipc_prof_[std::string(service) + "::" + command];
    e.first++; e.second += ns;
}

// Time per supervisor call (blocking waits included) of every thread, and per IPC command, since the previous report.
std::string Process::profile_report(double seconds) {
    std::string out;
    char b[200];
    {
        std::lock_guard<std::mutex> lk(lock);
        for (auto& t : threads_) {
            if (!t->started || t->exited) continue;
            std::vector<std::pair<uint64_t, int>> v;
            for (int i = 0; i < 128; i++) { uint64_t dn = t->prof_n[i] - t->prof_prev_n[i]; if (dn) v.push_back({t->prof_ns[i] - t->prof_prev_ns[i], i}); }
            if (v.empty()) continue;
            std::sort(v.rbegin(), v.rend());
            uint64_t calls = 0, ns = 0;
            for (auto& e : v) { calls += t->prof_n[e.second] - t->prof_prev_n[e.second]; ns += e.first; }
            std::snprintf(b, sizeof b, "  %s: %" PRIu64 " svc, %.2f s of %.0f s in svc, guest code/other %.2f s; top:", t->name.c_str(), calls, ns / 1e9, seconds, seconds - ns / 1e9);
            out += b;
            for (size_t i = 0; i < v.size() && i < 3; i++) {
                int k = v[i].second;
                std::snprintf(b, sizeof b, " %s x%" PRIu64 " %.2fs;", svc_name(uint32_t(k)), t->prof_n[k] - t->prof_prev_n[k], v[i].first / 1e9);
                out += b;
            }
            out += "\n";
            for (int i = 0; i < 128; i++) { t->prof_prev_n[i] = t->prof_n[i]; t->prof_prev_ns[i] = t->prof_ns[i]; }
        }
    }
    std::map<std::string, std::pair<uint64_t, uint64_t>> ipc;
    { std::lock_guard<std::mutex> lk(ipc_prof_mtx_); ipc.swap(ipc_prof_); }
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto& e : ipc) v.push_back({e.second.second, e.first});
    std::sort(v.rbegin(), v.rend());
    for (size_t i = 0; i < v.size() && i < 8; i++) { auto& e = ipc[v[i].second]; std::snprintf(b, sizeof b, "  ipc %-52s x%-7" PRIu64 " %.3f s\n", v[i].second.c_str(), e.first, e.second / 1e9); out += b; }
    return out;
}

void Process::svc(KThread& t, uint32_t imm) {
    t.last_svc = imm;
    t.last_pc_hint = t.ctx.x[30];
    svc_count_++;
    if (terminating_) throw ProcessExit{0};
    if (cfg.trace_svc)
        log("svc", "[%s] > %s(0x%02X) x0=0x%" PRIx64 " x1=0x%" PRIx64 " x2=0x%" PRIx64 " x3=0x%" PRIx64 " lr=0x%" PRIx64,
            t.name.c_str(), svc_name(imm), imm, t.ctx.x[0], t.ctx.x[1], t.ctx.x[2], t.ctx.x[3], t.ctx.x[30]);
    {
        ThreadPark::Scope in_runtime(t.park);
        if (cfg.dump_seconds > 0 && imm < 128) {
            auto t0 = std::chrono::steady_clock::now();
            struct Done { KThread& t; uint32_t imm; std::chrono::steady_clock::time_point t0; ~Done() { t.prof_n[imm]++; t.prof_ns[imm] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); } } done{t, imm, t0};
            do_svc_(t, imm);
        } else
            do_svc_(t, imm);
    }
    watch_check("svc", svc_name(imm));
    if (cfg.trace_svc)
        log("svc", "[%s] < %s = 0x%" PRIx64 " x1=0x%" PRIx64 " x2=0x%" PRIx64, t.name.c_str(), svc_name(imm), t.ctx.x[0], t.ctx.x[1], t.ctx.x[2]);
}

static std::string read_cstr(Process& p, uint64_t addr, size_t maxlen) {
    std::string s;
    for (size_t i = 0; i < maxlen; i++) {
        if (!p.mem.is_accessible(addr + i, 1, MP_R)) break;
        char ch = char(*p.mem.host(addr + i));
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

Result Process::get_info(KThread& t, uint32_t id0, uint32_t, uint64_t id1, uint64_t& out) {
    (void)t;
    switch (id0) {
    case 0: out = npdm.core_mask(); return 0;
    case 1: out = npdm.priority_mask(); return 0;
    case 2: out = layout::kAliasBase; return 0;
    case 3: out = layout::kAliasSize; return 0;
    case 4: out = layout::kHeapBase; return 0;
    case 5: out = layout::kHeapSize; return 0;
    case 6: out = layout::kTotalMemory; return 0;
    case 7: {
        uint64_t code = 0;
        for (auto& m : modules) code += m.nso.image_size();
        out = code + mem.mapped_bytes(); return 0; }
    case 8: out = 0; return 0;
    case 10: out = 0; return 0;
    case 11:
        if (id1 > 3) return rc::InvalidCombination;
        { std::lock_guard<std::mutex> lk(lock);
          rng_state_ ^= rng_state_ << 13; rng_state_ ^= rng_state_ >> 7; rng_state_ ^= rng_state_ << 17;
          out = rng_state_ * 0x2545F4914F6CDD1Dull; }
        return 0;
    case 12: out = layout::kAslrBase; return 0;
    case 13: out = layout::kAslrSize; return 0;
    case 14: out = layout::kStackBase; return 0;
    case 15: out = layout::kStackSize; return 0;
    case 16: out = npdm.system_resource_size; return 0;
    case 17: out = 0; return 0;
    case 18: out = npdm.title_id; return 0;
    case 20: {
        uint64_t a = layout::kTlsBase + layout::kTlsSize - 0x1000;
        std::lock_guard<std::mutex> lk(lock);
        if (!mem.is_mapped(a, 0x1000)) { Result r = mem.map_new(a, 0x1000, MT_ThreadLocal, MP_RW); if (r) return r; }
        out = a; return 0; }
    case 21: out = layout::kTotalMemory - npdm.system_resource_size; return 0;
    case 22: out = mem.mapped_bytes(); return 0;
    case 23: out = 1; return 0;
    case 24: { std::lock_guard<std::mutex> lk(lock); out = 0x200 - threads_.size(); return 0; }
    case 28: out = 0; return 0;   // AliasRegionExtraSize (firmware 18+; SDK 18+ aborts when it is refused)
    case 0xF0000002: out = tick(); return 0;
    default: break;
    }
    return rc::InvalidEnumValue;
}

void Process::do_svc_(KThread& t, uint32_t imm) {
    Ctx& c = t.ctx;
    auto& x = c.x;
    auto w = [&](int i) { return uint32_t(x[i]); };
    auto ret = [&](Result r) { x[0] = r; };
    switch (imm) {
    case 0x01: { // SetHeapSize(x1 size) -> w0, x1 heap base
        uint64_t size = x[1];
        if (size % kHeapAlign) { ret(rc::InvalidSize); return; }
        if (size >= layout::kHeapSize || size > layout::kTotalMemory) { ret(rc::OutOfMemory); return; }
        std::lock_guard<std::mutex> lk(lock);
        Result r = rc::Success;
        if (size > heap_size) r = mem.map_new(layout::kHeapBase + heap_size, size - heap_size, MT_Heap, MP_RW);
        else if (size < heap_size) r = mem.unmap(layout::kHeapBase + size, heap_size - size, MT_Heap);
        if (!r) heap_size = size;
        ret(r); x[1] = layout::kHeapBase; return; }
    case 0x02: ret(mem.set_permission(x[0], x[1], w(2))); return;
    case 0x03: ret(mem.set_attribute(x[0], x[1], w(2), w(3))); return;
    case 0x04: { // MapMemory(dst, src, size)
        uint64_t dst = x[0], src = x[1], sz = x[2];
        if (dst < layout::kStackBase || dst + sz > layout::kStackBase + layout::kStackSize || dst + sz < dst) { ret(rc::InvalidMemoryRegion); return; }
        if (src + sz > layout::kStackBase && src < layout::kStackBase + layout::kStackSize) { ret(rc::InvalidMemoryRegion); return; }
        ret(mem.map_alias(dst, src, sz)); return; }
    case 0x05: ret(mem.unmap_alias(x[0], x[1], x[2])); return;
    case 0x06: { // QueryMemory(x0 MemoryInfo*, x2 addr) -> w0, w1 page info
        uint64_t out = x[0];
        if (!mem.is_accessible(out, 0x28, MP_RW)) { ret(rc::InvalidPointer); return; }
        MemInfo mi = mem.query(x[2]);
        uint8_t* p = mem.host(out);
        std::memset(p, 0, 0x28);
        std::memcpy(p + 0x00, &mi.base, 8); std::memcpy(p + 0x08, &mi.size, 8);
        std::memcpy(p + 0x10, &mi.type, 4); std::memcpy(p + 0x14, &mi.attr, 4); std::memcpy(p + 0x18, &mi.perm, 4);
        std::memcpy(p + 0x1C, &mi.ipc_refs, 4); std::memcpy(p + 0x20, &mi.device_refs, 4);
        ret(0); x[1] = 0; return; }
    case 0x07: request_exit(0); throw ProcessExit{0};
    case 0x08: { // CreateThread(x1 entry, x2 arg, x3 stack top, w4 prio, w5 core) -> w0, w1 handle
        uint32_t prio = w(4); int32_t core = int32_t(w(5));
        if (prio > 0x3F || !((npdm.priority_mask() >> prio) & 1)) { ret(rc::InvalidPriority); return; }
        if (core == -2) core = int32_t(npdm.default_core);
        if (core < 0 || core > 3 || !((npdm.core_mask() >> core) & 1)) { ret(rc::InvalidCoreId); return; }
        KThread* nt = new_thread(x[1], x[2], x[3], int(prio), core, "guest");
        if (!nt) { ret(rc::OutOfHandles); return; }
        char nm[32]; std::snprintf(nm, sizeof nm, "thread-%" PRIx64, nt->tid); nt->name = nm;
        ret(0); x[1] = nt->handle; return; }
    case 0x09: { // StartThread(w0)
        auto th = thread_from_handle(t, w(0));
        if (!th) { ret(rc::InvalidHandle); return; }
        { std::lock_guard<std::mutex> lk(lock); if (th->started) { ret(rc::InvalidState); return; } th->started = true; }
        start_host_thread(*th);
        ret(0); return; }
    case 0x0A: throw ThreadExit{};
    case 0x0B: sleep(t, int64_t(x[0])); return;
    case 0x0C: { auto th = thread_from_handle(t, w(1)); if (!th) { ret(rc::InvalidHandle); return; } ret(0); x[1] = uint32_t(th->priority); return; }
    case 0x0D: {
        auto th = thread_from_handle(t, w(0)); if (!th) { ret(rc::InvalidHandle); return; }
        uint32_t prio = w(1);
        if (prio > 0x3F || !((npdm.priority_mask() >> prio) & 1)) { ret(rc::InvalidPriority); return; }
        std::lock_guard<std::mutex> lk(lock); th->priority = int(prio); ret(0); return; }
    case 0x0E: { auto th = thread_from_handle(t, w(2)); if (!th) { ret(rc::InvalidHandle); return; } ret(0); x[1] = uint32_t(th->ideal_core); x[2] = th->core_mask; return; }
    case 0x0F: {
        auto th = thread_from_handle(t, w(0)); if (!th) { ret(rc::InvalidHandle); return; }
        int32_t core = int32_t(w(1)); uint64_t mask = x[2];
        if (core == -3) { core = th->ideal_core; }
        else if (core == -2) { core = int32_t(npdm.default_core); mask = npdm.core_mask(); }
        else if (core == -1) { core = th->ideal_core; }
        if (mask & ~npdm.core_mask()) { ret(rc::InvalidCoreId); return; }
        std::lock_guard<std::mutex> lk(lock); th->ideal_core = core; th->core_mask = mask; ret(0); return; }
    case 0x10: x[0] = uint32_t(t.ideal_core); return;
    case 0x11: {
        auto we = handles.get_as<KWritableEvent>(w(0));
        if (!we) { ret(rc::InvalidHandle); return; }
        we->readable->signal(); ret(0); return; }
    case 0x12: {
        auto o = handles.get(w(0));
        if (auto re = std::dynamic_pointer_cast<KReadableEvent>(o)) { re->clear(); ret(0); return; }
        if (auto we = std::dynamic_pointer_cast<KWritableEvent>(o)) { we->readable->clear(); ret(0); return; }
        ret(rc::InvalidHandle); return; }
    case 0x13: { // MapSharedMemory(w0, x1 addr, x2 size, w3 perm)
        auto sm = handles.get_as<KSharedMemory>(w(0));
        if (!sm) { ret(rc::InvalidHandle); return; }
        if (x[2] != sm->size) { ret(rc::InvalidSize); return; }
        uint32_t perm = w(3);
        if (perm != MP_R && perm != MP_RW) { ret(rc::InvalidNewMemoryPermission); return; }
        std::lock_guard<std::mutex> sl(sm->mtx);
        Result r = mem.map_new(x[1], x[2], MT_SharedMemory, MP_RW);
        if (!r) { std::memcpy(mem.host(x[1]), sm->backing.data(), sm->size); mem.retype(x[1], x[2], MT_SharedMemory, perm); sm->views.push_back(x[1]); }
        ret(r); return; }
    case 0x14: {
        auto sm = handles.get_as<KSharedMemory>(w(0));
        if (!sm) { ret(rc::InvalidHandle); return; }
        std::lock_guard<std::mutex> sl(sm->mtx);
        Result r = mem.unmap(x[1], x[2], MT_SharedMemory);
        if (!r) sm->views.erase(std::remove(sm->views.begin(), sm->views.end(), x[1]), sm->views.end());
        ret(r); return; }
    case 0x15: { // CreateTransferMemory(x1 addr, x2 size, w3 perm) -> w0, w1 handle
        if ((x[1] | x[2]) & 0xFFF || !x[2]) { ret(rc::InvalidAddress); return; }
        if (!mem.is_mapped(x[1], x[2])) { ret(rc::InvalidCurrentMemory); return; }
        auto tm = std::make_shared<KTransferMemory>();
        tm->addr = x[1]; tm->size = x[2]; tm->perm = w(3);
        uint32_t h = handles.add(tm);
        if (!h) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = h; return; }
    case 0x16: {
        uint32_t h = w(0);
        auto o = handles.remove(h);
        if (!o) { ret(rc::InvalidHandle); return; }
        ret(0);
        o.reset();
        return; }
    case 0x17: {
        auto re = handles.get_as<KReadableEvent>(w(0));
        if (!re) { ret(rc::InvalidHandle); return; }
        std::lock_guard<std::mutex> lk(lock);
        if (!re->sig) { ret(rc::InvalidState); return; }
        re->sig = false; ret(0); return; }
    case 0x18: { // WaitSynchronization(x1 handles, w2 n, x3 timeout) -> w0, w1 index
        uint32_t n = w(2);
        if (n > 0x40) { ret(rc::OutOfRange); return; }
        std::vector<uint32_t> hs(n);
        if (n) {
            if (!mem.is_accessible(x[1], uint64_t(n) * 4, MP_R)) { ret(rc::InvalidPointer); return; }
            std::memcpy(hs.data(), mem.host(x[1]), size_t(n) * 4);
        }
        int32_t idx = -1;
        Result r = wait_sync(t, hs.data(), n, int64_t(x[3]), idx);
        ret(r); x[1] = uint32_t(idx); return; }
    case 0x19: {
        auto th = thread_from_handle(t, w(0));
        if (!th) { ret(rc::InvalidHandle); return; }
        std::lock_guard<std::mutex> lk(lock);
        th->cancel_sync = true;
        if (th->wait == WaitKind::Sync) { th->woken = true; th->cv.notify_one(); }
        ret(0); return; }
    case 0x1A: ret(arbitrate_lock(t, w(0), x[1], w(2))); return;
    case 0x1B: ret(arbitrate_unlock(t, x[0])); return;
    case 0x1C: ret(wait_pwk(t, x[0], x[1], w(2), int64_t(x[3]))); return;
    case 0x1D: signal_pwk(x[0], int32_t(w(1))); ret(0); return;
    case 0x1E: x[0] = tick(); return;
    case 0x1F: { // ConnectToNamedPort(x1 name) -> w0, w1 handle
        std::string name = read_cstr(*this, x[1], 12);
        std::shared_ptr<KServerPort> gp;
        { std::lock_guard<std::mutex> lk(lock); auto it = guest_ports.find(name); if (it != guest_ports.end()) gp = it->second; }
        if (gp) {
            auto ss = std::make_shared<KServerSession>(); ss->proc = this;
            auto cs = std::make_shared<KClientSession>(); cs->proc = this; cs->server = ss;
            uint32_t h = handles.add(cs);
            if (!h) { ret(rc::OutOfHandles); return; }
            { std::lock_guard<std::mutex> lk(lock); gp->pending.push_back(ss); notify_waiters(*gp); }
            ret(0); x[1] = h; return;
        }
        auto it = named_ports.find(name);
        if (it == named_ports.end()) fatal("ConnectToNamedPort: unknown port '%s'", name.c_str());
        uint32_t h = make_session(it->second(*this));
        if (!h) { ret(rc::OutOfHandles); return; }
        if (cfg.log_services) log("ipc", "ConnectToNamedPort('%s') -> handle 0x%x", name.c_str(), h);
        ret(0); x[1] = h; return; }
    case 0x21: ret(send_sync_request(t, w(0), t.tls, 0x100)); return;
    case 0x22: ret(send_sync_request(t, w(2), x[0], x[1])); return;
    case 0x24: case 0x25: {
        uint32_t h = w(1);
        if (imm == 0x24) { if (h != HandleTable::kPseudoProcess && !handles.get_as<KProcessObj>(h)) { ret(rc::InvalidHandle); return; } ret(0); x[1] = pid; return; }
        auto th = thread_from_handle(t, h); if (!th) { ret(rc::InvalidHandle); return; }
        ret(0); x[1] = th->tid; return; }
    case 0x26: { // Break(w0 reason, x1 address, x2 size)
        uint32_t reason = w(0);
        if (reason & 0x80000000u) { log("svc", "Break (notification) reason=0x%x info=0x%" PRIx64 " size=0x%" PRIx64, reason, x[1], x[2]); ret(0); return; }
        std::string extra;
        if (x[2] && x[2] < 0x400 && mem.is_accessible(x[1], x[2], MP_R)) {
            extra.assign(reinterpret_cast<const char*>(mem.host(x[1])), size_t(x[2]));
            for (auto& ch : extra) if (ch < 32 && ch != '\n') ch = '.';
        }
        fatal("guest called svcBreak: reason=0x%x (0=panic 1=assert 2=user 7=c++exception) info=0x%" PRIx64 " size=0x%" PRIx64 " data='%s'",
              reason, x[1], x[2], extra.c_str()); }
    case 0x27: { // OutputDebugString(x0 str, x1 len)
        uint64_t len = x[1];
        if (len > 0x10000 || !mem.is_accessible(x[0], len, MP_R)) { ret(rc::InvalidPointer); return; }
        std::string s(reinterpret_cast<const char*>(mem.host(x[0])), size_t(len));
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        log("guest", "%s", s.c_str()); ret(0); return; }
    case 0x28: fatal("guest returned from an exception handler (svcReturnFromException result=0x%x)", w(0));
    case 0x29: { // GetInfo(x1 id0, w2 handle, x3 id1) -> w0, x1 value
        uint64_t out = 0;
        if (uint32_t(x[1]) == 9) {
            uint32_t h;
            { std::lock_guard<std::mutex> lk(lock); h = res_limit_handle_; }
            if (!h) { h = handles.add(std::make_shared<KResourceLimit>()); std::lock_guard<std::mutex> lk(lock); res_limit_handle_ = h; }
            out = h; ret(0); x[1] = out; return;
        }
        Result r = get_info(t, uint32_t(x[1]), w(2), x[3], out);
        if (r) log("svc", "GetInfo id0=0x%" PRIx64 " id1=0x%" PRIx64 " not supported (result 0x%x)", x[1], x[3], r);
        ret(r); x[1] = out; return; }
    case 0x2A: case 0x2B: ret(0); return;
    case 0x2C: { // MapPhysicalMemory(x0 addr, x1 size)
        if (x[0] < layout::kAliasBase || x[0] + x[1] > layout::kAliasBase + layout::kAliasSize) { ret(rc::InvalidMemoryRegion); return; }
        if (mem.mapped_bytes() + x[1] > layout::kTotalMemory) { ret(rc::OutOfMemory); return; }
        ret(mem.map_new(x[0], x[1], MT_Normal, MP_RW)); return; }
    case 0x2D: ret(mem.unmap(x[0], x[1], MT_Normal)); return;
    case 0x30: case 0x31: case 0x37: { // GetResourceLimit{Limit,Current,Peak}Value(w1 handle, w2 which) -> x1
        if (!handles.get_as<KResourceLimit>(w(1))) { ret(rc::InvalidHandle); return; }
        uint32_t which = w(2);
        uint64_t lim, cur = 0;
        switch (which) {
        case 0: lim = layout::kTotalMemory; cur = mem.mapped_bytes(); break;
        case 1: lim = 0x200; { std::lock_guard<std::mutex> lk(lock); for (auto& th : threads_) if (th->started && !th->exited) cur++; } break;
        case 2: lim = 0x1000; break;
        case 3: lim = 0x80; break;
        case 4: lim = 0x80; break;
        default: ret(rc::InvalidEnumValue); return;
        }
        ret(0); x[1] = imm == 0x30 ? lim : cur; return; }
    case 0x32: {
        auto th = thread_from_handle(t, w(0)); if (!th) { ret(rc::InvalidHandle); return; }
        if (w(1) > 1) { ret(rc::InvalidEnumValue); return; }
        ret(set_thread_activity(t, *th, w(1) == 1)); return; }
    case 0x33: { // GetThreadContext3(x0 ThreadContext*, w1 thread)
        auto th = thread_from_handle(t, w(1)); if (!th) { ret(rc::InvalidHandle); return; }
        ret(get_thread_context(*th, x[0])); return; }
    case 0x34: ret(wait_for_address(t, x[0], w(1), int32_t(w(2)), int64_t(x[3]))); return;
    case 0x35: ret(signal_to_address(x[0], w(1), int32_t(w(2)), int32_t(w(3)))); return;
    case 0x36: ret(0); return;
    case 0x40: { // CreateSession(w2 light, x3 name) -> w0, w1 server, w2 client
        if (w(2)) fatal("CreateSession: light sessions are not implemented");
        auto ss = std::make_shared<KServerSession>(); ss->proc = this;
        auto cs = std::make_shared<KClientSession>(); cs->proc = this; cs->server = ss;
        uint32_t hs = handles.add(ss), hc = handles.add(cs);
        if (!hs || !hc) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = hs; x[2] = hc; return; }
    case 0x41: { // AcceptSession(w1 port) -> w0, w1 session
        auto sp = handles.get_as<KServerPort>(w(1));
        if (!sp) { ret(rc::InvalidHandle); return; }
        std::shared_ptr<KServerSession> ss;
        { std::lock_guard<std::mutex> lk(lock); if (sp->pending.empty()) { ret(rc::NotFound); return; } ss = sp->pending.front(); sp->pending.pop_front(); }
        uint32_t h = handles.add(ss);
        if (!h) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = h; return; }
    case 0x43: case 0x44: {
        uint64_t buf = t.tls, size = 0x100, hp = x[1]; uint32_t n = w(2), reply = w(3); int64_t to = int64_t(x[4]);
        if (imm == 0x44) { buf = x[1]; size = x[2]; hp = x[3]; n = w(4); reply = w(5); to = int64_t(x[6]); }
        if (n > 0x40) { ret(rc::OutOfRange); return; }
        std::vector<uint32_t> hs(n);
        if (n) {
            if (!mem.is_accessible(hp, uint64_t(n) * 4, MP_R)) { ret(rc::InvalidPointer); return; }
            std::memcpy(hs.data(), mem.host(hp), size_t(n) * 4);
        }
        int32_t idx = -1;
        Result r = reply_and_receive(t, buf, size, hs.data(), n, reply, to, idx);
        ret(r); x[1] = uint32_t(idx); return; }
    case 0x45: { // CreateEvent -> w0, w1 writable, w2 readable
        auto re = new_event();
        auto we = std::make_shared<KWritableEvent>(re);
        uint32_t hw = handles.add(we), hr = handles.add(re);
        if (!hw || !hr) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = hw; x[2] = hr; return; }
    case 0x53: { // CreateInterruptEvent(x1 irq, w2 type) -> w1 readable event (never signalled: no hardware)
        log("svc", "CreateInterruptEvent(irq %" PRIu64 "): no interrupt source, the event stays unsignalled", x[1]);
        uint32_t h = handles.add(new_event());
        if (!h) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = h; return; }
    case 0x70: { // CreatePort(w2 max, w3 light, x4 name) -> w1 server port, w2 client port
        auto sp = std::make_shared<KServerPort>();
        auto cp = std::make_shared<KClientPort>(); cp->server = sp;
        uint32_t hs = handles.add(sp), hc = handles.add(cp);
        if (!hs || !hc) { ret(rc::OutOfHandles); return; }
        ret(0); x[1] = hs; x[2] = hc; return; }
    case 0x71: { // ManageNamedPort(x1 name, w2 max) -> w1 server port
        std::string name = read_cstr(*this, x[1], 12);
        auto sp = std::make_shared<KServerPort>(); sp->name = name;
        { std::lock_guard<std::mutex> lk(lock); if (guest_ports.count(name)) { ret(rc::InvalidState); return; } guest_ports[name] = sp; }
        uint32_t h = handles.add(sp);
        ret(h ? 0 : rc::OutOfHandles); x[1] = h; return; }
    case 0x72: { // ConnectToPort(w1 client port) -> w0, w1 session
        auto cp = handles.get_as<KClientPort>(w(1));
        if (!cp) { ret(rc::InvalidHandle); return; }
        auto ss = std::make_shared<KServerSession>(); ss->proc = this;
        auto cs = std::make_shared<KClientSession>(); cs->proc = this; cs->server = ss;
        uint32_t h = handles.add(cs);
        if (!h) { ret(rc::OutOfHandles); return; }
        { std::lock_guard<std::mutex> lk(lock); cp->server->pending.push_back(ss); notify_waiters(*cp->server); }
        ret(0); x[1] = h; return; }
    default: break;
    }
    fatal("unimplemented SVC 0x%02X (%s): x0=0x%" PRIx64 " x1=0x%" PRIx64 " x2=0x%" PRIx64 " x3=0x%" PRIx64,
          imm, svc_name(imm), x[0], x[1], x[2], x[3]);
}

} // namespace nxrt
