#include "nxrt/kernel.hpp"
#include "nxrt/hostmem.hpp"
#include "nxrt/services.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

namespace nxrt {

static thread_local KThread* tl_thread = nullptr;
constexpr uint32_t kHasListeners = 0x40000000u;
constexpr size_t kHostStack = 64ull << 20;

// ---- events / shared memory ---------------------------------------------------------------------------
void KReadableEvent::signal() {
    std::lock_guard<std::mutex> lk(proc.lock);
    sig = true;
    proc.notify_waiters(*this);
}
void KReadableEvent::clear() { std::lock_guard<std::mutex> lk(proc.lock); sig = false; }
bool KReadableEvent::is_signaled() { std::lock_guard<std::mutex> lk(proc.lock); return sig; }

void KSharedMemory::write(uint64_t off, const void* data, size_t n) {
    std::lock_guard<std::mutex> lk(mtx);
    if (off + n > size) return;
    std::memcpy(backing.data() + off, data, n);
    for (uint64_t v : views) std::memcpy(proc.mem.host(v + off), data, n);
}
void KSharedMemory::read(uint64_t off, void* data, size_t n) {
    std::lock_guard<std::mutex> lk(mtx);
    if (off + n > size) return;
    std::memcpy(data, backing.data() + off, n);
}

KClientSession::~KClientSession() {
    if (server && proc) {
        std::lock_guard<std::mutex> lk(proc->lock);
        server->client_closed = true;
        proc->notify_waiters(*server);
    }
}

// ---- handle table --------------------------------------------------------------------------------------------
uint32_t HandleTable::add(std::shared_ptr<KObject> o) {
    std::lock_guard<std::mutex> lk(mtx_);
    uint32_t idx;
    if (!free_.empty()) { idx = free_.back(); free_.pop_back(); }
    else {
        if (slots_.size() >= kCapacity) return 0;
        idx = uint32_t(slots_.size()); slots_.emplace_back();
    }
    uint32_t lin = next_lin_++;
    if (next_lin_ > 0x7FFF) next_lin_ = 1;
    slots_[idx].obj = std::move(o);
    slots_[idx].lin = lin;
    return idx | (lin << 15);
}
std::shared_ptr<KObject> HandleTable::get(uint32_t h) const {
    std::lock_guard<std::mutex> lk(mtx_);
    uint32_t idx = h & 0x7FFF, lin = h >> 15;
    if (lin == 0 || lin > 0x7FFF || idx >= slots_.size() || slots_[idx].lin != lin) return nullptr;
    return slots_[idx].obj;
}
std::shared_ptr<KObject> HandleTable::remove(uint32_t h) {
    std::lock_guard<std::mutex> lk(mtx_);
    uint32_t idx = h & 0x7FFF, lin = h >> 15;
    if (lin == 0 || lin > 0x7FFF || idx >= slots_.size() || slots_[idx].lin != lin || !slots_[idx].obj) return nullptr;
    auto o = std::move(slots_[idx].obj);
    slots_[idx].obj = nullptr; slots_[idx].lin = 0;
    free_.push_back(idx);
    return o;
}
size_t HandleTable::count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return slots_.size() - free_.size();
}

// ---- process ------------------------------------------------------------------------------------------------------------
Process::Process(const ProcessConfig& c) : cfg(c), host(make_null_backend(c.time_scale)), start_(std::chrono::steady_clock::now()) {
    install_park_handler([]() -> ThreadPark* { return tl_thread ? &tl_thread->park : nullptr; });
}

Process::~Process() {
    if (watchdog_.joinable()) { request_exit(exit_code_); watchdog_.join(); }
    request_exit(exit_code_);   // no-op if already exiting
    std::vector<std::shared_ptr<KThread>> ts;
    { std::lock_guard<std::mutex> lk(lock); ts = threads_; }
    for (auto& t : ts) {
        if (!t->host.started()) continue;
        bool done;
        { std::unique_lock<std::mutex> lk(lock); exit_cv.wait_for(lk, std::chrono::seconds(2), [&] { return t->exited; }); done = t->exited; }
        if (done) t->host.join(); else t->host.detach();
    }
    threads_.clear();
    named_ports.clear();
    services.clear();
}

uint64_t Process::ns_since_start() const {
    double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count());
    return uint64_t(cfg.time_scale == 1.0 ? ns : ns * cfg.time_scale);
}
uint64_t Process::tick() const {
    constexpr uint64_t kFreq = 19200000ull;
    uint64_t ns = ns_since_start() + 1000000000ull;     // process never sees tick 0
    return (ns / 1000000000ull) * kFreq + (ns % 1000000000ull) * kFreq / 1000000000ull;
}

