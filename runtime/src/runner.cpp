#include "nxrt/runner.hpp"
#include "nxrt/nvn.hpp"
#include "nxrt/hostthread.hpp"
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace nxrt {

namespace {
// --readback: takes every frame (so the GPU thread reads it back) and shows nothing.
struct DiscardPresenter final : nvn::Presenter { void present(const nvn::Frame&) override {} };
}

const char* runner_usage() {
    return "usage: nx-run <exefs-dir> --romfs <dir> [--save <dir>] [--headless] [--log-services] [--trace-svc]\n"
           "              [--program <generated-library>]\n"
           "  <exefs-dir>      folder with rtld, main, sdk, subsdk*, main.npdm (plain NSO files)\n"
           "  --romfs <dir>    extracted romfs folder (served to the game as its content storage)\n"
           "  --save <dir>     host folder for the game's save data (default: user data dir)\n"
           "  --language <c>   system language (default en-US; ja fr de it es zh-CN ko nl pt ru zh-TW en-GB fr-CA es-419 zh-Hans zh-Hant pt-BR)\n"
           "  --headless       no window, no audio device (audio is consumed in real time and dropped), no input\n"
           "  --log-services   print every IPC request (service::command and result)\n"
           "  --trace-svc      print every supervisor call on entry and its result on return\n"
           "  --watchdog <s>   dump every thread's wait state when no supervisor call happened for <s> seconds\n"
           "  --dump-threads <s> print every thread's wait state every <s> seconds\n"
           "  --press <BTN> <sec> <hold>   hold a pad button from <sec> seconds for <hold> seconds (repeatable; A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LSTICK RSTICK)\n"
           "  --stick <lx> <ly> <sec> <hold> push the left stick (-1..1) in the same way (repeatable)\n"
           "  --control <file>  read pad commands appended to <file> while the game runs, one per line, starting now (or at the optional absolute time AT): `press BTN HOLD [AT]`, `stick LX LY HOLD [AT]`\n"
           "  --verify-romfs-reads <n>  compare n sampled romfs reads with the host files, abort on mismatch\n"
           "  --program <lib>  generated program library exporting nxrt_program_entry()\n"
           "  --screenshot <sec> <file.png>  save the first frame presented after <sec> seconds (graphics back end)\n"
           "  --screenshot-burst <n>  with --screenshot FILE%d: write n consecutive frames each time one is due (numbered by frame)\n"
           "  --log-nvn        trace the NVN loader and device calls\n"
           "  --present-interval <n>  present every n display refreshes (1 = 60 Hz) instead of what the game asks for (the game asks for 2 = 30 Hz)\n"
           "  --profile <sec>  every <sec> seconds print the frame time split by phase (guest, command translation, uploads, GPU wait, readback, pacing) and the present intervals the game asks for\n"
           "Test tools (to reach a game state quickly; results obtained with them must say so):\n"
           "  --time-scale <n> run the guest clock, every wait, vsync, audio and present cadence n times faster (headless only; the game still needs the CPU)\n"
           "  --no-present     read frames back from the GPU only for screenshots (no window)\n"
           "  --readback       read every presented frame back from the GPU as a window does, without a window (profiling the cost of presenting headless)\n"
           "  --pad-clock frames  --press/--stick/--screenshot/--poke times are presented-frame numbers (default: seconds of guest time)\n"
           "  --poke <hexaddr>[/size] <value> <frame>  write the value (size 1, 2, 4 (default) or 8 bytes; decimal or 0x hex) into guest memory once <frame> frames have been presented\n";
}

bool pad_button_bit(const std::string& n, uint64_t& bit) {
    static const struct { const char* n; uint64_t b; } t[] = {{"A", NPAD_A}, {"B", NPAD_B}, {"X", NPAD_X}, {"Y", NPAD_Y}, {"L", NPAD_L}, {"R", NPAD_R}, {"ZL", NPAD_ZL}, {"ZR", NPAD_ZR},
        {"PLUS", NPAD_Plus}, {"MINUS", NPAD_Minus}, {"UP", NPAD_Up}, {"DOWN", NPAD_Down}, {"LEFT", NPAD_Left}, {"RIGHT", NPAD_Right}, {"LSTICK", NPAD_StickL}, {"RSTICK", NPAD_StickR}};
    std::string u; for (char c : n) u.push_back(char(std::toupper((unsigned char)c)));
    for (auto& e : t) if (u == e.n) { bit = e.b; return true; }
    return false;
}

static int language_index(const std::string& v, std::string& err) {
    static const char* codes[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
    for (int i = 0; i < 18; i++) if (v == codes[i]) return i;
    err = "unknown language '" + v + "' (ja en-US fr de it es zh-CN ko nl pt ru zh-TW en-GB fr-CA es-419 zh-Hans zh-Hant pt-BR)";
    return -1;
}

bool runner_parse(int argc, char** argv, RunnerArgs& o, std::string& err) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&](std::string& dst) {
            if (i + 1 >= argc) { err = a + " needs a value"; return false; }
            dst = argv[++i]; return true; };
        if (a == "--romfs") { if (!val(o.cfg.romfs_dir)) return false; }
        else if (a == "--save") { if (!val(o.cfg.save_dir)) return false; }
        else if (a == "--program") { if (!val(o.program)) return false; }
        else if (a == "--language") { std::string v; if (!val(v)) return false; o.cfg.language = language_index(v, err); if (o.cfg.language < 0) return false; }
        else if (a == "--watchdog") { std::string v; if (!val(v)) return false; o.cfg.watchdog_seconds = std::atoi(v.c_str()); }
        else if (a == "--screenshot") { std::string sec; if (!val(sec) || !val(o.cfg.screenshot_file)) return false; o.cfg.screenshot_sec = std::atof(sec.c_str()); if (o.cfg.screenshot_sec <= 0) o.cfg.screenshot_sec = 0.001; }
        else if (a == "--screenshot-burst") { std::string v; if (!val(v)) return false; o.cfg.screenshot_burst = std::atoi(v.c_str()); if (o.cfg.screenshot_burst < 1) { err = "--screenshot-burst needs a number >= 1"; return false; } }
        else if (a == "--log-nvn") o.cfg.log_nvn = true;
        else if (a == "--present-interval") { std::string v; if (!val(v)) return false; o.cfg.present_interval = std::atoi(v.c_str()); if (o.cfg.present_interval < 1 || o.cfg.present_interval > 8) { err = "--present-interval needs 1..8"; return false; } }
        else if (a == "--profile") { std::string v; if (!val(v)) return false; o.cfg.profile_seconds = std::atof(v.c_str()); if (!(o.cfg.profile_seconds > 0)) { err = "--profile needs a number of seconds > 0"; return false; } }
        else if (a == "--time-scale") {
            std::string v; if (!val(v)) return false;
            o.cfg.time_scale = std::atof(v.c_str());
            if (!(o.cfg.time_scale >= 0.1 && o.cfg.time_scale <= 100)) { err = "--time-scale needs a number between 0.1 and 100"; return false; }
        }
        else if (a == "--no-present") o.cfg.no_present = true;
        else if (a == "--readback") o.cfg.readback = true;
        else if (a == "--pad-clock") {
            std::string v; if (!val(v)) return false;
            if (v == "frames") o.cfg.pad_clock_frames = true; else if (v == "time") o.cfg.pad_clock_frames = false;
            else { err = "--pad-clock needs frames or time"; return false; }
        }
        else if (a == "--poke") {
            if (i + 3 >= argc) { err = "--poke needs ADDR[/SIZE] VALUE FRAME"; return false; }
            ProcessConfig::Poke pk{}; pk.size = 4;
            std::string ad = argv[++i]; auto sl = ad.find('/');
            if (sl != std::string::npos) { pk.size = uint32_t(std::atoi(ad.c_str() + sl + 1)); ad.resize(sl); }
            if (pk.size != 1 && pk.size != 2 && pk.size != 4 && pk.size != 8) { err = "--poke size must be 1, 2, 4 or 8"; return false; }
            pk.addr = std::strtoull(ad.c_str(), nullptr, 16);
            pk.value = std::strtoull(argv[++i], nullptr, 0);
            pk.at_frame = std::strtoull(argv[++i], nullptr, 0);
            o.cfg.pokes.push_back(pk);
        }
        else if (a == "--dump-threads") { std::string v; if (!val(v)) return false; o.cfg.dump_seconds = std::atoi(v.c_str()); }
        else if (a == "--peek") { std::string v; if (!val(v)) return false; o.cfg.peek.push_back(std::strtoull(v.c_str(), nullptr, 16)); }
        else if (a == "--press") {
            if (i + 3 >= argc) { err = "--press needs BUTTON SEC HOLD"; return false; }
            ScriptedInput si; std::string b = argv[++i];
            if (!pad_button_bit(b, si.buttons)) { err = "unknown button '" + b + "' (A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LSTICK RSTICK)"; return false; }
            si.at = std::atof(argv[++i]); si.hold = std::atof(argv[++i]);
            o.cfg.scripted_input.push_back(si);
        }
        else if (a == "--stick") {
            if (i + 4 >= argc) { err = "--stick needs LX LY SEC HOLD (-1.0 .. 1.0)"; return false; }
            ScriptedInput si; si.has_stick = true;
            si.lx = int(std::atof(argv[++i]) * 32767); si.ly = int(std::atof(argv[++i]) * 32767);
            si.at = std::atof(argv[++i]); si.hold = std::atof(argv[++i]);
            o.cfg.scripted_input.push_back(si);
        }
        else if (a == "--control") { if (!val(o.cfg.control_file)) return false; }
        else if (a == "--verify-romfs-reads") { std::string v; if (!val(v)) return false; o.cfg.verify_romfs_reads = std::atoi(v.c_str()); }
        else if (a == "--headless") o.cfg.headless = true;
        else if (a == "--log-services") o.cfg.log_services = true;
        else if (a == "--trace-svc") o.cfg.trace_svc = true;
        else if (a == "-h" || a == "--help") o.help = true;
        else if (!a.empty() && a[0] == '-') { err = "unknown option " + a; return false; }
        else if (o.cfg.exefs_dir.empty()) o.cfg.exefs_dir = a;
        else { err = "unexpected argument " + a; return false; }
    }
    if (!o.help && o.cfg.exefs_dir.empty()) { err = "missing <exefs-dir>"; return false; }
    return true;
}

