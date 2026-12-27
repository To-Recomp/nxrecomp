// Horizon kernel emulation: process, threads, handles, synchronisation objects, SVCs.
//
// Threading model: every guest thread is a host thread that runs recompiled functions with its own
// Ctx. All kernel state (thread wait lists, events, address arbiter, sessions) is protected by one
// kernel mutex (`Process::lock`); every blocked thread waits on its own condition variable so wake
// ups are targeted and ordered by guest priority (lower number = higher priority, FIFO inside a
// priority). Guest memory has its own mutex. The documented limit: no priority inheritance, no
// real core affinity (threads run in parallel on the host).
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "nxrt/context.hpp"
#include "nxrt/host.hpp"
#include "nxrt/hostthread.hpp"
#include "nxrt/ipc.hpp"
#include "nxrt/memory.hpp"
#include "nxrt/npdm.hpp"
#include "nxrt/park.hpp"
#include "nxrt/nso.hpp"
#include "nxrt/rt.hpp"

namespace nxrt {

class Process;
class KThread;
class Interface;

// ---- guest address-space layout (AS39, deterministic) -----------------------------------------------
namespace layout {
constexpr uint64_t kHostFnBase     = 0x04000000ull;          // reserved trampoline region for host functions
constexpr uint64_t kHostFnStride   = 16;
constexpr uint32_t kHostFnMax      = 1u << 16;
constexpr uint64_t kCodeBase       = 0x08000000ull;          // = ASLR region base, first NSO
constexpr uint64_t kAliasBase      = 0x1000000000ull;        // alias region (MapMemory targets, shared memory)
constexpr uint64_t kAliasSize      = 0x1000000000ull;
constexpr uint64_t kHeapBase       = 0x2000000000ull;        // heap region (SetHeapSize)
constexpr uint64_t kHeapSize       = 0x1000000000ull;
constexpr uint64_t kStackBase      = 0x3000000000ull;        // stack region (MapMemory destinations)
constexpr uint64_t kStackSize      = 0x1000000000ull;
constexpr uint64_t kTlsBase        = 0x4000000000ull;        // thread-local / IO region
constexpr uint64_t kTlsSize        = 0x0010000000ull;
constexpr uint64_t kAslrBase       = 0x08000000ull;
constexpr uint64_t kAslrSize       = 0x7FF8000000ull;
constexpr uint64_t kMainStackBase  = 0x4100000000ull;        // main thread stack (Normal memory, inside TLS/IO region gap)
constexpr uint64_t kTlsSlotSize    = 0x200;
constexpr uint64_t kTotalMemory    = 0xC8000000ull;          // application memory pool (3.125 GiB)
constexpr uint64_t kSystemResource = 0;
}

// ---- kernel objects --------------------------------------------------------------------------------
enum class KType { Thread, ReadableEvent, WritableEvent, ClientSession, ServerSession, ServerPort, ClientPort,
                   SharedMemory, TransferMemory, Process, ResourceLimit };

class KObject {
public:
    virtual ~KObject() = default;
    virtual KType type() const = 0;
};

// Object a thread can wait on (svcWaitSynchronization). signaled() is evaluated under Process::lock.
class KSyncObject : public KObject {
public:
    std::vector<KThread*> waiters;
    virtual bool signaled() const = 0;
};

class KReadableEvent : public KSyncObject {
public:
    explicit KReadableEvent(Process& p) : proc(p) {}
    KType type() const override { return KType::ReadableEvent; }
    bool signaled() const override { return sig; }
    void signal();                  // thread-safe; callable from host service threads
    void clear();
    bool is_signaled();             // thread-safe snapshot
    Process& proc;
    bool sig = false;
};

class KWritableEvent : public KObject {
public:
    explicit KWritableEvent(std::shared_ptr<KReadableEvent> r) : readable(std::move(r)) {}
    KType type() const override { return KType::WritableEvent; }
    std::shared_ptr<KReadableEvent> readable;
};

// Shared memory. Host-created objects (hid, fonts...) are written by the host through write(), which
// updates the backing store and every guest view. Writes made by guest code to a view are NOT visible
// through other views or to the host (the flat host reservation cannot alias pages portably).
class KSharedMemory : public KObject {
public:
    KType type() const override { return KType::SharedMemory; }
    explicit KSharedMemory(Process& p, uint64_t sz) : proc(p), size(sz), backing(sz, 0) {}
    Process& proc;
    uint64_t size;
    std::vector<uint8_t> backing;
    std::mutex mtx;
    std::vector<uint64_t> views;           // guest addresses currently mapped
    void write(uint64_t offset, const void* data, size_t n);
    void read(uint64_t offset, void* data, size_t n);
};

class KTransferMemory : public KObject {
public:
    KType type() const override { return KType::TransferMemory; }
    uint64_t addr = 0, size = 0; uint32_t perm = 0;
};

class KResourceLimit : public KObject {
public:
    KType type() const override { return KType::ResourceLimit; }
};

class KProcessObj : public KObject {
public:
    KType type() const override { return KType::Process; }
};

// ---- IPC sessions ---------------------------------------------------------------------------------------
// Server object implemented in C++ (HLE service). One HleConn per session handle; a domain session holds
// many objects behind one handle.
struct HleConn {
    std::vector<std::shared_ptr<Interface>> objects;   // objects[0] = root, object id = index + 1
    bool domain = false;
    std::vector<uint32_t> free_ids;
    uint32_t pointer_buffer_size = 0x8000;
    std::mutex mtx;        // protects `objects`/`domain`
    std::mutex req_mtx;    // one request at a time per session, as on the real server thread
};

// A request queued on a guest-implemented server session.
struct GuestRequest {
    KThread* client = nullptr;
    uint64_t client_buf = 0;
    std::vector<uint8_t> msg;
    bool done = false;
    Result result = 0;
};

class KServerSession : public KSyncObject {
public:
    KType type() const override { return KType::ServerSession; }
    bool signaled() const override { return !pending.empty() || client_closed; }
    std::deque<GuestRequest*> pending;
    GuestRequest* current = nullptr;
    bool client_closed = false;
    Process* proc = nullptr;
};

class KClientSession : public KObject {
public:
    KType type() const override { return KType::ClientSession; }
    ~KClientSession() override;
    std::shared_ptr<HleConn> hle;               // HLE-served session, or
    std::shared_ptr<KServerSession> server;     // guest-served session
    Process* proc = nullptr;
};

class KServerPort : public KSyncObject {
public:
    KType type() const override { return KType::ServerPort; }
    bool signaled() const override { return !pending.empty(); }
    std::deque<std::shared_ptr<KServerSession>> pending;
    std::string name;
};
class KClientPort : public KObject {
public:
    KType type() const override { return KType::ClientPort; }
    std::shared_ptr<KServerPort> server;
};

// ---- handle table ---------------------------------------------------------------------------------------------
class HandleTable {
public:
    static constexpr uint32_t kPseudoProcess = 0xFFFF8000u, kPseudoThread = 0xFFFF8001u;
    static constexpr uint32_t kCapacity = 0x4000;
    // 0 on exhaustion
    uint32_t add(std::shared_ptr<KObject> o);
    std::shared_ptr<KObject> get(uint32_t h) const;
    template <class T> std::shared_ptr<T> get_as(uint32_t h) const { return std::dynamic_pointer_cast<T>(get(h)); }
    // Removes the handle and returns the object so the caller drops it outside the kernel lock.
    std::shared_ptr<KObject> remove(uint32_t h);
    size_t count() const;
private:
    struct Slot { std::shared_ptr<KObject> obj; uint32_t lin = 0; };
    mutable std::mutex mtx_;
    std::vector<Slot> slots_;
    std::vector<uint32_t> free_;
    uint32_t next_lin_ = 1;
};

// ---- threads ---------------------------------------------------------------------------------------------------------------
enum class WaitKind { None, Sync, ArbLock, CondVar, AddrArb, Sleep };

class KThread : public KSyncObject {
public:
    KType type() const override { return KType::Thread; }
    bool signaled() const override { return exited; }