void Process::logv(const char* tag, const char* fmt, va_list ap) const {
    std::lock_guard<std::mutex> lk(log_mtx_);
    if (log_hook) {
        char buf[2048];
        std::vsnprintf(buf, sizeof buf, fmt, ap);
        log_hook(tag, buf);
        return;
    }
    std::fprintf(stderr, "[%s] ", tag);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}
void Process::log(const char* tag, const char* fmt, ...) const {
    va_list ap; va_start(ap, fmt); logv(tag, fmt, ap); va_end(ap);
}
void Process::fatal(const char* fmt, ...) const {
    char buf[1024];
    va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    KThread* t = tl_thread;
    if (t) log("nxrt", "FATAL: %s\n        thread '%s' tid=%" PRIu64 " last svc 0x%02X lr=0x%" PRIx64 " pc-hint=0x%" PRIx64, buf,
               t->name.c_str(), t->tid, t->last_svc, t->ctx.x[30], t->last_pc_hint);
    else log("nxrt", "FATAL: %s", buf);
    std::fflush(stderr);
    std::abort();
}

KThread* Process::current_thread() const { return tl_thread; }

// ---- images ------------------------------------------------------------------------------------------------------------------
bool Process::init_memory(std::string& err) {
    if (!mem.init(err)) return false;
    // main thread's TLS and stack come later; nothing is mapped yet
    return true;
}

static Result map_segment(GuestMemory& m, uint64_t addr, const std::vector<uint8_t>& data, uint64_t extra, uint32_t type, uint32_t perm) {
    uint64_t sz = align_up(data.size() + extra, 0x1000);
    if (sz == 0) return rc::Success;
    Result r = m.map_new(addr, sz, type, MP_RW);
    if (r) return r;
    if (!data.empty()) std::memcpy(m.host(addr), data.data(), data.size());
    return m.retype(addr, sz, type, perm);
}

bool Process::load_modules(std::vector<LoadedModule> mods, std::string& err) {
    modules = std::move(mods);
    for (auto& m : modules) {
        const Nso& n = m.nso;
        Result r = map_segment(mem, m.base + n.text.mem_offset, n.text.data, 0, MT_CodeStatic, MP_RX);
        if (!r) r = map_segment(mem, m.base + n.rodata.mem_offset, n.rodata.data, 0, MT_CodeStatic, MP_R);
        if (!r) r = map_segment(mem, m.base + n.data.mem_offset, n.data.data, n.bss_size, MT_CodeMutable, MP_RW);
        if (r) { err = "cannot map module " + m.name + " (result 0x" + std::to_string(r) + ")"; return false; }
    }
    return true;
}

bool Process::load(const GeneratedProgram& prog, std::string& err) {
    register_program(prog);
    if (!read_npdm(cfg.exefs_dir + "/main.npdm", npdm, err)) return false;
    if (!init_memory(err)) return false;
    std::vector<LoadedModule> mods;
    std::vector<uint32_t> loaded_index;   // plugins (dynamic modules) are mapped by ldr:ro when the game loads them
    for (uint32_t i = 0; i < prog.n_modules; i++) {
        if (prog.modules[i].dynamic) continue;
        LoadedModule m; m.name = prog.modules[i].name;
        if (!read_nso(cfg.exefs_dir + "/" + m.name, m.nso, err)) return false;
        mods.push_back(std::move(m));
        loaded_index.push_back(i);
    }
    layout_modules(mods, layout::kCodeBase);
    for (size_t k = 0; k < mods.size(); k++)
        if (mods[k].base != prog.modules[loaded_index[k]].base) {
            err = "generated program was translated for module '" + mods[k].name + "' at a different base (generated 0x" +
                  std::to_string(prog.modules[loaded_index[k]].base) + ", layout 0x" + std::to_string(mods[k].base) + "): regenerate it";
            return false;
        }
    entry_pc = prog.entry;
    if (!load_modules(std::move(mods), err)) return false;
    services_register_all(*this);
    return true;
}

void Process::register_program(const GeneratedProgram& prog) { prog_ = &prog; entry_pc = prog.entry; }