std::string default_save_dir(uint64_t title) {
    char t[32]; std::snprintf(t, sizeof t, "%016" PRIX64, title);
    std::string base;
#if defined(_WIN32)
    const char* a = std::getenv("APPDATA");
    base = a ? a : ".";
#else
    const char* x = std::getenv("XDG_DATA_HOME");
    const char* h = std::getenv("HOME");
    base = x && *x ? x : (h ? std::string(h) + "/.local/share" : ".");
#endif
    return base + "/nxrecomp/" + t;
}

// ---- crash diagnostics --------------------------------------------------------------------------------------
static Process* g_proc = nullptr;

static void report_fault(uint64_t host_addr) {
    Process* p = g_proc;
    KThread* t = p ? p->current_thread() : nullptr;
    uint64_t base = p ? uint64_t(reinterpret_cast<uintptr_t>(p->mem.base())) : 0;
    bool in_guest = p && host_addr >= base && host_addr < base + GuestMemory::kAsSize;
    std::fprintf(stderr, "[nxrt] FATAL: host memory fault at 0x%" PRIx64, host_addr);
    if (in_guest) {
        uint64_t ga = host_addr - base;
        MemInfo mi = p->mem.query(ga);
        std::fprintf(stderr, ": guest address 0x%" PRIx64 " (block 0x%" PRIx64 "+0x%" PRIx64 " type 0x%x perm %u)", ga, mi.base, mi.size, mi.type, mi.perm);
    }
    std::fprintf(stderr, "\n");
    if (t) std::fprintf(stderr, "        thread '%s' tid=%" PRIu64 " last svc 0x%02X lr=0x%" PRIx64 " sp=0x%" PRIx64 "\n",
                        t->name.c_str(), t->tid, t->last_svc, t->ctx.x[30], t->ctx.sp);
    if (t) {
        std::fprintf(stderr, "        registers:");
        for (int i = 0; i < 30; i++) std::fprintf(stderr, "%sx%d=0x%" PRIx64, i % 4 ? " " : "\n          ", i, t->ctx.x[i]);
        std::fprintf(stderr, "\n");
    }
    if (p) std::fprintf(stderr, "%s", p->dump_threads().c_str());
    std::fflush(stderr);
}