    Process* proc = nullptr;
    Ctx ctx{};
    uint32_t handle = 0;
    uint64_t tid = 0;
    int priority = 44;
    int ideal_core = 0;
    uint64_t core_mask = 1;
    uint64_t tls = 0;
    uint64_t entry = 0, arg = 0, stack_top = 0;
    std::string name;
    bool started = false, exited = false, is_main = false;

    // blocking bookkeeping (under Process::lock)
    std::condition_variable cv;
    WaitKind wait = WaitKind::None;
    bool woken = false;
    Result wake_result = 0;
    bool cancel_sync = false;
    uint64_t wait_addr = 0;          // mutex address (ArbLock/CondVar) or arbiter address (AddrArb)
    uint64_t cv_key = 0;
    uint32_t mutex_tag = 0;          // handle value stored into the mutex when this thread owns it
    uint64_t wait_seq = 0;           // arrival order for FIFO ties
    uint64_t last_pc_hint = 0;       // lr at the last SVC, for diagnostics
    uint32_t last_svc = 0;
    // --dump-threads profile: calls and wall time inside each supervisor call (written by the thread itself, read racily by the dumper)
    uint64_t prof_n[128] = {}, prof_ns[128] = {}, prof_prev_n[128] = {}, prof_prev_ns[128] = {};