void Process::watch_check(const char* what, const char* detail) {
    static const uint64_t addr = [] { const char* e = std::getenv("NXRT_WATCH"); return e ? std::strtoull(e, nullptr, 16) : 0ull; }();
    if (!addr || !mem.is_mapped(addr, 8)) return;
    uint64_t v; std::memcpy(&v, mem.host(addr), 8);
    static std::atomic<uint64_t> last{0};
    if (v == last.load() || v <= (1ull << 48)) { if (v <= (1ull << 48)) last = v; return; }
    last = v;
    log("watch", "0x%" PRIx64 " became 0x%" PRIx64 " during/after %s %s (thread %s, lr=0x%" PRIx64 ", frame %" PRIu64 ")", addr, v, what, detail,
        current_thread() ? current_thread()->name.c_str() : "?", current_thread() ? current_thread()->ctx.x[30] : 0, frames.load());
}

// Debug aid NXRT_OBJ_AUDIT=<file>: a line "<seq> <function> x0=<arg0> x1=<arg1> x29=<frame> sp=<sp>" for every host function that creates or configures a guest-resident
// builder (names with "Builder", "SetDefaults", "Initialize") whose first argument lives in the caller's stack frame. tools/nvn_audit.py turns the order of the
// calls into object lifetimes: two builders of one frame that are alive at the same time cannot overlap, so their distance bounds the size the guest reserved for
// the lower one. A host layout larger than that bound overruns the neighbouring local (the sampler builder did).
void Process::audit_object(Ctx& c, const char* name) {
    static FILE* out = [] {
        const char* f = std::getenv("NXRT_OBJ_AUDIT");
        FILE* o = f ? std::fopen(f, "w") : nullptr;
        if (o) { static char buf[1 << 16]; std::setvbuf(o, buf, _IOFBF, sizeof buf); std::atexit([] { std::fflush(nullptr); }); }
        return o;
    }();
    if (!out || !(std::strstr(name, "Builder") || std::strstr(name, "SetDefaults") || std::strstr(name, "Initialize"))) return;
    const uint64_t a = c.x[0], fp = c.x[29];
    if (!(c.sp <= a && a < c.sp + 0x10000) && !(a <= fp && fp - a < 0x10000)) return;
    static std::mutex m; static uint64_t seq = 0;
    std::lock_guard<std::mutex> lk(m);
    std::fprintf(out, "%" PRIu64 " %s x0=%" PRIx64 " x1=%" PRIx64 " x29=%" PRIx64 " sp=%" PRIx64 "\n", ++seq, name, a, c.x[1], fp, c.sp);
    if ((seq & 0x3fff) == 0) std::fflush(out);
}

uint64_t Process::register_host_function(GuestFn fn, const char* name) {
    uint32_t i = n_host_fns_.fetch_add(1);
    if (i >= layout::kHostFnMax) fatal("host function registry full while registering %s", name);
    host_fns_[i].store(fn);
    { std::lock_guard<std::mutex> lk(log_mtx_); if (host_fn_names_.size() <= i) host_fn_names_.resize(i + 1); host_fn_names_[i] = name; }
    return layout::kHostFnBase + uint64_t(i) * layout::kHostFnStride;
}

void Process::call(Ctx& c, uint64_t target) {
    if (!overrides_.empty()) { auto it = overrides_.find(target); if (it != overrides_.end()) { it->second(c); return; } }
    if (prog_) {
        for (uint32_t i = 0; i < prog_->n_modules; i++) {
            const GeneratedModule& m = prog_->modules[i];
            if (target >= m.code_begin && target < m.code_end) {
                GuestFn fn = (target & 3) ? nullptr : m.dispatch[(target - m.code_begin) >> 2];
                if (fn) { fn(c); return; }
                if (!(target & 3)) throw LandingPad{target, c.x[30]};      // the guest C++ unwinder entering a landing pad; the function that owns it catches this
                fatal("indirect branch/call to 0x%" PRIx64 " (%s+0x%" PRIx64 "): misaligned target (lr=0x%" PRIx64 ")", target, m.name, target - m.base, c.x[30]);
            }
        }
    }
    if (target >= layout::kHostFnBase && target < layout::kHostFnBase + uint64_t(layout::kHostFnMax) * layout::kHostFnStride) {
        uint64_t idx = (target - layout::kHostFnBase) / layout::kHostFnStride;
        GuestFn fn = host_fns_[idx].load();
        if (fn && (target - layout::kHostFnBase) % layout::kHostFnStride == 0) {
            ThreadPark::Scope in_runtime(thread_of(c)->park);
            audit_object(c, host_fn_names_[idx].c_str());
            static const bool guard = std::getenv("NXRT_GUARD_FRAME") != nullptr;
            if (!guard) { fn(c); watch_check("host function", host_fn_names_[idx].c_str()); return; }
            // Debug aid: a host function must never write into the frame record (saved x29/x30) of its caller: the callee-saved
            // frame record sits right behind the guest local a too large struct overruns (the sampler builder did). Names the function that did.
            uint64_t fp = c.x[29]; uint8_t before[0x10], after[0x10];
            bool ok = fp >= 0x1000 && mem.is_mapped(fp, sizeof before);
            if (ok) std::memcpy(before, mem.host(fp), sizeof before);
            fn(c);
            if (ok && std::memcmp(before, mem.host(fp), sizeof before) != 0) {
                std::memcpy(after, mem.host(fp), sizeof after);
                std::string d; for (size_t i = 0; i < sizeof before; i += 8) if (std::memcmp(before + i, after + i, 8)) { char b[80]; uint64_t o, n; std::memcpy(&o, before + i, 8); std::memcpy(&n, after + i, 8); std::snprintf(b, sizeof b, " [x29+0x%zx] 0x%" PRIx64 " -> 0x%" PRIx64, i, o, n); d += b; }
                fatal("host function %s overwrote the frame record of its caller (x29=0x%" PRIx64 ", x0=0x%" PRIx64 "):%s", host_fn_names_[idx].c_str(), fp, c.x[0], d.c_str());
            }
            return;
        }
    }
    fatal("indirect branch/call to unknown address 0x%" PRIx64 " (lr=0x%" PRIx64 "): outside translated code and host functions", target, c.x[30]);
}