#if defined(_WIN32)
static LONG WINAPI win_filter(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        report_fault(uint64_t(e->ExceptionRecord->ExceptionInformation[1]));
        ExitProcess(139);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void install_crash_handler(Process* p) { g_proc = p; SetUnhandledExceptionFilter(win_filter); }
#else
static void segv(int, siginfo_t* si, void*) {
    report_fault(uint64_t(reinterpret_cast<uintptr_t>(si->si_addr)));
    _exit(139);
}
void install_crash_handler(Process* p) {
    g_proc = p;
    static std::vector<char> altstack(1 << 16);
    stack_t ss{}; ss.ss_sp = altstack.data(); ss.ss_size = altstack.size();
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}
#endif

int runner_run(const GeneratedProgram& prog, const ProcessConfig& cfg_in) {
    ProcessConfig cfg = cfg_in;
    if (cfg.time_scale != 1.0 && !cfg.headless) { std::fprintf(stderr, "nx-run: --time-scale needs --headless (a real audio device cannot run faster)\n"); return 2; }
    Process p(cfg);
    std::string err;
    if (!p.load(prog, err)) { std::fprintf(stderr, "[nxrt] cannot load the program: %s\n", err.c_str()); return 2; }
    if (p.cfg.save_dir.empty()) p.cfg.save_dir = default_save_dir(p.npdm.title_id);
    install_crash_handler(&p);
    {
        bool has_nvn = false;
        for (uint32_t i = 0; i < prog.n_exports; i++) if (std::strcmp(prog.exports[i].name, "nvnBootstrapLoader") == 0) has_nvn = true;
        if (has_nvn) {
            nvn::Config nc;
            if (!p.cfg.headless && !p.cfg.no_present) nc.presenter = nvn::make_window_presenter([&p] { p.request_exit(0); });
            else if (p.cfg.readback) nc.presenter = std::make_shared<DiscardPresenter>();
            nc.screenshot_after = p.cfg.screenshot_sec; nc.screenshot_file = p.cfg.screenshot_file; nc.log = p.cfg.log_nvn; nc.profile_seconds = p.cfg.profile_seconds; nc.screenshot_burst = p.cfg.screenshot_burst; nc.present_interval = p.cfg.present_interval;
            nc.time_scale = p.cfg.time_scale; nc.screenshot_by_frame = p.cfg.pad_clock_frames;
            auto pending = std::make_shared<std::vector<ProcessConfig::Poke>>(p.cfg.pokes);
            nc.on_frame = [&p, pending](uint64_t n) {
                p.frames.store(n + 1);
                for (auto it = pending->begin(); it != pending->end();) {
                    if (n + 1 < it->at_frame) { ++it; continue; }
                    if (!p.mem.is_mapped(it->addr, it->size)) p.fatal("--poke 0x%llx/%u: the address is not mapped", (unsigned long long)it->addr, it->size);
                    std::memcpy(p.mem.host(it->addr), &it->value, it->size);     // little-endian host, like the guest
                    p.log("poke", "wrote 0x%llx (%u bytes) to 0x%llx at frame %llu", (unsigned long long)it->value, it->size, (unsigned long long)it->addr, (unsigned long long)(n + 1));
                    it = pending->erase(it);
                }
            };
            if (!nvn::install(p, prog, std::move(nc), err)) { std::fprintf(stderr, "[nxrt] cannot install the NVN back end: %s\n", err.c_str()); return 2; }
        }
    }
    if (!p.cfg.headless) { if (auto sdl = make_sdl_backend()) p.host = std::move(sdl); }
    std::fprintf(stderr, "[nxrt] title %016" PRIX64 " '%s', %zu modules, entry 0x%" PRIx64 ", main thread priority %u core %u\n",
                 p.npdm.title_id, p.npdm.name.c_str(), p.modules.size(), p.entry_pc, p.npdm.main_thread_priority, p.npdm.default_core);
    int code = p.run();
    std::fflush(stderr);
    return code;
}

int runner_main(int argc, char** argv, const GeneratedProgram* builtin) {
    RunnerArgs a; std::string err;
    raise_timer_resolution();
    if (!runner_parse(argc, argv, a, err)) { std::fprintf(stderr, "nx-run: %s\n%s", err.c_str(), runner_usage()); return 2; }
    if (a.help) { std::fputs(runner_usage(), stdout); return 0; }
    const GeneratedProgram* prog = builtin;
    if (!prog) {
        if (a.program.empty()) {
            std::fprintf(stderr, "nx-run: no generated program. Translate the game with nx-gen, build the output and pass --program <library>\n"
                                 "        (or run the executable the generated project builds).\n");
            return 2;
        }
        using Entry = const GeneratedProgram* (*)();
#if defined(_WIN32)
        HMODULE h = LoadLibraryA(a.program.c_str());
        Entry e = h ? reinterpret_cast<Entry>(GetProcAddress(h, "nxrt_program_entry")) : nullptr;
#else
        void* h = dlopen(a.program.c_str(), RTLD_NOW | RTLD_LOCAL);
        Entry e = h ? reinterpret_cast<Entry>(dlsym(h, "nxrt_program_entry")) : nullptr;
#endif
        if (!h) { std::fprintf(stderr, "nx-run: cannot load %s\n", a.program.c_str()); return 2; }
        if (!e) { std::fprintf(stderr, "nx-run: %s does not export nxrt_program_entry\n", a.program.c_str()); return 2; }
        prog = e();
    }
    return runner_run(*prog, a.cfg);
}

} // namespace nxrt