    ThreadPark park;   // svcSetThreadActivity
    HostThread host;
};

// Thrown (host exceptions) to unwind a guest thread's native stack.
// Button name (A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LSTICK RSTICK, any case) to its npad bit.
bool pad_button_bit(const std::string& name, uint64_t& bit);

struct ThreadExit {};
struct ProcessExit { int code; };

// ---- process configuration / host callbacks ---------------------------------------------------------------------
// A scripted controller input: buttons held (and optionally sticks pushed) from `at` for `hold` seconds after start.
struct ScriptedInput { uint64_t buttons = 0; double at = 0, hold = 0.2; bool has_stick = false; int32_t lx = 0, ly = 0, rx = 0, ry = 0; };

struct ProcessConfig {
    std::string exefs_dir;
    std::string romfs_dir;
    std::string save_dir;          // per-title save root on the host (created on demand)
    bool headless = false;
    bool log_services = false;
    bool trace_svc = false;
    std::vector<uint64_t> peek;    // guest addresses whose u64 value is printed with every thread dump (debugging)
    std::vector<ScriptedInput> scripted_input;   // --press / --stick
    std::string control_file;      // --control: pad commands appended to this file while the game runs (see runner.cpp)
    std::function<int32_t(int64_t)> utc_offset;    // seconds east of UTC at a POSIX time, for the guest's time zone; empty: the host's zone
    int verify_romfs_reads = 0;    // >0: compare that many romfs reads against the host files (fatal on mismatch)
    int dump_seconds = 0;          // >0: print every thread's wait state every this many seconds
    int watchdog_seconds = 0;      // >0: dump every thread's state when no SVC happened for this long
    std::string name = "game";
    int language = 1;              // nn::settings language index (1 = en-US)
    int region = 1;                // 0 Japan, 1 USA, 2 Europe
    // NVN (graphics) back end: see nxrt/nvn.hpp
    double screenshot_sec = 0;                  // --screenshot SEC FILE: save the first frame presented after SEC seconds
    std::string screenshot_file;
    int screenshot_burst = 1;                   // --screenshot-burst N
    bool log_nvn = false;                       // --log-nvn
    int present_interval = 0;                   // --present-interval N: override the interval the game presents with
    double profile_seconds = 0;                 // --profile SEC: per-phase frame time report every SEC seconds
    // ---- test accelerators (docs: README "Test tools") ----
    double time_scale = 1.0;                    // --time-scale N: the guest clock and every wait, vsync and audio cadence run N times faster (headless only)
    bool readback = false;                      // --readback: read every frame back as a window would, but show nothing (measures the cost of presenting)
    bool no_present = false;                    // --no-present: read frames back from the GPU only for screenshots
    bool pad_clock_frames = false;              // --pad-clock frames: --press/--stick/--screenshot times are presented-frame numbers
    struct Poke { uint64_t addr, value; uint32_t size; uint64_t at_frame; };
    std::vector<Poke> pokes;                    // --poke ADDR VAL AT_FRAME [SIZE]: write guest memory once the frame is presented (TEST states only)
};

class Process {
public:
    explicit Process(const ProcessConfig& cfg);
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    // ---- life cycle ----
    // Load NSOs from cfg.exefs_dir (rtld first, then main, subsdk0..9, sdk), main.npdm, reserve memory.
    bool load(const GeneratedProgram& prog, std::string& err);
    // Load only the memory image/threads machinery with caller-provided modules (tests).
    bool init_memory(std::string& err);
    bool load_modules(std::vector<LoadedModule> mods, std::string& err);
    // Create the main thread (x0 = 0, x1 = handle, pc = entry) and block until the process exits.
    int run();
    // Create the main thread and start it at `entry` with x0 = x0, x1 = handle (tests / custom entry).
    KThread* start_main_thread(uint64_t entry, uint64_t x0 = 0);
    int wait_exit();