// ---- threads ------------------------------------------------------------------------------------------------------------------------
uint64_t Process::alloc_tls() {
    std::lock_guard<std::mutex> lk(lock);
    if (!free_tls_.empty()) { uint64_t a = free_tls_.back(); free_tls_.pop_back(); std::memset(mem.host(a), 0, layout::kTlsSlotSize); return a; }
    if (tls_next_ % 0x1000 == 0) {
        if (tls_next_ + 0x1000 > layout::kTlsBase + layout::kTlsSize) fatal("out of thread-local storage pages");
        Result r = mem.map_new(tls_next_, 0x1000, MT_ThreadLocal, MP_RW);
        if (r) fatal("cannot map TLS page: 0x%x", r);
    }
    uint64_t a = tls_next_;
    tls_next_ += layout::kTlsSlotSize;
    return a;
}
void Process::free_tls(uint64_t a) { std::lock_guard<std::mutex> lk(lock); free_tls_.push_back(a); }

KThread* Process::new_thread(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core, const char* name) {
    auto t = std::make_shared<KThread>();
    t->proc = this;
    t->entry = entry; t->arg = arg; t->stack_top = stack_top; t->priority = prio;
    t->ideal_core = core; t->core_mask = 1ull << core;
    t->name = name;
    t->tls = alloc_tls();
    {
        std::lock_guard<std::mutex> lk(lock);
        t->tid = next_tid_++;
        threads_.push_back(t);
    }
    t->handle = handles.add(t);
    if (!t->handle) { free_tls(t->tls); std::lock_guard<std::mutex> lk(lock); threads_.pop_back(); return nullptr; }
    return t.get();
}

void Process::start_host_thread(KThread& t) {
    t.started = true;
    t.ctx = Ctx{};
    t.ctx.x[0] = t.arg;
    t.ctx.sp = t.stack_top;
    t.ctx.tpidrro_el0 = t.tls;
    t.ctx.cntfrq_el0 = 19200000;
    t.ctx.mem = mem.base();
    t.ctx.rt = &t;
    if (t.is_main) t.ctx.x[1] = t.handle;
    if (!t.host.start(kHostStack, [this, tp = &t] { thread_main(tp); })) fatal("cannot create host thread for guest thread '%s'", t.name.c_str());
}

void Process::thread_main(KThread* t) {
    tl_thread = t;
    try {
        if (!terminating_) call(t->ctx, t->entry);
    } catch (ThreadExit&) {
    } catch (ProcessExit&) {
    } catch (const LandingPad& lp) {
        fatal("indirect branch/call to 0x%" PRIx64 ": not a translated function entry and no active function owns it as a C++ landing pad (lr=0x%" PRIx64 ", sp=0x%" PRIx64 ")",
              lp.target, lp.lr, t->ctx.sp);
    }
    int live;
    {
        std::lock_guard<std::mutex> lk(lock);
        t->exited = true;
        notify_waiters(*t);
        live = 0;
        for (auto& th : threads_) if (th->started && !th->exited) live++;
    }
    free_tls(t->tls);
    if (live == 0) request_exit(exit_code_);
    exit_cv.notify_all();
    tl_thread = nullptr;
}

