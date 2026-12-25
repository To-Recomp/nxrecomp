// Per-process NVN state, the function table, nvnBootstrapLoader and install().
#include <typeinfo>
#include <cstdio>
#include "nvn_state.hpp"
#include <cstdarg>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>
#include "gpu.hpp"
#include "nxrt/rt.hpp"
#include "png.hpp"
#include "shader/translate.hpp"

namespace nxrt::nvn {

Nvn::Nvn(Process& p) : proc(p) {
    register_state_fns(table);
    register_object_fns(table);
    register_command_fns(table);
}
Nvn::~Nvn() { gpu.reset(); }

uint32_t Nvn::add(std::shared_ptr<HostObj> o) {
    std::lock_guard<std::mutex> lk(om);
    uint32_t id;
    if (!free_ids.empty()) { id = free_ids.back(); free_ids.pop_back(); objs[id] = std::move(o); }
    else { id = uint32_t(objs.size()); objs.push_back(std::move(o)); }
    return id;
}
std::shared_ptr<HostObj> Nvn::get(uint32_t id) {
    std::lock_guard<std::mutex> lk(om);
    return id < objs.size() ? objs[id] : nullptr;
}
void Nvn::drop(uint32_t id) {
    std::shared_ptr<HostObj> dead;
    {
        std::lock_guard<std::mutex> lk(om);
        if (id == 0 || id >= objs.size() || !objs[id]) return;
        dead = std::move(objs[id]); free_ids.push_back(id);
    }
}

size_t Nvn::live_objects() {
    std::lock_guard<std::mutex> lk(om);
    return objs.size() - 1 - free_ids.size();
}
std::string Nvn::describe_objects() {
    std::map<std::string, size_t> n;
    size_t live = 0;
    {
        std::lock_guard<std::mutex> lk(om);
        for (auto& o : objs) if (o) { live++; n[typeid(*o).name()]++; }
    }
    std::string r = std::to_string(live) + " host objects";
    for (auto& kv : n) if (kv.second >= 50) r += ", " + std::to_string(kv.second) + " x " + kv.first;
    return r;
}

Nvn& nvn_of(Ctx& c) { return thread_of(c)->proc->ext<Nvn>("nvn"); }

void nvn_fatal(Ctx& c, const char* fmt, ...) {
    char b[512]; va_list ap; va_start(ap, fmt); std::vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    thread_of(c)->proc->fatal("NVN: %s", b);
}

namespace {
constexpr size_t kMaxUnimpl = 700;
template <size_t I> void unimpl(Ctx& c) {
    nvn_fatal(c, "%s is not implemented", I < kAllNamesCount ? kAllNames[I] : "?");
}
template <size_t... I> constexpr std::array<GuestFn, sizeof...(I)> make_unimpl(std::index_sequence<I...>) { return {&unimpl<I>...}; }
const std::array<GuestFn, kMaxUnimpl> kUnimpl = make_unimpl(std::make_index_sequence<kMaxUnimpl>{});
static_assert(true);
}

uint64_t Nvn::proc_address(const char* name) {
    std::lock_guard<std::mutex> lk(fm);
    auto h = host_addr.find(name);
    if (h != host_addr.end()) return h->second;
    GuestFn fn = nullptr;
    auto it = table.fns.find(name);
    if (it != table.fns.end()) fn = it->second;
    else for (size_t i = 0; i < kAllNamesCount; i++) if (!std::strcmp(kAllNames[i], name)) { fn = kUnimpl[i]; break; }
    if (!fn) return 0;
    uint64_t a = proc.register_host_function(fn, name);
    host_addr[name] = a;
    return a;
}

namespace {
void bootstrap_loader(Ctx& c) {
    Nvn& n = nvn_of(c);
    const char* name = reinterpret_cast<const char*>(c.mem + c.x[0]);
    uint64_t a = n.proc_address(name);
    if (n.cfg.log) std::fprintf(stderr, "[nvn] nvnBootstrapLoader(\"%s\") -> 0x%llx\n", name, (unsigned long long)a);
    c.x[0] = a;
}
void device_get_proc_address(Ctx& c) {
    Nvn& n = nvn_of(c);
    const char* name = reinterpret_cast<const char*>(c.mem + c.x[1]);
    c.x[0] = n.proc_address(name);
}

class ScreenshotPresenter final : public Presenter {
public:
    ScreenshotPresenter(std::shared_ptr<Presenter> next, double after, std::string file, bool by_frame, int burst) : next_(std::move(next)), after_(after), interval_(after), file_(std::move(file)), by_frame_(by_frame), burst_(std::max(burst, 1)), t0_(std::chrono::steady_clock::now()) {}
    double elapsed(uint64_t number) const { return by_frame_ ? double(number) : std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count(); }
    bool wants(uint64_t number) override { return burst_left_ > 0 || (!done_ && elapsed(number) >= after_) || (next_ && next_->wants(number)); }
    void present(const Frame& f) override {
        double el = elapsed(f.number);
        if (burst_left_ > 0 || (!done_ && el >= after_)) {
            // a file name containing "%d" makes the screenshot periodic: one every `after_` seconds, numbered by the elapsed second
            bool periodic = file_.find("%d") != std::string::npos;
            std::string name = file_;
            // --screenshot-burst N: the frames after the first one that is due are written too, numbered by frame (a few consecutive frames show what moves between presents)
            if (burst_left_ > 0) burst_left_--;
            else if (burst_ > 1) burst_left_ = burst_ - 1;
            if (periodic) { char b[512]; std::snprintf(b, sizeof b, file_.c_str(), int(by_frame_ || burst_ > 1 ? double(f.number) : el)); name = b; if (burst_left_ == 0 && el >= after_) after_ += interval_; }
            else done_ = true;
            if (!write_png(name, f.width, f.height, f.rgba)) std::fprintf(stderr, "[nvn] cannot write screenshot %s\n", name.c_str());
            else std::fprintf(stderr, "[nvn] screenshot of frame %llu (%ux%u) written to %s\n", (unsigned long long)f.number, f.width, f.height, name.c_str());
        }
        if (next_ && next_->wants(f.number)) next_->present(f);
    }
private:
    std::shared_ptr<Presenter> next_; double after_, interval_; std::string file_; bool by_frame_; std::chrono::steady_clock::time_point t0_; bool done_ = false; int burst_ = 1, burst_left_ = 0;
};
} // namespace

bool install(Process& p, const GeneratedProgram& prog, Config cfg, std::string& err) {
    uint64_t addr = 0;
    for (uint32_t i = 0; i < prog.n_exports; i++) if (!std::strcmp(prog.exports[i].name, "nvnBootstrapLoader")) addr = prog.exports[i].addr;
    if (!addr) { err = "the program exports no nvnBootstrapLoader"; return false; }
    if (cfg.screenshot_after > 0 && !cfg.screenshot_file.empty())
        cfg.presenter = std::make_shared<ScreenshotPresenter>(cfg.presenter, cfg.screenshot_after, cfg.screenshot_file, cfg.screenshot_by_frame, cfg.screenshot_burst);
    if (!cfg.shader_compiler) cfg.shader_compiler = &translate_maxwell;
    Nvn& n = p.ext<Nvn>("nvn");
    n.cfg = std::move(cfg);
    n.table.add("nvnBootstrapLoader", &bootstrap_loader);
    n.table.add("nvnDeviceGetProcAddress", &device_get_proc_address);
    n.bootstrap_addr = addr;
    p.override_function(addr, &bootstrap_loader);
    return true;
}

bool gpu_available(std::string& why) {
    auto c = gl::Context::create(why);
    if (!c) return false;
    if (!c->make_current()) { why = "cannot make the context current"; return false; }
    gl::Api api;
    const char* missing = api.load([&](const char* n) { return c->proc(n); });
    if (missing) { why = std::string("missing ") + missing; return false; }
    gl::GLint maj = 0, min = 0;
    api.glGetIntegerv(gl::GL_MAJOR_VERSION, &maj); api.glGetIntegerv(gl::GL_MINOR_VERSION, &min);
    if (maj < 4 || (maj == 4 && min < 5)) { why = "OpenGL " + std::to_string(maj) + "." + std::to_string(min); return false; }
    c->release();
    return true;
}

} // namespace nxrt::nvn