    // ---- execution of guest code ----
    void register_program(const GeneratedProgram& prog);
    const GeneratedProgram* program() const { return prog_; }
    uint64_t register_host_function(GuestFn fn, const char* name);   // returns the guest address
    void call(Ctx& c, uint64_t target);                             // nxrt_dispatch implementation
    // Replace the guest function at `guest_addr` by a host function: checked first by call() (also for direct
    // calls only if the generated code goes through nxrt_dispatch). Register before the process starts running.
    void override_function(uint64_t guest_addr, GuestFn fn) { overrides_[guest_addr] = fn; }
    void svc(KThread& t, uint32_t imm);

    // ---- kernel services for HLE code ----
    uint32_t add_handle(std::shared_ptr<KObject> o) { return handles.add(std::move(o)); }
    std::shared_ptr<KReadableEvent> new_event() { return std::make_shared<KReadableEvent>(*this); }
    uint32_t make_session(std::shared_ptr<Interface> root);         // new client session handle served by root
    KThread* current_thread() const;
    uint64_t tick() const;                                          // 19.2 MHz counter
    std::atomic<uint64_t> frames{0};                                // frames presented so far (NVN back end)
    int64_t real_ns(int64_t guest_ns) const { return cfg.time_scale == 1.0 ? guest_ns : int64_t(double(guest_ns) / cfg.time_scale); }
    std::chrono::microseconds real_us(int64_t guest_us) const { return std::chrono::microseconds(real_ns(guest_us)); }
    uint64_t ns_since_start() const;
    [[noreturn]] void fatal(const char* fmt, ...) const;
    void log(const char* tag, const char* fmt, ...) const;
    void logv(const char* tag, const char* fmt, va_list ap) const;

    // ---- public state ----
    ProcessConfig cfg;
    NpdmInfo npdm;
    GuestMemory mem;
    HandleTable handles;
    std::vector<LoadedModule> modules;
    std::mutex lock;                                    // kernel lock
    std::condition_variable exit_cv;

    // named ports served by C++ ("sm:") and the services behind `sm:`
    using Factory = std::function<std::shared_ptr<Interface>(Process&)>;
    std::map<std::string, Factory> named_ports;
    std::map<std::string, Factory> services;
    std::map<std::string, std::shared_ptr<KServerPort>> guest_ports;   // ManageNamedPort registrations

    // Per-process state owned by services (applet state, hid shared memory...): created on first use.
    template <class T> T& ext(const char* key) {
        std::lock_guard<std::mutex> lk(ext_mtx_);
        auto& e = ext_[key];
        if (!e) e = std::make_shared<T>(*this);
        return *static_cast<T*>(e.get());
    }

    // Optional sink for log lines (tests); when empty lines go to stderr.
    std::function<void(const std::string& tag, const std::string& line)> log_hook;

    // host back end for input/audio (null by default; the runner installs the SDL one)
    std::shared_ptr<HostBackend> host;

    // memory bookkeeping
    uint64_t heap_size = 0;
    uint64_t entry_pc = 0;
    uint64_t pid = 0x51;