KThread* Process::start_main_thread(uint64_t entry, uint64_t x0) {
    uint64_t ssz = align_up(std::max<uint32_t>(npdm.main_stack_size, 0x4000), 0x1000);
    Result r = mem.map_new(layout::kMainStackBase, ssz + 0x1000, MT_Normal, MP_RW);   // + guard below? keep simple
    if (r) fatal("cannot map main thread stack: 0x%x", r);
    KThread* t = new_thread(entry, x0, layout::kMainStackBase + ssz + 0x1000, int(npdm.main_thread_priority), int(npdm.default_core), "main");
    if (!t) fatal("cannot create main thread");
    t->is_main = true;
    start_host_thread(*t);
    return t;
}

int Process::run() {
    start_main_thread(entry_pc, 0);
    if (cfg.watchdog_seconds > 0 || cfg.dump_seconds > 0) {
        watchdog_ = std::thread([this] {
            uint64_t last = svc_count_.load();
            int idle = 0, ticks = 0;
            std::unique_lock<std::mutex> lk(lock);
            while (!exited_) {
                exit_cv.wait_for(lk, std::chrono::seconds(1));
                if (exited_) break;
                uint64_t now = svc_count_.load();
                idle = now == last ? idle + 1 : 0;
                last = now;
                if (cfg.dump_seconds > 0 && (++ticks % cfg.dump_seconds) == 0) {
                    lk.unlock();
                    std::string pk;
                    for (uint64_t a : cfg.peek) { char b[96]; uint64_t v = mem.is_mapped(a, 8) ? mem.read<uint64_t>(a) : ~0ull; std::snprintf(b, sizeof b, "  [0x%" PRIx64 "] = 0x%" PRIx64 "\n", a, v); pk += b; }
                    log("threads", "state after %d s (guest memory mapped %" PRIu64 " MiB, host rss %" PRIu64 " MiB):\n%s%s", ticks, mem.mapped_bytes() >> 20, host_resident_bytes() >> 20, dump_threads().c_str(), pk.c_str());
                    log("profile", "last %d s:\n%s", cfg.dump_seconds, profile_report(cfg.dump_seconds).c_str());
                    lk.lock();
                }
                if (cfg.watchdog_seconds > 0 && idle == cfg.watchdog_seconds) {
                    lk.unlock();
                    log("watchdog", "no supervisor call for %d s; threads:\n%s", idle, dump_threads().c_str());
                    lk.lock();
                }
            }
        });
    }
    int code = wait_exit();
    if (watchdog_.joinable()) watchdog_.join();
    return code;
}

int Process::wait_exit() {
    std::unique_lock<std::mutex> lk(lock);
    exit_cv.wait(lk, [&] { return exited_; });
    return exit_code_;
}

void Process::request_exit(int code) {
    std::lock_guard<std::mutex> lk(lock);
    if (!exited_) { exit_code_ = code; exited_ = true; }
    terminating_ = true;
    for (auto& t : threads_) {
        t->park.release();   // a paused thread must be able to see the exit
        t->woken = true;
        t->cv.notify_all();
    }
    exit_cv.notify_all();
}

std::shared_ptr<KThread> Process::thread_from_handle(KThread& cur, uint32_t h) {
    if (h == HandleTable::kPseudoThread) return std::static_pointer_cast<KThread>(handles.get(cur.handle));
    return handles.get_as<KThread>(h);
}

// ---- generic blocking ------------------------------------------------------------------------------------------------
namespace {
using Lk = std::unique_lock<std::mutex>;
struct Deadline {
    bool infinite = true; std::chrono::steady_clock::time_point tp;
    Deadline(int64_t ns, double scale) {
        if (ns >= 0 && ns < (int64_t(1) << 60)) { infinite = false; tp = std::chrono::steady_clock::now() + std::chrono::nanoseconds(scale == 1.0 ? ns : int64_t(double(ns) / scale)); }
    }
};
// Wait until t.woken; false on timeout. Throws ProcessExit if the process is terminating.
bool block_(Process& p, KThread& t, Lk& lk, const Deadline& d) {
    while (!t.woken) {
        if (p.terminating()) throw ProcessExit{0};
        if (d.infinite) t.cv.wait(lk);
        else if (t.cv.wait_until(lk, d.tp) == std::cv_status::timeout && !t.woken) return false;
    }
    if (p.terminating()) throw ProcessExit{0};
    return true;
}
template <class V> void erase_ptr(V& v, KThread* t) { v.erase(std::remove(v.begin(), v.end(), t), v.end()); }
}