    // ---- svc implementation helpers (used by svc.cpp and tests) ----
    KThread* new_thread(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core, const char* name);
    uint64_t alloc_tls();
    void free_tls(uint64_t a);
    // resolve a (possibly pseudo) thread handle
    std::shared_ptr<KThread> thread_from_handle(KThread& cur, uint32_t h);
    void start_host_thread(KThread& t);
    void thread_main(KThread* t);
    Result set_thread_activity(KThread& self, KThread& target, bool pause);
    Result get_thread_context(KThread& target, uint64_t out);
    void wake_one(KThread* t, Result r);                // under lock: unblock t with result r
    void notify_waiters(KSyncObject& o);                // under lock
    Result wait_sync(KThread& t, const uint32_t* hs, uint32_t n, int64_t timeout_ns, int32_t& index);
    Result arbitrate_lock(KThread& t, uint32_t owner, uint64_t addr, uint32_t tag);
    Result arbitrate_unlock(KThread& t, uint64_t addr);
    Result wait_pwk(KThread& t, uint64_t addr, uint64_t key, uint32_t tag, int64_t timeout_ns);
    void signal_pwk(uint64_t key, int32_t count);
    Result wait_for_address(KThread& t, uint64_t addr, uint32_t type, int32_t value, int64_t timeout_ns);
    Result signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count);
    Result sleep(KThread& t, int64_t ns);
    Result send_sync_request(KThread& t, uint32_t handle, uint64_t buf, uint64_t size);
    Result reply_and_receive(KThread& t, uint64_t buf, uint64_t size, const uint32_t* hs, uint32_t n, uint32_t reply_target, int64_t timeout_ns, int32_t& index);
    Result get_info(KThread& t, uint32_t id0, uint32_t handle, uint64_t id1, uint64_t& out);
    void request_exit(int code);
    bool terminating() const { return terminating_.load(); }
    std::string dump_threads();                         // one line per live thread: wait kind, last svc, lr
    // NXRT_WATCH=<hex guest address>: report the first time the u64 there looks like garbage (above 2^48), naming the host call / supervisor call / IPC command that just ended
    void watch_check(const char* what, const char* detail = "");
    void audit_object(Ctx& c, const char* name);
    std::string profile_report(double seconds);         // --dump-threads: per thread time in supervisor calls and per IPC command since the last report
    void note_ipc(const char* service, const char* command, uint64_t ns);

private:
    void do_svc_(KThread& t, uint32_t imm);
    Result mutex_unlock_locked_(KThread& cur, uint64_t addr, uint32_t& value_out, KThread*& new_owner);
    void try_acquire_mutex_locked_(KThread* req);
    std::shared_ptr<KThread> find_thread_locked_(uint32_t tid);

    std::vector<std::shared_ptr<KThread>> threads_;   // all threads ever created and not yet reaped
    uint64_t next_tid_ = 0x80;
    uint64_t wait_seq_ = 0;
    std::vector<uint64_t> free_tls_;
    uint64_t tls_next_ = layout::kTlsBase;
    std::atomic<bool> terminating_{false};
    std::atomic<uint64_t> svc_count_{0};
    std::mutex ipc_prof_mtx_;
    std::map<std::string, std::pair<uint64_t, uint64_t>> ipc_prof_;   // "service::command" -> calls, ns
    std::thread watchdog_;
    int exit_code_ = 0;
    bool exited_ = false;
    std::chrono::steady_clock::time_point start_;
    mutable std::mutex log_mtx_;
    std::atomic<GuestFn> host_fns_[layout::kHostFnMax]{};
    std::vector<std::string> host_fn_names_;
    std::atomic<uint32_t> n_host_fns_{0};
    const GeneratedProgram* prog_ = nullptr;
    std::unordered_map<uint64_t, GuestFn> overrides_;
    std::vector<KThread*> condvar_, mutex_waiters_, arb_waiters_;
    uint64_t rng_state_ = 0x9E3779B97F4A7C15ull;
    uint32_t res_limit_handle_ = 0;
    std::mutex ext_mtx_;
    std::map<std::string, std::shared_ptr<void>> ext_;
};

// Convenience: guest thread behind a Ctx (set by the run-time for every guest thread).
inline KThread* thread_of(Ctx& c) { return static_cast<KThread*>(c.rt); }

} // namespace nxrt