void Process::wake_one(KThread* t, Result r) { t->woken = true; t->wake_result = r; t->wait = WaitKind::None; t->cv.notify_one(); }

void Process::notify_waiters(KSyncObject& o) {
    for (KThread* w : o.waiters) { w->woken = true; w->cv.notify_one(); }
}

Result Process::wait_sync(KThread& t, const uint32_t* hs, uint32_t n, int64_t timeout, int32_t& index) {
    if (n > 0x40) return rc::OutOfRange;
    std::vector<std::shared_ptr<KObject>> keep;
    std::vector<KSyncObject*> objs;
    for (uint32_t i = 0; i < n; i++) {
        std::shared_ptr<KObject> o = hs[i] == HandleTable::kPseudoThread ? handles.get(t.handle) : handles.get(hs[i]);
        auto* so = dynamic_cast<KSyncObject*>(o.get());
        if (!so) return rc::InvalidHandle;
        keep.push_back(o); objs.push_back(so);
    }
    Deadline dl(timeout, cfg.time_scale);
    Lk lk(lock);
    bool registered = false;
    Result res = rc::Success;
    for (;;) {
        if (terminating_) throw ProcessExit{0};
        if (t.cancel_sync) { t.cancel_sync = false; res = rc::Cancelled; break; }
        bool found = false;
        for (uint32_t i = 0; i < n; i++) if (objs[i]->signaled()) { index = int32_t(i); found = true; break; }
        if (found) break;
        if (timeout == 0) { res = rc::TimedOut; break; }
        if (!registered) { for (auto* o : objs) o->waiters.push_back(&t); registered = true; }
        t.wait = WaitKind::Sync; t.woken = false;
        if (!block_(*this, t, lk, dl)) { res = rc::TimedOut; break; }
    }
    if (registered) for (auto* o : objs) erase_ptr(o->waiters, &t);
    t.wait = WaitKind::None;
    if (res == rc::TimedOut) index = -1;
    return res;
}

Result Process::sleep(KThread& t, int64_t ns) {
    if (ns <= 0) {
        // Yield (0, -1, -2). A bare std::this_thread::yield returns at once while the caller re-takes its user-mode lock,
        // starving the thread that waits for it (the kernel would run that thread on the core): give up the time slice for
        // a moment so other guest threads really get to run.
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        return rc::Success;
    }
    Deadline dl(ns, cfg.time_scale);
    Lk lk(lock);
    t.wait = WaitKind::Sleep; t.woken = false;
    block_(*this, t, lk, dl);
    t.wait = WaitKind::None;
    return rc::Success;
}

// ---- address arbiter ----------------------------------------------------------------------------------------------------------
static std::atomic_ref<uint32_t> aref(GuestMemory& m, uint64_t a) { return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(m.host(a))); }
static bool word_ok(GuestMemory& m, uint64_t a) { return (a & 3) == 0 && m.is_accessible(a, 4, MP_RW); }

static KThread* pick_best(std::vector<KThread*>& v, uint64_t addr, bool use_key, uint32_t& count) {
    KThread* best = nullptr; count = 0;
    for (KThread* t : v) {
        if ((use_key ? t->cv_key : t->wait_addr) != addr) continue;
        count++;
        if (!best || t->priority < best->priority || (t->priority == best->priority && t->wait_seq < best->wait_seq)) best = t;
    }
    return best;
}

Result Process::mutex_unlock_locked_(KThread&, uint64_t addr, uint32_t& value, KThread*& owner) {
    uint32_t count;
    owner = pick_best(mutex_waiters_, addr, false, count);
    value = 0;
    if (!owner) return rc::Success;
    erase_ptr(mutex_waiters_, owner);
    value = owner->mutex_tag | (count >= 2 ? kHasListeners : 0);
    wake_one(owner, rc::Success);
    return rc::Success;
}

Result Process::arbitrate_lock(KThread& t, uint32_t owner_h, uint64_t addr, uint32_t tag) {
    if (addr & 3) return rc::InvalidAddress;
    Lk lk(lock);
    if (terminating_) throw ProcessExit{0};
    if (!word_ok(mem, addr)) return rc::InvalidCurrentMemory;
    uint32_t v = aref(mem, addr).load();
    if (v != (owner_h | kHasListeners)) return rc::Success;
    if (!handles.get_as<KThread>(owner_h)) return rc::InvalidHandle;
    t.wait_addr = addr; t.mutex_tag = tag; t.wait_seq = wait_seq_++; t.wait = WaitKind::ArbLock; t.woken = false;
    mutex_waiters_.push_back(&t);
    block_(*this, t, lk, Deadline(-1, 1.0));
    erase_ptr(mutex_waiters_, &t);
    t.wait = WaitKind::None;
    return t.wake_result;
}

Result Process::arbitrate_unlock(KThread& t, uint64_t addr) {
    if (addr & 3) return rc::InvalidAddress;
    Lk lk(lock);
    if (!word_ok(mem, addr)) return rc::InvalidCurrentMemory;
    uint32_t value; KThread* owner;
    mutex_unlock_locked_(t, addr, value, owner);
    aref(mem, addr).store(value);
    return rc::Success;
}

void Process::try_acquire_mutex_locked_(KThread* req) {
    uint64_t addr = req->wait_addr;
    if (!word_ok(mem, addr)) { wake_one(req, rc::InvalidCurrentMemory); return; }
    auto a = aref(mem, addr);
    uint32_t cur = a.load(), nv;
    do { nv = cur ? (cur | kHasListeners) : req->mutex_tag; } while (!a.compare_exchange_weak(cur, nv));
    if (cur == 0) { wake_one(req, rc::Success); return; }
    if (!handles.get_as<KThread>(cur & ~kHasListeners)) { wake_one(req, rc::InvalidHandle); return; }
    req->wait = WaitKind::ArbLock;
    mutex_waiters_.push_back(req);
}

Result Process::wait_pwk(KThread& t, uint64_t addr, uint64_t key, uint32_t tag, int64_t timeout) {
    if ((addr & 3) || (key & 3)) return rc::InvalidAddress;
    Lk lk(lock);
    if (terminating_) throw ProcessExit{0};
    if (!word_ok(mem, addr) || !word_ok(mem, key)) return rc::InvalidCurrentMemory;
    uint32_t value; KThread* owner;
    mutex_unlock_locked_(t, addr, value, owner);
    aref(mem, key).store(1);
    aref(mem, addr).store(value);
    if (timeout == 0) return rc::TimedOut;
    t.wait_addr = addr; t.cv_key = key; t.mutex_tag = tag; t.wait_seq = wait_seq_++; t.wait = WaitKind::CondVar; t.woken = false;
    condvar_.push_back(&t);
    bool ok = block_(*this, t, lk, Deadline(timeout, cfg.time_scale));
    erase_ptr(condvar_, &t);
    erase_ptr(mutex_waiters_, &t);
    t.wait = WaitKind::None;
    return ok ? t.wake_result : rc::TimedOut;
}

void Process::signal_pwk(uint64_t key, int32_t count) {
    Lk lk(lock);
    if (!word_ok(mem, key)) return;
    std::vector<KThread*> sel;
    for (KThread* t : condvar_) if (t->cv_key == key) sel.push_back(t);
    std::stable_sort(sel.begin(), sel.end(), [](KThread* a, KThread* b) {
        return a->priority != b->priority ? a->priority < b->priority : a->wait_seq < b->wait_seq; });
    size_t n = count <= 0 ? sel.size() : std::min<size_t>(sel.size(), size_t(count));
    for (size_t i = 0; i < n; i++) { erase_ptr(condvar_, sel[i]); try_acquire_mutex_locked_(sel[i]); }
    if (n == sel.size()) aref(mem, key).store(0);
}

Result Process::wait_for_address(KThread& t, uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    if (addr & 3) return rc::InvalidAddress;
    if (type > 2) return rc::InvalidEnumValue;
    Lk lk(lock);
    if (terminating_) throw ProcessExit{0};
    if (!word_ok(mem, addr)) return rc::InvalidCurrentMemory;
    auto a = aref(mem, addr);
    bool wait;
    if (type == 0) wait = int32_t(a.load()) < value;
    else if (type == 1) {
        uint32_t cur = a.load();
        wait = int32_t(cur) < value;
        while (wait && !a.compare_exchange_weak(cur, cur - 1)) wait = int32_t(cur) < value;
    } else wait = int32_t(a.load()) == value;
    if (!wait) return rc::InvalidState;
    if (timeout == 0) return rc::TimedOut;
    t.wait_addr = addr; t.wait_seq = wait_seq_++; t.wait = WaitKind::AddrArb; t.woken = false;
    arb_waiters_.push_back(&t);
    bool ok = block_(*this, t, lk, Deadline(timeout, cfg.time_scale));
    erase_ptr(arb_waiters_, &t);
    t.wait = WaitKind::None;
    return ok ? rc::Success : rc::TimedOut;
}

Result Process::signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    if (addr & 3) return rc::InvalidAddress;
    if (type > 2) return rc::InvalidEnumValue;
    Lk lk(lock);
    if (!word_ok(mem, addr)) return rc::InvalidCurrentMemory;
    auto a = aref(mem, addr);
    if (type != 0) {
        int32_t addend = 1;
        if (type == 2) {
            int32_t waiting = 0;
            for (KThread* t : arb_waiters_) if (t->wait_addr == addr && ++waiting >= count && count > 0) break;
            if (waiting > 0) addend = count <= 0 ? -2 : (waiting < count ? -1 : 0);
        }
        uint32_t cur = a.load();
        do { if (int32_t(cur) != value) return rc::InvalidState; } while (!a.compare_exchange_weak(cur, uint32_t(int32_t(cur) + addend)));
    }
    std::vector<KThread*> sel;
    for (KThread* t : arb_waiters_) if (t->wait_addr == addr) sel.push_back(t);
    std::stable_sort(sel.begin(), sel.end(), [](KThread* x, KThread* y) {
        return x->priority != y->priority ? x->priority < y->priority : x->wait_seq < y->wait_seq; });
    size_t n = count <= 0 ? sel.size() : std::min<size_t>(sel.size(), size_t(count));
    for (size_t i = 0; i < n; i++) { erase_ptr(arb_waiters_, sel[i]); wake_one(sel[i], rc::Success); }
    return rc::Success;
}

} // namespace nxrt

namespace nxrt {

// ---- svcSetThreadActivity / svcGetThreadContext3 ----------------------------------------------------------------------------------------
Result Process::set_thread_activity(KThread& self, KThread& target, bool pause) {
    if (&self == &target) return rc::Busy;
    if (!target.started || target.exited) return rc::InvalidState;
    ThreadPark& pk = target.park;
    if (!pause) {
        if (!pk.requested.load()) return rc::InvalidState;
#if defined(_WIN32)
        if (pk.os_suspended) { pk.os_suspended = false; pk.requested.store(false); target.host.resume(); return 0; }
#endif
        pk.release();
        return 0;
    }
    if (pk.requested.load()) return rc::InvalidState;
    pk.requested.store(true);
    if (pk.depth.load() > 0) return 0;   // inside the run-time: it parks when it leaves
#if defined(_WIN32)
    target.host.suspend();
    if (pk.depth.load() > 0) { target.host.resume(); return 0; }   // it entered the run-time meanwhile: it may hold a host lock
    pk.os_suspended = true;
    return 0;
#else
    for (unsigned spin = 0;; spin++) {
        if (pk.parked.load() || pk.depth.load() > 0 || target.exited) return 0;
        if (spin % 256 == 0) target.host.interrupt();
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
#endif
}

// nn::svc::ThreadContext: r[29] fp lr sp pc, psr, pad, fpu[32] (128-bit), fpcr, fpsr, tpidr = 0x320 bytes.
Result Process::get_thread_context(KThread& target, uint64_t out) {
    if (!target.park.requested.load()) return rc::InvalidState;
    if (!mem.is_accessible(out, 0x320, MP_RW)) return rc::InvalidPointer;
    const Ctx& c = target.ctx;
    uint8_t* p = mem.host(out);
    std::memset(p, 0, 0x320);
    auto put64 = [&](size_t o, uint64_t v) { std::memcpy(p + o, &v, 8); };
    for (int i = 0; i < 29; i++) put64(size_t(i) * 8, c.x[i]);
    put64(0xE8, c.x[29]); put64(0xF0, c.x[30]); put64(0xF8, c.sp);
    put64(0x100, target.last_pc_hint);   // the exact pc is not tracked: the last supervisor call's return address stands in
    uint32_t psr = (uint32_t(c.n) << 31) | (uint32_t(c.z) << 30) | (uint32_t(c.c) << 29) | (uint32_t(c.vf) << 28);
    std::memcpy(p + 0x108, &psr, 4);
    std::memcpy(p + 0x110, c.v, sizeof c.v);
    std::memcpy(p + 0x310, &c.fpcr, 4); std::memcpy(p + 0x314, &c.fpsr, 4);
    put64(0x318, c.tpidr_el0);
    return 0;
}

} // namespace nxrt
