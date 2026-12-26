// GPU worker: context ownership, command playback, textures, presentation. See docs/NVN.md.
#include "gpu.hpp"
#include "nxrt/hostmem.hpp"
#include "png.hpp"
#if defined(__linux__)
#include <execinfo.h>
#endif
#include <chrono>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace nxrt::nvn {
using namespace gl;

namespace {
// Key of a cached texture view: the texture object and everything that makes the view different from it.
struct ViewKey {
    uint64_t tex; uint32_t fmt, target; int32_t lmin, lcnt, amin, acnt; uint8_t swz[4]; uint32_t ds;
    bool operator==(const ViewKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
};
static_assert(sizeof(ViewKey) == 40, "ViewKey must have no padding (it is compared and hashed as bytes)");
struct BytesHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { uint64_t h = 1469598103934665603ull; for (unsigned char c : s) h = (h ^ c) * 1099511628211ull; return size_t(h); }
    size_t operator()(const ViewKey& k) const { return (*this)(std::string_view(reinterpret_cast<const char*>(&k), sizeof k)); }
};
std::mutex g_retire_m;
std::vector<uint32_t> g_retire_tex, g_retire_prog;
std::atomic<bool> g_retire_pending{false};

uint32_t gl_target_of(uint32_t t) {
    switch (t) {
    case NVN_TEXTURE_TARGET_1D: return GL_TEXTURE_1D;
    case NVN_TEXTURE_TARGET_2D: return GL_TEXTURE_2D;
    case NVN_TEXTURE_TARGET_3D: return GL_TEXTURE_3D;
    case NVN_TEXTURE_TARGET_1D_ARRAY: return GL_TEXTURE_1D_ARRAY;
    case NVN_TEXTURE_TARGET_2D_ARRAY: return GL_TEXTURE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_2D_MULTISAMPLE: return GL_TEXTURE_2D_MULTISAMPLE;
    case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
    case NVN_TEXTURE_TARGET_RECTANGLE: return GL_TEXTURE_RECTANGLE;
    case NVN_TEXTURE_TARGET_CUBEMAP: return GL_TEXTURE_CUBE_MAP;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return GL_TEXTURE_CUBE_MAP_ARRAY;
    default: return 0;
    }
}
bool target_layered(uint32_t t) {
    return t == NVN_TEXTURE_TARGET_3D || t == NVN_TEXTURE_TARGET_1D_ARRAY || t == NVN_TEXTURE_TARGET_2D_ARRAY || t == NVN_TEXTURE_TARGET_CUBEMAP ||
           t == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY || t == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY;
}
uint32_t gl_swz(uint8_t s) {
    static const uint32_t m[6] = {GL_ZERO, GL_ONE, GL_RED, 0x1904, 0x1905, 0x1906};
    return m[s < 6 ? s : 2];
}
uint32_t gl_blend_func(uint32_t f) {
    switch (f) {
    case NVN_BLEND_FUNC_ZERO: return GL_ZERO; case NVN_BLEND_FUNC_ONE: return GL_ONE;
    case NVN_BLEND_FUNC_SRC_COLOR: return GL_SRC_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA: return GL_SRC_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA: return GL_ONE_MINUS_SRC_ALPHA;
    case NVN_BLEND_FUNC_DST_ALPHA: return GL_DST_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA: return GL_ONE_MINUS_DST_ALPHA;
    case NVN_BLEND_FUNC_DST_COLOR: return GL_DST_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_DST_COLOR: return GL_ONE_MINUS_DST_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA_SATURATE: return GL_SRC_ALPHA_SATURATE;
    case NVN_BLEND_FUNC_SRC1_COLOR: return GL_SRC1_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_SRC1_COLOR: return GL_ONE_MINUS_SRC1_COLOR;
    case NVN_BLEND_FUNC_SRC1_ALPHA: return GL_SRC1_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA: return GL_ONE_MINUS_SRC1_ALPHA;
    case NVN_BLEND_FUNC_CONSTANT_COLOR: return GL_CONSTANT_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_COLOR: return GL_ONE_MINUS_CONSTANT_COLOR;
    case NVN_BLEND_FUNC_CONSTANT_ALPHA: return GL_CONSTANT_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_ALPHA: return GL_ONE_MINUS_CONSTANT_ALPHA;
    default: return GL_ONE;
    }
}
uint32_t gl_blend_eq(uint32_t e) {
    switch (e) {
    case NVN_BLEND_EQUATION_SUB: return GL_FUNC_SUBTRACT; case NVN_BLEND_EQUATION_REVERSE_SUB: return GL_FUNC_REVERSE_SUBTRACT;
    case NVN_BLEND_EQUATION_MIN: return GL_MIN; case NVN_BLEND_EQUATION_MAX: return GL_MAX; default: return GL_FUNC_ADD;
    }
}
uint32_t gl_cmp(uint32_t f) { return (f >= 1 && f <= 8) ? GL_NEVER + (f - 1) : GL_ALWAYS; }
uint32_t gl_stencil_op(uint32_t o) {
    static const uint32_t m[9] = {GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return m[o <= 8 ? o : 1];
}
uint32_t gl_wrap(uint32_t w) {
    switch (w) {
    case NVN_WRAP_MODE_REPEAT: return GL_REPEAT; case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE: return GL_MIRROR_CLAMP_TO_EDGE;
    case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: return GL_MIRROR_CLAMP_TO_EDGE; case NVN_WRAP_MODE_CLAMP_TO_BORDER: return GL_CLAMP_TO_BORDER;
    case NVN_WRAP_MODE_MIRRORED_REPEAT: return GL_MIRRORED_REPEAT; default: return GL_CLAMP_TO_EDGE;
    }
}
uint32_t stage_bit(uint32_t s) { static const uint32_t b[5] = {GL_VERTEX_SHADER_BIT, GL_FRAGMENT_SHADER_BIT, GL_GEOMETRY_SHADER_BIT, GL_TESS_CONTROL_SHADER_BIT, GL_TESS_EVALUATION_SHADER_BIT}; return b[s]; }
uint32_t stage_type(uint32_t s) { static const uint32_t b[5] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER, GL_GEOMETRY_SHADER, GL_TESS_CONTROL_SHADER, GL_TESS_EVALUATION_SHADER}; return b[s]; }
uint64_t ceil_div64(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

struct VAttr { int size; uint32_t type; bool norm, integer; };
} // anonymous

static VAttr vertex_attr(Gpu* g, uint32_t fmt, const char* what);

struct Gpu::State {
    BlendStateData blend[8]{};
    ColorStateData color{0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS, 0};
    ChannelMaskData cmask{0xFFFFFFFFu};
    DepthStencilData ds{0, NVN_DEPTH_FUNC_LESS, 0, 0, 0, 0, {0, 0}};
    PolygonData poly{NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    MultisampleData ms{};
    VertexAttribData attr[16]{}; bool attr_on[16]{};
    VertexStreamData stream[16]{};
    Range vbuf[16]{}; Range ubo[6][16]{};
    uint64_t tex_handle[6][128]{}, samp_handle[6][128]{};
    std::shared_ptr<ProgramObj> prog[5];
    float vp[16][4]{}; bool vp_set = false; int vp_count = 1;
    int sc[16][4]{}; bool sc_set = false;
    float dr[16][2] = {{0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}};     // NVN default depth range
    RT color_rt[8]; int n_color = 0; RT depth_rt;
    bool logged_binding[6][32] = {};
    std::shared_ptr<TexPool> tex_pool; std::shared_ptr<SamplerPoolObj> samp_pool;
    bool prim_restart = false; uint32_t restart_index = 0;
    float blend_color[4]{}, point_size = 1, line_width = 1, poly_offset[3]{}, alpha_ref = 0;
    uint32_t sample_mask = 0xFFFFFFFFu; bool raster_discard = false, depth_clamp = false, render_enable = true;
    uint32_t stencil_ref[2]{}, stencil_mask[2]{0xFF, 0xFF}, stencil_vmask[2]{0xFF, 0xFF};
    float depth_bounds[3]{0, 0, 1};
    // GL objects
    uint32_t vao = 0, pipeline = 0, ring = 0, empty_vao = 0;
    uint64_t ring_cap = 0, ring_pos = 0;
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> upload_cache;     // (guest addr, size) -> ring offset, valid within one submit
    std::map<std::vector<uint64_t>, uint32_t> fbos;
    std::unordered_map<std::string, uint32_t, BytesHash, std::equal_to<>> samplers;        // key: the bytes of a SamplerDesc
    std::unordered_map<ViewKey, uint32_t, BytesHash> views;
    // What the GL context currently has bound (a draw only changes what differs); ~0 = unknown. Reset by reset_shadows().
    struct { uint32_t fmt = 0, offset = 0, stream = 0; bool enabled = false, known = false; } sh_attr[16];
    struct { uint64_t off = ~0ull; uint32_t stride = 0, divisor = 0; } sh_stream[16];
    struct { uint64_t off = ~0ull, size = 0; } sh_ubo[64];
    uint32_t sh_stage[5] = {~0u, ~0u, ~0u, ~0u, ~0u};
    uint32_t sh_tex[96], sh_samp[96];
    std::vector<uint64_t> fb_key, fb_prev_key; uint32_t fb_prev_w = 0, fb_prev_h = 0;
    bool fixed_valid = false; std::vector<uint8_t> fixed_snap, fixed_prev;                  // apply_fixed_state: the inputs of the last application
    uint32_t fbo_w = 0, fbo_h = 0;
    uint32_t cur_fbo = 0;
    uint32_t clip_origin = 0, clip_depth = 0;
    uint64_t draws = 0;
};

static constexpr int kTraceNever = 1 << 30;     // TRACE_AFTER while NXRT_NVN_TRACE_FILE has not appeared

Gpu::Gpu(Nvn& n) : mem(n.proc.mem.base()), nvn_(n), st_(std::make_unique<State>()) {
    // Debug aids (environment): NXRT_NVN_DRAW_TRACE=<file> per-draw trace, NXRT_NVN_TRACE_FRAME=<n> restrict tracing/skipping to presented frame n,
    // NXRT_NVN_SKIP_DRAW=<i> / NXRT_NVN_ONLY_DRAW=<i> skip / keep only draw i of that frame, NXRT_NVN_NO_A2C=1 ignores alpha-to-coverage.
    auto num = [](const char* k, int d) { const char* v = std::getenv(k); return v ? std::atoi(v) : d; };
    dbg_.frame = num("NXRT_NVN_TRACE_FRAME", -1); dbg_.skip = num("NXRT_NVN_SKIP_DRAW", -1); dbg_.only = num("NXRT_NVN_ONLY_DRAW", -1);
    dbg_.stats = num("NXRT_NVN_STATS", 0) != 0; dbg_.no_cull = num("NXRT_NVN_NO_CULL", 0) != 0; dbg_.no_depth = num("NXRT_NVN_NO_DEPTH", 0) != 0; dbg_.flip_front = num("NXRT_NVN_FLIP_FRONT", 0) != 0;
    dbg_.no_cache = num("NXRT_NVN_NO_STATE_CACHE", 0) != 0; dbg_.sync_fences = num("NXRT_NVN_SYNC_FENCES", 0) != 0;
    dbg_.no_a2c = num("NXRT_NVN_NO_A2C", 0) != 0; dbg_.after = num("NXRT_NVN_TRACE_AFTER", -1); dbg_.min_draws = num("NXRT_NVN_TRACE_MIN_DRAWS", 0);   // seconds since start: trace the first frame at or after it
    t_start_ = std::chrono::steady_clock::now();
    if (const char* f = std::getenv("NXRT_NVN_DRAW_TRACE")) dbg_.trace = std::fopen(f, "w");
    if (const char* d = std::getenv("NXRT_NVN_DUMP_RT")) dbg_.dump_rt = d;
    if (n.cfg.profile_seconds > 0) prof_ = std::make_unique<Profiler>(n.cfg.profile_seconds);
    if (const char* t = std::getenv("NXRT_NVN_TRACE_FILE")) dbg_.trigger = t;
    if (!dbg_.trigger.empty() && dbg_.after < 0 && dbg_.frame < 0) dbg_.after = kTraceNever;   // nothing is traced until the file appears
}
// NXRT_NVN_TRACE_FILE=<path>: when the file exists (create it while the game shows the screen of interest) it is removed and the next frame (or the
// next one with TRACE_MIN_DRAWS draws) is traced, as if TRACE_AFTER had just elapsed. Polled at most four times a second.
void Gpu::poll_trace_trigger() {
    if (dbg_.trigger.empty()) return;
    if (trace_armed_ && dbg_.frame >= 0 && present_seq_ > uint64_t(dbg_.frame) + 1) {    // the traced frame is over: wait for the next file
        trace_armed_ = false; dbg_.frame = -1; dbg_.after = kTraceNever;
    }
    if (dbg_.after != kTraceNever || dbg_.frame >= 0) return;
    static auto last = std::chrono::steady_clock::time_point{};
    auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::milliseconds(250)) return;
    last = now;
    if (FILE* f = std::fopen(dbg_.trigger.c_str(), "rb")) {
        std::fclose(f); std::remove(dbg_.trigger.c_str());
        dbg_.after = 0; trace_armed_ = true;
    }
}
Gpu::~Gpu() {
    { std::lock_guard<std::mutex> lk(m_); stop_ = true; }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    { std::lock_guard<std::mutex> lk(dm_); dstop_ = true; }
    dcv_.notify_all();
    if (disp_th_.joinable()) disp_th_.join();
}

bool Gpu::start(std::string& err) {
    auto fut = started_.get_future();
    th_ = std::thread([this] { loop(); });
    err = fut.get();
    if (err.empty()) disp_th_ = std::thread([this] { display_loop(); });
    return err.empty();
}

void Gpu::st_cache_clear() { st_->upload_cache.clear(); }
void Gpu::post(std::function<void()> f) {
    { std::lock_guard<std::mutex> lk(m_); q_.push_back(std::move(f)); }
    cv_.notify_one();
}
void Gpu::finish() {
    auto p = std::make_shared<std::promise<void>>();
    auto f = p->get_future();
    post([p] { p->set_value(); });
    f.wait();
    drain_display();
}
void Gpu::drain_display() {
    std::unique_lock<std::mutex> lk(dm_);
    dcv_idle_.wait(lk, [&] { return dq_.empty() && !d_busy_; });
}
void Gpu::retire_texture(uint32_t id) { std::lock_guard<std::mutex> lk(g_retire_m); g_retire_tex.push_back(id); g_retire_pending = true; retired_total_++; }
void Gpu::retire_program(uint32_t id) { std::lock_guard<std::mutex> lk(g_retire_m); g_retire_prog.push_back(id); g_retire_pending = true; }
TextureObj::~TextureObj() { if (gl) Gpu::retire_texture(gl); }
ProgramObj::~ProgramObj() { if (gl_program) Gpu::retire_program(gl_program); }

void Gpu::die(const char* fmt, ...) {
    char b[512]; va_list ap; va_start(ap, fmt); std::vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    nvn_.proc.fatal("NVN GPU: %s", b);
}
void Gpu::check_gl(const char* what) {
    GLenum e = gl_.glGetError();
    if (e != GL_NO_ERROR) die("OpenGL error 0x%x after %s", e, what);
}

void Gpu::loop() {
    std::string err;
    ctx_ = gl::Context::create(err);
    if (ctx_ && !ctx_->make_current()) { err = "cannot make the OpenGL context current"; ctx_.reset(); }
    if (ctx_) {
        const char* missing = gl_.load([&](const char* n) { return ctx_->proc(n); });
        if (missing) err = std::string("the OpenGL driver lacks ") + missing + " (OpenGL 4.5 core is required)";
        else {
            GLint maj = 0, min = 0;
            gl_.glGetIntegerv(GL_MAJOR_VERSION, &maj); gl_.glGetIntegerv(GL_MINOR_VERSION, &min);
            if (maj < 4 || (maj == 4 && min < 5)) err = "OpenGL " + std::to_string(maj) + "." + std::to_string(min) + " found, 4.5 is required";
        }
    }
    if (!err.empty()) { started_.set_value(err); return; }
    {
        GLint v = 0;
        gl_.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &v); ubo_align_ = std::max<uint32_t>(uint32_t(v), 16);
        gl_.glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &v); max_ubo_bindings_ = uint32_t(v);
        GLint n = 0; gl_.glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (int i = 0; i < n; i++) {
            const char* e = reinterpret_cast<const char*>(gl_.glGetStringi(GL_EXTENSIONS, GLuint(i)));
            if (e && !std::strcmp(e, "GL_KHR_texture_compression_astc_ldr")) astc_ = true;
            if (e && !std::strcmp(e, "GL_EXT_texture_filter_anisotropic")) anisotropy_ = true;
        }
        gl_.glCreateVertexArrays(1, &st_->vao); gl_.glBindVertexArray(st_->vao);
        gl_.glCreateProgramPipelines(1, &st_->pipeline); gl_.glBindProgramPipeline(st_->pipeline);
        st_->ring_cap = 64ull << 20;
        gl_.glCreateBuffers(1, &st_->ring);
        gl_.glNamedBufferStorage(st_->ring, GLsizeiptr(st_->ring_cap), nullptr, GL_DYNAMIC_STORAGE_BIT);
        gl_.glVertexArrayElementBuffer(st_->vao, st_->ring);     // every indexed draw reads its indices from the ring
        reset_shadows();
        gl_.glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
        if (std::getenv("NXRT_NVN_GL_DEBUG") && gl_.glDebugMessageCallback) {      // synchronous KHR_debug messages with the current command and a host backtrace
            gl_.glEnable(0x92E0 /* GL_DEBUG_OUTPUT */); gl_.glEnable(0x8242 /* GL_DEBUG_OUTPUT_SYNCHRONOUS */);
            gl_.glDebugMessageCallback(reinterpret_cast<void*>(&Gpu::gl_debug_cb), this);
        }
        gl_.glEnable(GL_PROGRAM_POINT_SIZE);
        gl_.glEnable(GL_FRAMEBUFFER_SRGB);              // sRGB attachments blend and store in linear space, as on the hardware
        gl_.glPixelStorei(GL_UNPACK_ALIGNMENT, 1); gl_.glPixelStorei(GL_PACK_ALIGNMENT, 1);
        if (gl_.glGetError() != GL_NO_ERROR) { started_.set_value("OpenGL initialisation failed"); return; }
        const char* r = reinterpret_cast<const char*>(gl_.glGetString(GL_RENDERER));
        if (nvn_.cfg.log) std::fprintf(stderr, "[nvn] OpenGL %d.%d on %s\n", 4, 5, r ? r : "?");
    }
    t0_ = std::chrono::steady_clock::now(); { std::lock_guard<std::mutex> lk(dm_); pacer_ = PresentPacer(t0_); }
    started_.set_value(std::string());
    for (;;) {
        std::function<void()> f;
        {
            std::unique_lock<std::mutex> lk(m_);
            while (!stop_ && q_.empty()) {
                if (fences_.empty()) { ScopedPhase wait(prof_.get(), Phase::Wait); cv_.wait(lk); }
                else { lk.unlock(); wait_front_fence(std::chrono::microseconds(500)); lk.lock(); }
            }
            if (q_.empty()) break;
            f = std::move(q_.front()); q_.pop_front();
        }
        if (g_retire_pending.exchange(false)) {
            std::vector<uint32_t> t, p;
            { std::lock_guard<std::mutex> lk(g_retire_m); t.swap(g_retire_tex); p.swap(g_retire_prog); }
            if (!t.empty()) {
                // Views and framebuffers refer to the retired textures: delete them too (dropping the map entries alone leaked GL objects and their driver memory)
                std::vector<uint32_t> dead = t;
                for (auto& kv : st_->views) dead.push_back(kv.second);
                gl_.glDeleteTextures(GLsizei(dead.size()), dead.data());
                if (prof_) prof_->count(Counter::TextureDeletes, t.size());
                for (auto& kv : st_->fbos) gl_.glDeleteFramebuffers(1, &kv.second);
                st_->fbos.clear(); st_->views.clear();
                std::fill(std::begin(st_->sh_tex), std::end(st_->sh_tex), ~0u);          // the units may hold deleted textures
                st_->fb_prev_key.clear();
            }
            for (uint32_t x : p) gl_.glDeleteProgram(x);
            if (!p.empty()) std::fill(std::begin(st_->sh_stage), std::end(st_->sh_stage), ~0u);
        }
        f();
        if (!fences_.empty()) poll_fences();
    }
    while (!fences_.empty()) wait_front_fence(std::chrono::milliseconds(100));
    ctx_->release();
}

void Gpu::reset_shadows() {
    State& s = *st_;
    std::fill(std::begin(s.sh_tex), std::end(s.sh_tex), ~0u); std::fill(std::begin(s.sh_samp), std::end(s.sh_samp), ~0u);
    std::fill(std::begin(s.sh_stage), std::end(s.sh_stage), ~0u);
    s.fb_prev_key.clear(); s.cur_fbo = 0; s.fixed_valid = false;
    for (auto& a : s.sh_attr) a.known = false;
    for (auto& v : s.sh_stream) v = {};
    for (auto& u : s.sh_ubo) u = {};
}

// ---- streaming uploads --------------------------------------------------------------------------------------------------------------------
uint64_t Gpu::stream_upload(const uint8_t* src, uint64_t size, uint64_t pad_to) {
    uint64_t total = std::max(size, pad_to);
    ScopedPhase prof(prof_.get(), Phase::Upload);
    if (prof_) prof_->count(Counter::UploadBytes, total);
    uint64_t align = std::max<uint64_t>(ubo_align_, 256);
    if (total > st_->ring_cap) die("a single buffer binding of %llu bytes exceeds the %llu byte upload ring", (unsigned long long)total, (unsigned long long)st_->ring_cap);
    uint64_t off = (st_->ring_pos + align - 1) & ~(align - 1);
    if (off + total > st_->ring_cap) { off = 0; st_->upload_cache.clear(); }
    if (pad_to > size) {
        std::vector<uint8_t> tmp(total, 0);
        if (size) std::memcpy(tmp.data(), src, size);
        gl_.glNamedBufferSubData(st_->ring, GLintptr(off), GLsizeiptr(total), tmp.data());
    } else if (size) {
        gl_.glNamedBufferSubData(st_->ring, GLintptr(off), GLsizeiptr(size), src);
    }
    st_->ring_pos = off + total;
    return off;
}
uint64_t Gpu::upload_cached(uint64_t addr, uint64_t size, uint64_t pad_to) {
    auto key = std::make_pair(addr, std::max(size, pad_to) | (pad_to ? (1ull << 62) : 0));
    auto it = st_->upload_cache.find(key);
    if (it != st_->upload_cache.end()) return it->second;
    uint64_t off = stream_upload(mem + addr, size, pad_to);
    st_->upload_cache[key] = off;
    return off;
}

// ---- textures ---------------------------------------------------------------------------------------------------------------------------------
uint32_t Gpu::ensure_texture(TextureObj& t) {
    if (t.gl) return t.gl;
    const FormatInfo& fi = format_info(t.d.format);
    if (!fi.supported) die("texture format 0x%x (%s) has no OpenGL equivalent", t.d.format, fi.name);
    if (fi.compressed && fi.block_w >= 5 && !astc_) die("ASTC texture (format 0x%x) but the GL driver lacks GL_KHR_texture_compression_astc_ldr; a software ASTC decoder is not implemented", t.d.format);
    uint32_t target = gl_target_of(t.d.target);
    if (!target) die("texture target %u (buffer textures) is not implemented", t.d.target);
    // an error left behind by an earlier unchecked call must not be blamed on this texture
    if (GLenum stale = gl_.glGetError()) { static int n = 0; if (n++ < 10) std::fprintf(stderr, "[nvn] warning: GL error 0x%x was pending before creating texture obj %llu\n", stale, (unsigned long long)t.id); }
    GLuint id = 0;
    gl_.glCreateTextures(target, 1, &id);
    int w = std::max(t.d.width, 1), h = std::max(t.d.height, 1), layers = std::max(t.d.layers(), 1);
    int levels = std::max(t.d.levels, 1);
    { int m = std::max({w, h, t.d.target == NVN_TEXTURE_TARGET_3D ? std::max(t.d.depth, 1) : 1}), mx = 1; while (m > 1) { m >>= 1; mx++; } levels = std::min(levels, mx); }   // more levels than the size allows is an error in GL
    switch (t.d.target) {
    case NVN_TEXTURE_TARGET_1D: gl_.glTextureStorage1D(id, levels, fi.gl_internal, w); break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: gl_.glTextureStorage2D(id, levels, fi.gl_internal, w, layers); break;
    case NVN_TEXTURE_TARGET_2D: case NVN_TEXTURE_TARGET_RECTANGLE: case NVN_TEXTURE_TARGET_CUBEMAP:
        gl_.glTextureStorage2D(id, t.d.target == NVN_TEXTURE_TARGET_RECTANGLE ? 1 : levels, fi.gl_internal, w, h); break;
    case NVN_TEXTURE_TARGET_3D: gl_.glTextureStorage3D(id, levels, fi.gl_internal, w, h, t.d.depth); break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: gl_.glTextureStorage3D(id, levels, fi.gl_internal, w, h, layers); break;
    case NVN_TEXTURE_TARGET_2D_MULTISAMPLE: gl_.glTextureStorage2DMultisample(id, t.d.samples, fi.gl_internal, w, h, GL_TRUE); break;
    default: die("texture target %u is not implemented", t.d.target);
    }
    if (t.d.target != NVN_TEXTURE_TARGET_2D_MULTISAMPLE && t.d.target != NVN_TEXTURE_TARGET_RECTANGLE) {
        gl_.glTextureParameteri(id, GL_TEXTURE_BASE_LEVEL, 0);
        gl_.glTextureParameteri(id, GL_TEXTURE_MAX_LEVEL, levels - 1);
    }
    static const uint8_t def[4] = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A};
    if (std::memcmp(t.d.swizzle, def, 4) && fi.is_color()) {
        gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_R, GLint(gl_swz(t.d.swizzle[0]))); gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_G, GLint(gl_swz(t.d.swizzle[1])));
        gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_B, GLint(gl_swz(t.d.swizzle[2]))); gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_A, GLint(gl_swz(t.d.swizzle[3])));
    }
    t.gl = id;
    if (GLenum e = gl_.glGetError()) die("OpenGL error 0x%x creating texture obj %llu: %dx%d depth %d layers %d levels %d format 0x%x (%s) target %u samples %d", e, (unsigned long long)t.id, t.d.width, t.d.height, t.d.depth, layers, t.d.levels, t.d.format, fi.name, t.d.target, t.d.samples);
    return id;
}

void Gpu::host_to_texture(TextureObj& t, const ViewDesc& v, const CopyRegion& r, const uint8_t* src, uint64_t row_stride, uint64_t image_stride) {
    uint32_t id = ensure_texture(t);
    const FormatInfo& fi = format_info(t.d.format);
    int level = (v.set_mask & 1) ? v.level_min : 0;
    uint32_t bw = fi.block_w, bh = fi.block_h;
    uint64_t wb = ceil_div64(uint64_t(r.w), bw), hb = ceil_div64(uint64_t(r.h), bh);
    uint64_t tight_row = wb * fi.bytes;
    if (!row_stride) row_stride = tight_row;
    if (!image_stride) image_stride = row_stride * hb;
    bool arr1d = t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY;
    int slices = std::max(r.d, 1);
    if (nvn_.cfg.log) std::fprintf(stderr, "[nvn]   upload obj %llu tex %ux%u target %u level %d region {%d %d %d %d %d %d}\n", (unsigned long long)t.id, t.d.width, t.d.height, t.d.target, level, r.x, r.y, r.z, r.w, r.h, r.d);
    std::vector<uint8_t> tight(tight_row * hb);
    for (int z = 0; z < slices; z++) {
        const uint8_t* s = src + image_stride * uint64_t(z);
        if (row_stride == tight_row) std::memcpy(tight.data(), s, tight.size());
        else for (uint64_t y = 0; y < hb; y++) std::memcpy(tight.data() + y * tight_row, s + y * row_stride, tight_row);
        int zo = r.z + z;
        switch (t.d.target) {
        case NVN_TEXTURE_TARGET_1D:
            if (fi.compressed) die("compressed 1D texture upload");
            gl_.glTextureSubImage1D(id, level, r.x, r.w, fi.gl_format, fi.gl_type, tight.data()); break;
        case NVN_TEXTURE_TARGET_2D: case NVN_TEXTURE_TARGET_RECTANGLE:
            if (fi.compressed) gl_.glCompressedTextureSubImage2D(id, level, r.x, r.y, r.w, r.h, fi.gl_internal, GLsizei(tight.size()), tight.data());
            else gl_.glTextureSubImage2D(id, level, r.x, r.y, r.w, r.h, fi.gl_format, fi.gl_type, tight.data());
            break;
        case NVN_TEXTURE_TARGET_1D_ARRAY:
            gl_.glTextureSubImage2D(id, level, r.x, zo, r.w, 1, fi.gl_format, fi.gl_type, tight.data()); break;
        default:
            (void)arr1d;
            if (t.d.target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE) die("upload into a multisample texture");
            if (fi.compressed) gl_.glCompressedTextureSubImage3D(id, level, r.x, r.y, zo, r.w, r.h, 1, fi.gl_internal, GLsizei(tight.size()), tight.data());
            else gl_.glTextureSubImage3D(id, level, r.x, r.y, zo, r.w, r.h, 1, fi.gl_format, fi.gl_type, tight.data());
        }
    }
    check_gl("texture upload");
    t.host_authoritative = true; t.uploaded = true;
}

void Gpu::texture_to_host(TextureObj& t, const ViewDesc& v, const CopyRegion& r, uint8_t* dst, uint64_t row_stride, uint64_t image_stride) {
    uint32_t id = ensure_texture(t);
    sync_guest_texture(t);
    const FormatInfo& fi = format_info(t.d.format);
    if (fi.compressed) die("reading back a compressed texture is not implemented");
    int level = (v.set_mask & 1) ? v.level_min : 0;
    uint64_t tight_row = uint64_t(r.w) * fi.bytes;
    if (!row_stride) row_stride = tight_row;
    if (!image_stride) image_stride = row_stride * uint64_t(r.h);
    int slices = std::max(r.d, 1);
    std::vector<uint8_t> tight(tight_row * uint64_t(r.h) * uint64_t(slices));
    int y = r.y, h = r.h, z = r.z, d = slices;
    if (t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY) { y = r.z; h = slices; z = 0; d = 1; }
    else if (t.d.target == NVN_TEXTURE_TARGET_1D) { y = 0; h = 1; z = 0; d = 1; }
    else if (t.d.target == NVN_TEXTURE_TARGET_2D || t.d.target == NVN_TEXTURE_TARGET_RECTANGLE) { z = 0; d = 1; }
    gl_.glGetTextureSubImage(id, level, r.x, y, z, r.w, h, d, fi.gl_format, fi.gl_type, GLsizei(tight.size()), tight.data());
    check_gl("texture readback");
    for (int s = 0; s < slices; s++)
        for (int row = 0; row < r.h; row++)
            std::memcpy(dst + image_stride * uint64_t(s) + row_stride * uint64_t(row), tight.data() + (uint64_t(s) * uint64_t(r.h) + uint64_t(row)) * tight_row, tight_row);
}
void Gpu::read_texels(TextureObj& t, const ViewDesc& v, const CopyRegion& r, uint8_t* dst, uint64_t rs, uint64_t is) { texture_to_host(t, v, r, dst, rs, is); }
void Gpu::write_texels(TextureObj& t, const ViewDesc& v, const CopyRegion& r, const uint8_t* src, uint64_t rs, uint64_t is) { host_to_texture(t, v, r, src, rs, is); }

// Packaged textures: the game hands over block-linear data in a memory pool; de-swizzle it once, on first use.
// Texture storage the game fills itself (it streams block-linear texels into the pool memory a texture lives in, e.g. glyphs of a text atlas drawn on demand):
// signature of the bytes, re-uploaded when it changes. Storage up to 4 MiB is hashed completely once per submitted list; larger storage is sampled (256 blocks of
// 64 bytes spread over it) and hashed completely every 32nd list.
uint64_t Gpu::guest_signature(uint64_t base, uint64_t size, bool full) const {
    uint64_t h[4] = {1469598103934665603ull, 1099511628211ull, 14695981039346656037ull, 0x9E3779B97F4A7C15ull}; bool any = false;
    auto mix = [&](uint64_t off, uint64_t n) {
        const uint8_t* p = mem + base + off;
        uint64_t acc = 0;
        for (uint64_t i = 0; i + 32 <= n; i += 32) {
            uint64_t w[4]; std::memcpy(w, p + i, 32);
            acc |= w[0] | w[1] | w[2] | w[3];
            for (int k = 0; k < 4; k++) h[k] = (h[k] ^ w[k]) * 1099511628211ull;
        }
        any |= acc != 0;
    };
    if (full || size <= 16384) mix(0, size & ~31ull);
    else for (int i = 0; i < 256; i++) mix((size - 64) / 255 * uint64_t(i) & ~31ull, 64);
    uint64_t r = h[0] ^ (h[1] * 31) ^ (h[2] * 131) ^ (h[3] * 1313);
    return any ? (r | 1) : 0;                       // 0 = every hashed byte is zero: nothing loaded yet
}
void Gpu::sync_guest_texture(TextureObj& t) {
    if (nvn_.cfg.log && t.sig_epoch == ~0ull && (t.host_authoritative || !(t.packaged || t.pool))) { t.sig_epoch = 1; std::fprintf(stderr, "[nvn] sampled texture obj %llu %ux%u fmt 0x%x: %s\n", (unsigned long long)t.id, t.d.width, t.d.height, t.d.format, t.host_authoritative ? "GPU-written" : "no pool storage"); }
    if (t.host_authoritative) return;
    uint64_t base = t.packaged ? t.packaged : (t.pool ? t.pool->addr + uint64_t(t.offset) : 0);
    if (!base) return;
    if (t.checked_list == list_epoch_) return;                  // once per submitted list
    t.checked_list = list_epoch_;
    uint64_t sig = guest_signature(base, t.layout.total, t.layout.total <= (4u << 20) || (list_epoch_ & 31) == 0);
    if (nvn_.cfg.log && t.sig_epoch == ~0ull) { t.sig_epoch = 0; std::fprintf(stderr, "[nvn] first sampled use: texture obj %llu %ux%u fmt 0x%x storage 0x%llx size %llu sig %llx\n", (unsigned long long)t.id, t.d.width, t.d.height, t.d.format, (unsigned long long)base, (unsigned long long)t.layout.total, (unsigned long long)sig); }
    if (sig == t.guest_sig) return;
    if (nvn_.cfg.log) std::fprintf(stderr, "[nvn] texture obj %llu %ux%u fmt 0x%x: guest storage 0x%llx %s\n", (unsigned long long)t.id, t.d.width, t.d.height, t.d.format, (unsigned long long)base, sig ? "changed, uploading" : "is zero");
    t.guest_sig = sig;
    if (sig) {
        auto t0 = std::chrono::steady_clock::now();
        upload_guest_texture(t, base);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (nvn_.cfg.log && ms > 20) std::fprintf(stderr, "[nvn] slow guest texture upload: obj %llu %ux%u fmt 0x%x levels %d layers %d, %llu bytes, %.0f ms\n", (unsigned long long)t.id, t.d.width, t.d.height, t.d.format, t.d.levels, t.d.layers(), (unsigned long long)t.layout.total, ms);
    }
}

void Gpu::upload_guest_texture(TextureObj& t, uint64_t base) {
    if (prof_) { prof_->count(Counter::TextureUploads); prof_->count(Counter::TextureBytes, t.layout.total); }
    t.uploaded = true;
    const FormatInfo& fi = format_info(t.d.format);
    int layers = t.d.layers();
    for (size_t li = 0; li < t.layout.levels.size(); li++) {
        const LevelLayout& L = t.layout.levels[li];
        uint32_t wb = uint32_t(ceil_div64(L.w, fi.block_w)), hb = uint32_t(ceil_div64(L.h, fi.block_h));
        std::vector<uint8_t> lin(uint64_t(wb) * fi.bytes * hb * L.d);
        for (int layer = 0; layer < layers; layer++) {
            const uint8_t* src = mem + base + uint64_t(layer) * t.layout.layer_stride + L.offset;
            deswizzle_level(L, fi.bytes, wb, hb, L.d, src, lin.data());
            CopyRegion r{0, 0, 0, int(L.w), int(L.h), 1};
            ViewDesc v; v.set_mask = 1; v.level_min = int(li); v.level_count = 1;
            if (t.d.target == NVN_TEXTURE_TARGET_3D) { r.d = int(L.d); }
            else r.z = layer;
            host_to_texture(t, v, r, lin.data(), 0, 0);
        }
    }
    t.host_authoritative = false;                     // an upload from guest memory does not make the host copy authoritative
    t.uploaded = true;
}

uint32_t Gpu::texture_for_view(TextureObj& t, const ViewDesc& v) {
    ScopedPhase prof(prof_.get(), Phase::Texture);
    uint32_t base = ensure_texture(t);
    sync_guest_texture(t);
    if (!(v.set_mask & 0x3F)) return base;
    const FormatInfo& fi = format_info(t.d.format);
    uint32_t fmt = (v.set_mask & 4) ? v.format : t.d.format;
    uint32_t target = (v.set_mask & 32) ? v.target : t.d.target;
    int lmin = (v.set_mask & 1) ? v.level_min : 0, lcnt = (v.set_mask & 1) ? v.level_count : std::max(t.d.levels, 1) - lmin;
    int amin = (v.set_mask & 2) ? v.layer_min : 0, acnt = (v.set_mask & 2) ? v.layer_count : t.d.layers() - amin;
    bool def_swz = !(v.set_mask & 8) || (v.swizzle[0] == 2 && v.swizzle[1] == 3 && v.swizzle[2] == 4 && v.swizzle[3] == 5);
    const FormatInfo& vf = format_info(fmt);
    if ((v.set_mask & 4) && vf.bytes != fi.bytes) die("texture view format %s is not size-compatible with %s", vf.name, fi.name);
    ViewKey key{t.id, fmt, target, lmin, lcnt, amin, acnt, {v.swizzle[0], v.swizzle[1], v.swizzle[2], v.swizzle[3]}, (v.set_mask & 16) ? v.ds_mode : 9u};
    auto it = st_->views.find(key);
    if (it != st_->views.end()) return it->second;
    uint32_t gt = gl_target_of(target);
    if (!gt) die("texture view target %u not implemented", target);
    if (!(v.set_mask & 0x27) && def_swz && !(v.set_mask & 16)) return base;
    GLuint id = 0;
    gl_.glGenTextures(1, &id);
    uint32_t layers = target_layered(target) ? uint32_t(std::max(acnt, 1)) : 1u;
    gl_.glTextureView(id, gt, base, vf.gl_internal, GLuint(lmin), GLuint(std::max(lcnt, 1)), GLuint(target_layered(target) ? amin : 0), layers);
    if (vf.is_color()) {
        uint8_t sw[4] = {2, 3, 4, 5};
        if (v.set_mask & 8) std::memcpy(sw, v.swizzle, 4); else std::memcpy(sw, t.d.swizzle, 4);
        gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_R, GLint(gl_swz(sw[0]))); gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_G, GLint(gl_swz(sw[1])));
        gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_B, GLint(gl_swz(sw[2]))); gl_.glTextureParameteri(id, GL_TEXTURE_SWIZZLE_A, GLint(gl_swz(sw[3])));
    }
    if (vf.kind == Kind::DepthStencil) gl_.glTextureParameteri(id, GL_DEPTH_STENCIL_TEXTURE_MODE, ((v.set_mask & 16) ? v.ds_mode : t.d.ds_mode) ? GL_STENCIL_INDEX : GL_DEPTH_COMPONENT);
    check_gl("texture view");
    st_->views[key] = id;
    if (prof_) prof_->count(Counter::ViewCreates);
    return id;
}

uint32_t Gpu::sampler_for(const SamplerDesc& d) {
    std::string_view bytes(reinterpret_cast<const char*>(&d), sizeof d);
    auto it = st_->samplers.find(bytes);
    if (it != st_->samplers.end()) return it->second;
    std::string key(bytes);
    GLuint s = 0;
    gl_.glCreateSamplers(1, &s);
    { static const uint32_t mf[6] = {GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR};
      gl_.glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, GLint(mf[d.min_filter < 6 ? d.min_filter : 0])); }
    gl_.glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, d.mag_filter ? GL_LINEAR : GL_NEAREST);
    gl_.glSamplerParameteri(s, GL_TEXTURE_WRAP_S, GLint(gl_wrap(d.wrap[0]))); gl_.glSamplerParameteri(s, GL_TEXTURE_WRAP_T, GLint(gl_wrap(d.wrap[1])));
    gl_.glSamplerParameteri(s, GL_TEXTURE_WRAP_R, GLint(gl_wrap(d.wrap[2])));
    gl_.glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, d.lod_min); gl_.glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, d.lod_max);
    gl_.glSamplerParameterf(s, GL_TEXTURE_LOD_BIAS, d.lod_bias);
    if (d.compare_mode) { gl_.glSamplerParameteri(s, GL_TEXTURE_COMPARE_MODE, GLint(GL_COMPARE_REF_TO_TEXTURE)); gl_.glSamplerParameteri(s, GL_TEXTURE_COMPARE_FUNC, GLint(gl_cmp(d.compare_func))); }
    float bc[4]; std::memcpy(bc, d.border, 16);
    gl_.glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR, bc);
    if (anisotropy_ && d.max_aniso > 1.0f) gl_.glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY, d.max_aniso);
    st_->samplers[key] = s;
    return s;
}

// ---- programs -----------------------------------------------------------------------------------------------------------------------------
uint32_t Gpu::link_program(ProgramObj& p) {
    if (p.gl_program) return p.gl_program;
    ScopedPhase prof(prof_.get(), Phase::Link);
    if (prof_) prof_->count(Counter::ProgramLinks);
    GLuint prog = gl_.glCreateProgram();
    gl_.glProgramParameteri(prog, GL_PROGRAM_SEPARABLE, GL_TRUE);
    std::vector<GLuint> shaders;
    for (const StageGlsl& s : p.glsl) {
        GLuint sh = gl_.glCreateShader(stage_type(s.stage));
        std::string overridden;                                                         // NXRT_NVN_GLSL_OVERRIDE=<dir>: <dir>/<trace hash>.glsl replaces the translation of that stage (debug aid, see docs/NVN.md)
        if (const char* od = std::getenv("NXRT_NVN_GLSL_OVERRIDE")) {
            uint64_t v = 1469598103934665603ull; for (unsigned char ch : s.source) v = (v ^ ch) * 1099511628211ull;
            char fn[700]; std::snprintf(fn, sizeof fn, "%s/%016llx.glsl", od, (unsigned long long)v);
            if (FILE* f = std::fopen(fn, "rb")) { char buf[4096]; size_t n; while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) overridden.append(buf, n); std::fclose(f); std::fprintf(stderr, "[nvn] stage %u: using %s\n", s.stage, fn); }
        }
        const char* src = overridden.empty() ? s.source.c_str() : overridden.c_str();
        gl_.glShaderSource(sh, 1, &src, nullptr);
        gl_.glCompileShader(sh);
        GLint ok = 0; gl_.glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[4096] = {}; gl_.glGetShaderInfoLog(sh, sizeof log - 1, nullptr, log);
            die("GLSL compile error in stage %u of a program:\n%s\n--- source ---\n%s", s.stage, log, s.source.c_str());
        }
        gl_.glAttachShader(prog, sh); shaders.push_back(sh);
    }
    gl_.glLinkProgram(prog);
    GLint ok = 0; gl_.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096] = {}; gl_.glGetProgramInfoLog(prog, sizeof log - 1, nullptr, log); die("GLSL link error:\n%s", log); }
    for (GLuint sh : shaders) gl_.glDeleteShader(sh);
    p.gl_program = prog; p.linked = true;
    return prog;
}

// ---- state application ---------------------------------------------------------------------------------------------------------------------
static VAttr vertex_attr(Gpu* g, uint32_t fmt, const char* what);

void Gpu::apply_framebuffer() {
    State& s = *st_;
    std::vector<uint64_t>& key = s.fb_key; key.clear();
    uint32_t w = 0, h = 0;
    auto add = [&](RT& rt, uint32_t attach) {
        if (!rt.tex) return;
        TextureObj& t = *rt.tex;
        uint32_t id = ensure_texture(t);
        int level = (rt.view.set_mask & 1) ? rt.view.level_min : 0;
        int layer = (rt.view.set_mask & 2) ? rt.view.layer_min : 0;
        bool layered = target_layered(t.d.target);
        key.push_back(attach); key.push_back(id); key.push_back(uint64_t(level)); key.push_back(layered ? uint64_t(layer) + 1 : 0);
        w = std::max<uint32_t>(1, uint32_t(t.d.width >> level)); h = std::max<uint32_t>(1, uint32_t(t.d.height >> level));
    };
    for (int i = 0; i < s.n_color; i++) add(s.color_rt[i], GL_COLOR_ATTACHMENT0 + uint32_t(i));
    add(s.depth_rt, GL_DEPTH_STENCIL_ATTACHMENT);
    s.fbo_w = w; s.fbo_h = h;
    if (key.empty()) { if (s.cur_fbo != 0) gl_.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0); s.cur_fbo = 0; s.fb_prev_key.clear(); return; }
    if (key == s.fb_prev_key && s.cur_fbo) return;                    // the same attachments as the last draw: already bound
    auto it = s.fbos.find(key);
    GLuint fbo = 0;
    if (it != s.fbos.end()) fbo = it->second;
    else {
        gl_.glCreateFramebuffers(1, &fbo);
        auto attach = [&](RT& rt, uint32_t attach_point) {
            TextureObj& t = *rt.tex;
            t.host_authoritative = true;                       // rendered into: guest memory no longer describes it
            int level = (rt.view.set_mask & 1) ? rt.view.level_min : 0;
            int layer = (rt.view.set_mask & 2) ? rt.view.layer_min : 0;
            if (target_layered(t.d.target)) gl_.glNamedFramebufferTextureLayer(fbo, attach_point, t.gl, level, layer);
            else gl_.glNamedFramebufferTexture(fbo, attach_point, t.gl, level);
        };
        std::vector<GLenum> bufs;
        for (int i = 0; i < s.n_color; i++) { if (s.color_rt[i].tex) attach(s.color_rt[i], GL_COLOR_ATTACHMENT0 + uint32_t(i)); bufs.push_back(s.color_rt[i].tex ? GL_COLOR_ATTACHMENT0 + uint32_t(i) : GL_NONE); }
        if (s.depth_rt.tex) {
            const FormatInfo& df = format_info(s.depth_rt.tex->d.format);
            uint32_t ap = df.kind == Kind::Depth ? GL_DEPTH_ATTACHMENT : df.kind == Kind::Stencil ? GL_STENCIL_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT;
            attach(s.depth_rt, ap);
        }
        if (bufs.empty()) { GLenum n = GL_NONE; gl_.glNamedFramebufferDrawBuffers(fbo, 1, &n); }
        else gl_.glNamedFramebufferDrawBuffers(fbo, GLsizei(bufs.size()), bufs.data());
        GLenum stt = gl_.glCheckNamedFramebufferStatus(fbo, GL_DRAW_FRAMEBUFFER);
        if (stt != GL_FRAMEBUFFER_COMPLETE) die("render target combination is not a complete OpenGL framebuffer (status 0x%x)", stt);
        s.fbos[key] = fbo;
        if (prof_) prof_->count(Counter::FboCreates);
    }
    gl_.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    s.cur_fbo = fbo; s.fb_prev_key = key;
}

void Gpu::apply_fixed_state() {
    State& s = *st_;
    const DeviceObj& dev = *nvn_.device;
    // Window coordinates index memory rows exactly as the NVN hardware does: window y = 0 is row 0 in both origin modes.
    uint32_t origin = dev.window_origin == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT ? GL_LOWER_LEFT : GL_UPPER_LEFT;
    uint32_t depth = dev.depth_mode == NVN_DEPTH_MODE_NEAR_IS_ZERO ? GL_ZERO_TO_ONE : GL_NEGATIVE_ONE_TO_ONE;
    // Most draws repeat the state of the previous one: apply it only when one of its inputs changed (or a clear/copy left the GL state different).
    {
        std::vector<uint8_t>& snap = s.fixed_snap; snap.clear();
        auto put = [&](const void* p, size_t n) { snap.insert(snap.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
        const int n_vp = s.vp_set ? std::max(s.vp_count, 1) : 1;
        put(&origin, 4); put(&depth, 4); put(&n_vp, 4); put(&s.vp_set, 1); put(&s.sc_set, 1);
        if (s.vp_set) put(s.vp, sizeof(float) * 4 * size_t(n_vp)); else put(&s.fbo_w, 8);        // the default viewport is the render target (fbo_w, fbo_h)
        put(s.dr, sizeof(float) * 2 * size_t(n_vp));
        if (s.sc_set) put(s.sc, sizeof(int) * 4 * size_t(n_vp));
        put(s.blend, sizeof s.blend); put(&s.color, sizeof s.color); put(&s.cmask, sizeof s.cmask); put(s.blend_color, sizeof s.blend_color);
        put(&s.ds, sizeof s.ds); put(s.stencil_ref, sizeof s.stencil_ref); put(s.stencil_mask, sizeof s.stencil_mask); put(s.stencil_vmask, sizeof s.stencil_vmask);
        put(&s.poly, sizeof s.poly); put(s.poly_offset, sizeof s.poly_offset); put(&s.depth_clamp, 1); put(&s.raster_discard, 1);
        put(&s.line_width, 4); put(&s.point_size, 4); put(&s.prim_restart, 1); put(&s.restart_index, 4);
        put(&s.ms, sizeof s.ms); put(&s.sample_mask, 4);
        if (s.fixed_valid && snap == s.fixed_prev) return;
        s.fixed_prev = snap; s.fixed_valid = true;
    }
    if (origin != s.clip_origin || depth != s.clip_depth) { gl_.glClipControl(origin, depth); s.clip_origin = origin; s.clip_depth = depth; }
    // viewports / scissors (NVN rectangles: origin per window origin mode)
    int nvp = s.vp_set ? std::max(s.vp_count, 1) : 1;
    float vp[16 * 4]; double dr[16 * 2];
    for (int i = 0; i < nvp; i++) {
        float x = s.vp[i][0], y = s.vp[i][1], w = s.vp[i][2], h = s.vp[i][3];
        if (!s.vp_set) { x = 0; y = 0; w = float(s.fbo_w); h = float(s.fbo_h); }
        vp[i * 4] = x; vp[i * 4 + 1] = y; vp[i * 4 + 2] = std::max(w, 0.0f); vp[i * 4 + 3] = std::max(h, 0.0f);
        dr[i * 2] = s.dr[i][0]; dr[i * 2 + 1] = s.dr[i][1];
    }
    gl_.glViewportArrayv(0, nvp, vp); gl_.glDepthRangeArrayv(0, nvp, dr);
    if (s.sc_set) {
        int sc[16 * 4];
        for (int i = 0; i < nvp; i++) {
            int x = s.sc[i][0], y = s.sc[i][1], w = std::max(s.sc[i][2], 0), h = std::max(s.sc[i][3], 0);        // a negative size is an empty rectangle on the hardware, an error in GL
            sc[i * 4] = x; sc[i * 4 + 1] = y; sc[i * 4 + 2] = w; sc[i * 4 + 3] = h;
            gl_.glEnablei(GL_SCISSOR_TEST, GLuint(i));
        }
        gl_.glScissorArrayv(0, nvp, sc);
    } else gl_.glDisable(GL_SCISSOR_TEST);
    // blend / color mask
    bool any_blend = false;
    for (int i = 0; i < 8; i++) {
        const BlendStateData& b = s.blend[i];
        bool on = (s.color.blend_enable >> i) & 1;
        if (on) {
            gl_.glEnablei(GL_BLEND, GLuint(i)); any_blend = true;
            gl_.glBlendEquationSeparatei(GLuint(i), gl_blend_eq(b.eq & 7), gl_blend_eq((b.eq >> 3) & 7));
            gl_.glBlendFuncSeparatei(GLuint(i), gl_blend_func(b.src_rgb), gl_blend_func(b.dst_rgb), gl_blend_func(b.src_a), gl_blend_func(b.dst_a));
        } else gl_.glDisablei(GL_BLEND, GLuint(i));
        uint32_t m = (s.cmask.mask >> (4 * i)) & 0xF;
        gl_.glColorMaski(GLuint(i), m & 1, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1);
    }
    (void)any_blend;
    gl_.glBlendColor(s.blend_color[0], s.blend_color[1], s.blend_color[2], s.blend_color[3]);
    if (s.color.logic_op != NVN_LOGIC_OP_COPY) { gl_.glEnable(GL_COLOR_LOGIC_OP); gl_.glLogicOp(0x1500 + s.color.logic_op); } else gl_.glDisable(GL_COLOR_LOGIC_OP);
    // depth / stencil
    const DepthStencilData& d = s.ds;
    if ((d.flags & 1) && !dbg_.no_depth) { gl_.glEnable(GL_DEPTH_TEST); gl_.glDepthFunc(gl_cmp(d.depth_func)); } else gl_.glDisable(GL_DEPTH_TEST);
    gl_.glDepthMask((d.flags >> 1) & 1);
    if (d.flags & 4) {
        gl_.glEnable(GL_STENCIL_TEST);
        gl_.glStencilFuncSeparate(GL_FRONT, gl_cmp(d.front_a & 15), GLint(s.stencil_ref[0]), s.stencil_vmask[0]);
        gl_.glStencilFuncSeparate(GL_BACK, gl_cmp(d.back_a & 15), GLint(s.stencil_ref[1]), s.stencil_vmask[1]);
        gl_.glStencilOpSeparate(GL_FRONT, gl_stencil_op(d.front_a >> 4), gl_stencil_op(d.front_b & 15), gl_stencil_op(d.front_b >> 4));
        gl_.glStencilOpSeparate(GL_BACK, gl_stencil_op(d.back_a >> 4), gl_stencil_op(d.back_b & 15), gl_stencil_op(d.back_b >> 4));
    } else gl_.glDisable(GL_STENCIL_TEST);
    gl_.glStencilMaskSeparate(GL_FRONT, s.stencil_mask[0]); gl_.glStencilMaskSeparate(GL_BACK, s.stencil_mask[1]);
    // rasterizer
    const PolygonData& p = s.poly;
    if (p.cull == NVN_FACE_NONE || dbg_.no_cull) gl_.glDisable(GL_CULL_FACE);
    else { gl_.glEnable(GL_CULL_FACE); gl_.glCullFace(p.cull == NVN_FACE_FRONT ? GL_FRONT : p.cull == NVN_FACE_BACK ? GL_BACK : GL_FRONT_AND_BACK); }
    // NVN front face taken literally (glClipControl already follows the window origin mode). NOTE (open): on the Iselia classroom frame the full-screen and
    // environment draws are only visible with this mapping, the character models (cel-shaded two-pass) only with the inverted one; see docs/NVN.md, NXRT_NVN_FLIP_FRONT.
    bool ccw = p.front_face == NVN_FRONT_FACE_CCW;
    gl_.glFrontFace(ccw != dbg_.flip_front ? GL_CCW : GL_CW);
    gl_.glPolygonMode(GL_FRONT_AND_BACK, GL_POINT + p.mode);
    auto en = [&](GLenum cap, bool on) { if (on) gl_.glEnable(cap); else gl_.glDisable(cap); };
    en(GL_POLYGON_OFFSET_POINT, p.offset_enables & 1); en(GL_POLYGON_OFFSET_LINE, p.offset_enables & 2); en(GL_POLYGON_OFFSET_FILL, p.offset_enables & 4);
    gl_.glPolygonOffset(s.poly_offset[0], s.poly_offset[1]);
    en(GL_DEPTH_CLAMP, s.depth_clamp); en(GL_RASTERIZER_DISCARD, s.raster_discard);
    gl_.glLineWidth(s.line_width); gl_.glPointSize(s.point_size);
    en(GL_PRIMITIVE_RESTART, s.prim_restart); gl_.glPrimitiveRestartIndex(s.restart_index);
    if (s.ms.flags & 1) gl_.glEnable(GL_MULTISAMPLE); else gl_.glDisable(GL_MULTISAMPLE);
    en(GL_SAMPLE_ALPHA_TO_COVERAGE, (s.ms.flags & 2) && !dbg_.no_a2c);
    if (s.sample_mask != 0xFFFFFFFFu) { gl_.glEnable(GL_SAMPLE_MASK); gl_.glSampleMaski(0, s.sample_mask); } else gl_.glDisable(GL_SAMPLE_MASK);
}

static uint32_t index_size(uint32_t t) { return t == NVN_INDEX_TYPE_UNSIGNED_BYTE ? 1 : t == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4; }

static VAttr vertex_attr(Gpu* g, uint32_t fmt, const char* what);

// Binds a texture and a sampler to a texture unit unless the unit already has them.
void Gpu::bind_unit(uint32_t unit, uint32_t tex, uint32_t sampler) {
    State& s = *st_;
    if (s.sh_tex[unit] != tex) { gl_.glBindTextureUnit(unit, tex); s.sh_tex[unit] = tex; }
    if (s.sh_samp[unit] != sampler) { gl_.glBindSampler(unit, sampler); s.sh_samp[unit] = sampler; }
}

void Gpu::apply_and_prepare_draw(bool indexed) {
    (void)indexed;
    ScopedPhase prof(prof_.get(), Phase::Prepare);
    if (dbg_.no_cache) reset_shadows();                      // NXRT_NVN_NO_STATE_CACHE=1: every draw applies all its state, as before the caches existed
    draw_tex_.clear();
    State& s = *st_;
    apply_framebuffer();
    apply_fixed_state();
    // programs
    bool have_vs = false;
    for (uint32_t st = 0; st < 5; st++) {
        if (s.prog[st]) {
            ProgramObj& p = *s.prog[st];
            uint32_t g = link_program(p);
            bool present = false;
            for (const StageGlsl& sg : p.glsl) present |= sg.stage == st;
            uint32_t want = present ? g : 0;
            if (s.sh_stage[st] != want) { gl_.glUseProgramStages(s.pipeline, stage_bit(st), want); s.sh_stage[st] = want; }
            if (st == 0 && present) have_vs = true;
        } else if (s.sh_stage[st] != 0) { gl_.glUseProgramStages(s.pipeline, stage_bit(st), 0); s.sh_stage[st] = 0; }
    }
    if (!have_vs) die("draw call without a vertex shader bound");
    // vertex input
    uint32_t streams = 0;                                    // bit per vertex stream some enabled attribute reads
    for (int i = 0; i < 16; i++) {
        auto& sh = s.sh_attr[i];
        if (!s.attr_on[i]) { if (!sh.known || sh.enabled) { gl_.glDisableVertexArrayAttrib(s.vao, GLuint(i)); sh.enabled = false; sh.known = true; } continue; }
        const VertexAttribData& a = s.attr[i];
        if (!sh.known || !sh.enabled || sh.fmt != a.format || sh.offset != a.offset || sh.stream != a.stream) {
            VAttr va = vertex_attr(this, a.format, "vertex attribute");
            if (!va.size) die("vertex attribute %d: format 0x%x (%s) cannot be a vertex format", i, a.format, format_info(a.format).name);
            if (va.integer) gl_.glVertexArrayAttribIFormat(s.vao, GLuint(i), va.size, va.type, a.offset);
            else gl_.glVertexArrayAttribFormat(s.vao, GLuint(i), va.size, va.type, va.norm, a.offset);
            gl_.glVertexArrayAttribBinding(s.vao, GLuint(i), a.stream);
            if (!sh.known || !sh.enabled) gl_.glEnableVertexArrayAttrib(s.vao, GLuint(i));
            sh.known = true; sh.enabled = true; sh.fmt = a.format; sh.offset = a.offset; sh.stream = a.stream;
        }
        streams |= 1u << (a.stream & 31);
    }
    for (int sidx = 0; sidx < 16; sidx++) {
        if (!(streams & (1u << sidx))) continue;
        const Range& r = s.vbuf[sidx];
        if (!r.size) die("vertex stream %d is used by an attribute but no vertex buffer is bound to it", sidx);
        uint64_t off = upload_cached(r.addr, r.size);
        auto& sh = s.sh_stream[sidx];
        if (sh.off != off || sh.stride != s.stream[sidx].stride) { gl_.glVertexArrayVertexBuffer(s.vao, GLuint(sidx), s.ring, GLintptr(off), GLsizei(s.stream[sidx].stride)); sh.off = off; sh.stride = s.stream[sidx].stride; }
        if (sh.divisor != s.stream[sidx].divisor) { gl_.glVertexArrayBindingDivisor(s.vao, GLuint(sidx), s.stream[sidx].divisor); sh.divisor = s.stream[sidx].divisor; }
    }
    // uniform buffers
    for (uint32_t st = 0; st < 5; st++) {
        if (!s.prog[st]) continue;
        for (const StageGlsl& sg : s.prog[st]->glsl) {
            if (sg.stage != st) continue;
            for (uint32_t i = 0; i < 16; i++) {
                if (!sg.ubo_vec4[i]) continue;
                uint64_t declared = uint64_t(sg.ubo_vec4[i]) * 16;
                const Range& r = s.ubo[st][i];
                uint64_t n = std::min(declared, r.size);
                uint64_t off = r.size ? upload_cached(r.addr, n, declared) : stream_upload(nullptr, 0, declared);
                auto& sh = s.sh_ubo[st * 16 + i];
                if (sh.off != off || sh.size != declared) { gl_.glBindBufferRange(GL_UNIFORM_BUFFER, st * 16 + i, s.ring, GLintptr(off), GLsizeiptr(declared)); sh.off = off; sh.size = declared; }
            }
        }
    }
    // fixed-function alpha test
    for (uint32_t st = 0; st < 5; st++) {
        if (!s.prog[st]) continue;
        for (const StageGlsl& sg : s.prog[st]->glsl) {
            if (sg.stage != st || !sg.alpha_test) continue;
            if (kDriverUboBinding >= max_ubo_bindings_) die("the driver uniform block needs uniform buffer binding %u, the GL driver offers %u", kDriverUboBinding, max_ubo_bindings_);
            uint32_t blk[8] = {};
            std::memcpy(&blk[0], &s.alpha_ref, 4);
            blk[4] = s.color.alpha_func;
            uint64_t off = stream_upload(reinterpret_cast<const uint8_t*>(blk), sizeof blk);
            auto& sh = s.sh_ubo[kDriverUboBinding];
            if (sh.off != off || sh.size != sizeof blk) { gl_.glBindBufferRange(GL_UNIFORM_BUFFER, kDriverUboBinding, s.ring, GLintptr(off), sizeof blk); sh.off = off; sh.size = sizeof blk; }
        }
    }
    // textures: the shader reads handles from the stage's c[2] table, i.e. whatever BindTexture / BindSeparateTexture / BindSeparateSampler stored
    for (uint32_t st = 0; st < 5; st++) {
        if (!s.prog[st]) continue;
        for (const StageGlsl& sg : s.prog[st]->glsl) {
            if (sg.stage != st) continue;
            for (size_t k = 0; k < sg.textures.size(); k++) {
                uint32_t unit = st * 16 + uint32_t(k);
                const TextureBinding& tb = sg.textures[k];
                if (tb.index >= 128 || (tb.sampler_index != 0xFFFFFFFFu && tb.sampler_index >= 128)) die("texture binding index %u/%u out of range", tb.index, tb.sampler_index);
                uint64_t h = s.tex_handle[st][tb.index] | (tb.sampler_index == 0xFFFFFFFFu ? 0 : s.samp_handle[st][tb.sampler_index]);
                uint32_t tid = uint32_t(h & 0xFFFFF), sid = uint32_t(h >> 20);
                std::shared_ptr<TextureObj> tex; ViewDesc view;
                if (s.tex_pool) { std::lock_guard<std::mutex> lk(s.tex_pool->m); if (tid < s.tex_pool->tex.size()) { tex = s.tex_pool->tex[tid]; view = s.tex_pool->views[tid]; } }
                if (nvn_.cfg.log && !s.logged_binding[st][k & 31]) { s.logged_binding[st][k & 31] = true; std::fprintf(stderr, "[nvn] stage %u sampler %zu: texture binding %u -> handle 0x%llx (texture id %u, sampler id %u): %s, pool %s\n", st, k, tb.index, (unsigned long long)h, tid, sid, tex ? "found" : "NOT FOUND", s.tex_pool ? "set" : "none"); }
                if (!tex) { bind_unit(unit, 0, 0); continue; }
                const uint32_t gl_tex = texture_for_view(*tex, view);
                if (!dbg_.dump_rt.empty() && dbg_.trace && cur_draw_active_ && tex->gl && format_info(tex->d.format).is_color() && dumped_tex_.insert(draw_frame_ << 32 ^ tex->id).second) {
                    std::vector<uint8_t> px(size_t(tex->d.width) * std::max(tex->d.height, 1) * 4);
                    gl_.glGetTextureImage(tex->gl, 0, GL_RGBA, GL_UNSIGNED_BYTE, GLsizei(px.size()), px.data());
                    char name[600]; std::snprintf(name, sizeof name, "%s/f%llu_tex_obj%llu.png", dbg_.dump_rt.c_str(), (unsigned long long)draw_frame_, (unsigned long long)tex->id);
                    write_png(name, tex->d.width, std::max(tex->d.height, 1), px.data());
                    if (std::getenv("NXRT_NVN_DUMP_RT_FLOAT")) {                    // the same texture unclamped, as raw RGBA32F (nx-shader-run reads FILE.rgba32f@WxH)
                        std::vector<float> fp(size_t(tex->d.width) * std::max(tex->d.height, 1) * 4);
                        gl_.glGetTextureImage(tex->gl, 0, GL_RGBA, GL_FLOAT, GLsizei(fp.size() * 4), fp.data());
                        std::snprintf(name, sizeof name, "%s/f%llu_tex_obj%llu.rgba32f", dbg_.dump_rt.c_str(), (unsigned long long)draw_frame_, (unsigned long long)tex->id);
                        if (FILE* ff = std::fopen(name, "wb")) { std::fwrite(fp.data(), 4, fp.size(), ff); std::fclose(ff); }
                    }
                }
                if (dbg_.trace) { char b[160]; std::snprintf(b, sizeof b, "  tex stage %u unit %zu handle 0x%llx obj %llu %ux%u fmt 0x%x levels %d%s view mask 0x%x levels %d+%d layers %d+%d fmt 0x%x swz %d%d%d%d tex-swz %d%d%d%d sampler %s\n", st, k, (unsigned long long)h, (unsigned long long)tex->id, tex->d.width, tex->d.height, tex->d.format, tex->d.levels, tex->host_authoritative ? " (gpu-written)" : "", unsigned(view.set_mask), view.level_min, view.level_count, view.layer_min, view.layer_count, unsigned(view.format), view.swizzle[0], view.swizzle[1], view.swizzle[2], view.swizzle[3], tex->d.swizzle[0], tex->d.swizzle[1], tex->d.swizzle[2], tex->d.swizzle[3], (s.samp_pool && sid < s.samp_pool->samp.size() && s.samp_pool->valid[sid]) ? "set" : "NONE"); draw_tex_ += b; }
                SamplerDesc sd; bool ok = false;
                if (s.samp_pool) { std::lock_guard<std::mutex> lk(s.samp_pool->m); if (sid < s.samp_pool->samp.size() && s.samp_pool->valid[sid]) { sd = s.samp_pool->samp[sid]; ok = true; } }
                bind_unit(unit, gl_tex, ok ? sampler_for(sd) : 0);
                if (dbg_.trace) { char b[260]; std::snprintf(b, sizeof b, "    sampler id %u: %s min 0x%x mag 0x%x wrap %x/%x/%x lod %g..%g bias %g compare %u/%u aniso %g\n", sid, ok ? "set" : "NONE", sd.min_filter, sd.mag_filter, sd.wrap[0], sd.wrap[1], sd.wrap[2], double(sd.lod_min), double(sd.lod_max), double(sd.lod_bias), sd.compare_mode, sd.compare_func, double(sd.max_aniso)); draw_tex_ += b; }
            }
        }
    }
}

static VAttr vertex_attr(Gpu* g, uint32_t fmt, const char* what) {
    const FormatInfo& fi = format_info(fmt);
    (void)g; (void)what;
    if (!fi.supported || fi.compressed || fi.is_depth() || fi.kind == Kind::Stencil) return VAttr{0, 0, false, false};
    VAttr v{fi.components, fi.gl_type, fi.kind == Kind::UNorm || fi.kind == Kind::SNorm, fi.kind == Kind::UInt || fi.kind == Kind::SInt};
    if (fi.gl_format == GL_BGRA) v.size = GL_BGRA;
    return v;
}

void Gpu::draw_arrays(uint32_t mode, int first, int count, int instances, int base_instance) {
    ScopedPhase prof(prof_.get(), Phase::Draw);
    if (prof_) prof_->count(Counter::Draws);
    note_draw({present_seq_, false, mode, 0, count, first, instances, base_instance, 0, st_->prog[0], st_->prog[1]});
    trace_vertex_ = first;
    if (mode == NVN_DRAW_PRIMITIVE_QUADS) {
        std::vector<uint32_t> idx;
        for (int q = 0; q + 3 < count; q += 4) { uint32_t b = uint32_t(first + q); idx.insert(idx.end(), {b, b + 1, b + 2, b, b + 2, b + 3}); }
        uint64_t off = stream_upload(reinterpret_cast<const uint8_t*>(idx.data()), idx.size() * 4);
        gl_.glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, GLsizei(idx.size()), GL_UNSIGNED_INT, reinterpret_cast<const void*>(uintptr_t(off)), instances, 0, GLuint(base_instance));
    } else if (mode > NVN_DRAW_PRIMITIVE_PATCHES || mode == NVN_DRAW_PRIMITIVE_QUAD_STRIP || mode == NVN_DRAW_PRIMITIVE_POLYGON) {
        die("draw primitive %u (quad strip/polygon) is not implemented", mode);
    } else gl_.glDrawArraysInstancedBaseInstance(mode, first, count, instances, GLuint(base_instance));
    st_->draws++;
}
// Waits for everything submitted so far; a host GL queue that does not answer within 10 s is reported with the last draws (a hung GPU or an endless shader)
// instead of blocking the thread (and, through the fences, the guest) forever.
void Gpu::fence(std::shared_ptr<SyncObj> s) {
    if (dbg_.sync_fences) { finish_gl("fence"); s->signal(); return; }              // NXRT_NVN_SYNC_FENCES=1: block the worker on every fence and on every present
    void* sy = gl_.glFenceSync(0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0);
    gl_.glFlush();                                            // the fence only signals once the driver has been handed the work
    fences_.push_back({sy, std::move(s)});
}
void Gpu::poll_fences() {
    while (!fences_.empty()) {
        PendingFence& f = fences_.front();
        GLenum r = gl_.glClientWaitSync(f.gl_sync, 0, 0);
        if (r == 0x911D) die("glClientWaitSync failed while polling a queue fence");
        if (r != 0x911A && r != 0x911C) return;               // not yet
        gl_.glDeleteSync(f.gl_sync);
        f.obj->signal();
        fences_.pop_front();
    }
}
void Gpu::wait_front_fence(std::chrono::nanoseconds max) {
    if (fences_.empty()) return;
    ScopedPhase prof(prof_.get(), Phase::FenceWait);
    GLenum r = gl_.glClientWaitSync(fences_.front().gl_sync, 1 /* GL_SYNC_FLUSH_COMMANDS_BIT */, uint64_t(max.count()));
    if (r == 0x911D) die("glClientWaitSync failed while waiting for a queue fence");
    poll_fences();
}
void Gpu::wait_sync(const std::shared_ptr<SyncObj>& sy) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        { std::unique_lock<std::mutex> lk(sy->m); if (sy->signaled) return; if (fences_.empty()) { sy->cv.wait_for(lk, std::chrono::milliseconds(1), [&] { return sy->signaled; }); if (sy->signaled) return; } }
        if (!fences_.empty()) wait_front_fence(std::chrono::milliseconds(1));
        if (std::chrono::steady_clock::now() > deadline) die("queue waits for a sync that no queue signals (30 s timeout; single GPU worker)");
    }
}

void Gpu::finish_gl(const char* why) {
    ScopedPhase prof(prof_.get(), why[0] == 'p' ? Phase::PresentWait : Phase::FenceWait);
    void* sy = gl_.glFenceSync(0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0);
    for (int waited = 0;; waited++) {
        GLenum r = gl_.glClientWaitSync(sy, 1 /* GL_SYNC_FLUSH_COMMANDS_BIT */, 1000000000ull);
        if (r == 0x911A || r == 0x911C) break;                       // already signaled / condition satisfied
        if (r == 0x911D) die("glClientWaitSync failed while waiting for %s", why);
        if (waited >= 9) { dump_recent(); die("the GL queue did not finish for 10 s while waiting for %s (GPU hang?); see the recent draws above", why); }
    }
    gl_.glDeleteSync(sy);
}

void NXGL_CALL Gpu::gl_debug_cb(unsigned source, unsigned type, unsigned id, unsigned severity, int length, const char* msg, const void* user) {
    if (type != 0x824C /* ERROR */ && type != 0x824E /* UNDEFINED_BEHAVIOR */) return;
    const Gpu* g = static_cast<const Gpu*>(user);
    std::fprintf(stderr, "[nvn] GL debug (source 0x%x type 0x%x id %u severity 0x%x) while executing command op %d, frame %llu: %.*s\n", source, type, id, severity, g->cur_op_, (unsigned long long)g->frames_.load(), length, msg);
#if defined(__linux__)
    void* bt[24]; int n = backtrace(bt, 24); backtrace_symbols_fd(bt, n, 2);
#endif
}

void Gpu::dump_recent() {
    auto hash = [](const std::shared_ptr<ProgramObj>& p, uint32_t stage) -> unsigned long long {
        if (!p) return 0; for (const StageGlsl& sg : p->glsl) if (sg.stage == stage) { uint64_t v = 1469598103934665603ull; for (unsigned char ch : sg.source) v = (v ^ ch) * 1099511628211ull; return v; } return 0; };
    uint64_t n = recent_n_.load();
    std::fprintf(stderr, "[nvn] last %llu draws handed to GL (oldest first):\n", (unsigned long long)std::min<uint64_t>(n, 64));
    for (uint64_t i = n > 64 ? n - 64 : 0; i < n; i++) {
        const DrawRec& r = recent_[i & 63];
        std::fprintf(stderr, "[nvn]   frame %llu %s mode %u count %d %s %d instances %d base_instance %d%s vs %016llx fs %016llx\n", (unsigned long long)r.frame, r.indexed ? "elements" : "arrays", r.mode, r.count,
                     r.indexed ? "base_vertex" : "first", r.first_or_base, r.instances, r.base_instance, r.indexed ? (std::string(" index type ") + std::to_string(r.type) + " at 0x" + [&]{ char b[24]; std::snprintf(b, sizeof b, "%llx", (unsigned long long)r.addr); return std::string(b); }()).c_str() : "",
                     hash(r.vs, 0), hash(r.fs, 1));
    }
}

void Gpu::draw_elements(uint32_t mode, uint32_t type, int count, uint64_t addr, int base_vertex, int instances, int base_instance) {
    ScopedPhase prof(prof_.get(), Phase::Draw);
    if (prof_) prof_->count(Counter::Draws);
    State& s = *st_;
    note_draw({present_seq_, true, mode, type, count, base_vertex, instances, base_instance, addr, s.prog[0], s.prog[1]});
    trace_vertex_ = base_vertex;
    uint32_t isz = index_size(type);
    uint64_t bytes = uint64_t(count) * isz;
    if (dbg_.trace && cur_draw_active_) {
        uint32_t maxv = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu; int restarts = 0; uint32_t hi = 0;
        auto rdi = [&](int i) -> uint32_t { const uint8_t* p = mem + addr + uint64_t(i) * isz; return isz == 1 ? *p : isz == 2 ? uint32_t(*reinterpret_cast<const uint16_t*>(p)) : *reinterpret_cast<const uint32_t*>(p); };
        for (int i = 0; i < count; i++) { uint32_t v = rdi(i); if (v == maxv) restarts++; else hi = std::max(hi, v); }
        std::fprintf(dbg_.trace, "  indices: type %u (%u bytes) count %d at 0x%llx base_vertex %d instances %d; restart enabled %d index 0x%x; max-value indices %d; highest real index %u; first:", type, isz, count, (unsigned long long)addr, base_vertex, instances, int(s.prim_restart), s.restart_index, restarts, hi);
        for (int i = 0; i < std::min(count, 24); i++) std::fprintf(dbg_.trace, " %u", rdi(i));
        std::fprintf(dbg_.trace, "\n");
    }
    if (mode == NVN_DRAW_PRIMITIVE_QUADS) {
        std::vector<uint32_t> idx;
        auto rd = [&](int i) -> uint32_t { const uint8_t* p = mem + addr + uint64_t(i) * isz; return isz == 1 ? *p : isz == 2 ? uint32_t(*reinterpret_cast<const uint16_t*>(p)) : *reinterpret_cast<const uint32_t*>(p); };
        for (int q = 0; q + 3 < count; q += 4) { uint32_t a = rd(q), b = rd(q + 1), c = rd(q + 2), d = rd(q + 3); idx.insert(idx.end(), {a, b, c, a, c, d}); }
        uint64_t off = stream_upload(reinterpret_cast<const uint8_t*>(idx.data()), idx.size() * 4);
        gl_.glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, GLsizei(idx.size()), GL_UNSIGNED_INT, reinterpret_cast<const void*>(uintptr_t(off)), instances, base_vertex, GLuint(base_instance));
    } else if (mode > NVN_DRAW_PRIMITIVE_PATCHES || mode == NVN_DRAW_PRIMITIVE_QUAD_STRIP || mode == NVN_DRAW_PRIMITIVE_POLYGON) {
        die("draw primitive %u (quad strip/polygon) is not implemented", mode);
    } else {
        uint64_t off = upload_cached(addr, bytes);
        uint32_t gt = type == NVN_INDEX_TYPE_UNSIGNED_BYTE ? GL_UNSIGNED_BYTE : type == NVN_INDEX_TYPE_UNSIGNED_SHORT ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
        gl_.glDrawElementsInstancedBaseVertexBaseInstance(mode, count, gt, reinterpret_cast<const void*>(uintptr_t(off)), instances, base_vertex, GLuint(base_instance));
    }
    st_->draws++;
}

void Gpu::clear_color(int index, const uint32_t* bits, int mask, char kind) {
    State& s = *st_;
    apply_framebuffer();
    apply_fixed_state();
    if (index >= s.n_color || !s.color_rt[index].tex) die("clear of color target %d which is not set", index);
    gl_.glColorMaski(GLuint(index), mask & 1, (mask >> 1) & 1, (mask >> 2) & 1, (mask >> 3) & 1);
    gl_.glDisable(GL_RASTERIZER_DISCARD);
    if (kind == 'f') gl_.glClearNamedFramebufferfv(s.cur_fbo, GL_COLOR, index, reinterpret_cast<const GLfloat*>(bits));
    else if (kind == 'i') gl_.glClearNamedFramebufferiv(s.cur_fbo, GL_COLOR, index, reinterpret_cast<const GLint*>(bits));
    else gl_.glClearNamedFramebufferuiv(s.cur_fbo, GL_COLOR, index, bits);
    check_gl("color clear");
}

void Gpu::copy_buffer_to_texture(const Cmd& c) {
    TextureObj& t = static_cast<TextureObj&>(*c.o0);
    CopyRegion r; std::memcpy(&r, c.state, sizeof r);
    host_to_texture(t, c.v0, r, mem + c.a[0], c.a[2], c.a[3]);
}
void Gpu::copy_texture_to_buffer(const Cmd& c) {
    TextureObj& t = static_cast<TextureObj&>(*c.o0);
    CopyRegion r; std::memcpy(&r, c.state, sizeof r);
    texture_to_host(t, c.v0, r, mem + c.a[0], c.a[2], c.a[3]);
}
void Gpu::copy_texture_to_texture(const Cmd& c) {
    TextureObj& src = static_cast<TextureObj&>(*c.o0);
    TextureObj& dst = static_cast<TextureObj&>(*c.o1);
    CopyRegion sr, dr; std::memcpy(&sr, c.state, sizeof sr); std::memcpy(&dr, c.state + 24, 12);
    uint32_t sid = texture_for_view(src, ViewDesc{}), did = ensure_texture(dst);
    int sl = (c.v0.set_mask & 1) ? c.v0.level_min : 0, dl = (c.v1.set_mask & 1) ? c.v1.level_min : 0;
    int sz = sr.z, dz = dr.z, sy = sr.y, dy = dr.y, h = sr.h, d = sr.d;
    uint32_t st = src.d.target;
    if (st == NVN_TEXTURE_TARGET_1D_ARRAY) { sy = sr.z; dy = dr.z; sz = dz = 0; h = std::max(sr.d, 1); d = 1; }
    if (st == NVN_TEXTURE_TARGET_1D) { sy = dy = 0; h = 1; d = 1; }
    if (st == NVN_TEXTURE_TARGET_2D || st == NVN_TEXTURE_TARGET_RECTANGLE) { sz = dz = 0; d = 1; }
    gl_.glCopyImageSubData(sid, gl_target_of(src.d.target), sl, sr.x, sy, sz, did, gl_target_of(dst.d.target), dl, dr.x, dy, dz, sr.w, h, std::max(d, 1));
    dst.host_authoritative = true;
    check_gl("texture copy");
}

// ---- command playback -----------------------------------------------------------------------------------------------------------------------
void Gpu::submit(std::shared_ptr<const CmdList> l) {
    ScopedPhase prof(prof_.get(), Phase::Exec);
    if (prof_) prof_->count(Counter::Lists);
    st_cache_clear();
    run_list(std::move(l));
}

void Gpu::run_list(std::shared_ptr<const CmdList> l) {
    list_epoch_++;
    uint32_t draws = 0, clears = 0, copies = 0;
    poll_trace_trigger();
    if (dbg_.min_draws > 0 && dbg_.frame < 0 && dbg_.after >= 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start_).count() >= dbg_.after) {
        int n = 0;                                      // NXRT_NVN_TRACE_MIN_DRAWS=<n>: trace the first frame, at or after TRACE_AFTER, whose list has at least n draws
        for (const Cmd& c : *l) if (c.op == Op::DrawArrays || c.op == Op::DrawElements) n++;
        if (n >= dbg_.min_draws) dbg_.frame = int(present_seq_);
    }
    for (const Cmd& c : *l) {
        exec(c);
        switch (c.op) {
        case Op::DrawArrays: case Op::DrawElements: case Op::DrawArraysIndirect: case Op::DrawElementsIndirect: draws++; break;
        case Op::ClearColor: case Op::ClearDepthStencil: case Op::ClearTexture: clears++; break;
        case Op::CopyBufferToTexture: case Op::CopyTextureToTexture: copies++; break;
        default: break;
        }
        // Clears and downsamples set GL masks, discard and scissor state of their own: the next draw must apply its state again.
        if (c.op == Op::ClearColor || c.op == Op::ClearDepthStencil || c.op == Op::ClearTexture || c.op == Op::Downsample) st_->fixed_valid = false;
    }
    if (nvn_.cfg.log) std::fprintf(stderr, "[nvn] list: %zu commands, %u draws, %u clears, %u copies\n", l->size(), draws, clears, copies);
}

// --log-nvn: per draw, the number of samples that passed (a draw with 0 wrote nothing) and the render-target size.
bool Gpu::draw_gate() {
    uint64_t fr = present_seq_;
    if (fr != draw_frame_) { draw_frame_ = fr; draw_idx_ = 0; }
    int idx = int(draw_idx_++);
    if (dbg_.after >= 0 && dbg_.frame < 0 && dbg_.min_draws == 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start_).count() >= dbg_.after) dbg_.frame = int(fr) + 1;                 // the next frame, so that it is traced from its first draw
    cur_draw_active_ = dbg_.frame < 0 || uint64_t(dbg_.frame) == fr;
    if (dbg_.after >= 0 && dbg_.frame < 0) cur_draw_active_ = false;
    cur_draw_idx_ = idx;
    if (cur_draw_active_ && ((dbg_.skip >= 0 && idx == dbg_.skip) || (dbg_.only >= 0 && idx != dbg_.only))) return false;
    return true;
}
void Gpu::trace_begin() {
    tracing_ = nvn_.cfg.log || (dbg_.trace && cur_draw_active_);
    if (!tracing_) return;
    if (!trace_query_) gl_.glGenQueries(1, &trace_query_);
    gl_.glBeginQuery(0x8914 /* GL_SAMPLES_PASSED */, trace_query_);
}
void Gpu::trace_end(const char* what, uint32_t mode, int count) {
    if (!tracing_) return;
    gl_.glEndQuery(0x8914);
    GLuint n = 0; gl_.glGetQueryObjectuiv(trace_query_, 0x8866 /* GL_QUERY_RESULT */, &n);
    const State& s = *st_;
    if (dbg_.trace && cur_draw_active_) {
        auto h = [](const std::string& x) { uint64_t v = 1469598103934665603ull; for (unsigned char ch : x) v = (v ^ ch) * 1099511628211ull; return (unsigned long long)v; };
        std::fprintf(dbg_.trace, "frame %llu draw %d %s mode %u count %d samples %u\n", (unsigned long long)draw_frame_, cur_draw_idx_, what, mode, count, n);
        for (int st = 0; st < 5; st++) if (s.prog[st]) for (const StageGlsl& sg : s.prog[st]->glsl) if (sg.stage == uint32_t(st)) std::fprintf(dbg_.trace, "  stage %d shader %016llx%s\n", st, h(sg.source), sg.alpha_test ? " alpha-test" : "");
        for (int st = 0; st < 5; st++) for (int i = 0; i < 16; i++) if (s.ubo[st][i].size) { std::fprintf(dbg_.trace, "  ubo stage %d #%d addr 0x%llx size %llu first floats:", st, i, (unsigned long long)s.ubo[st][i].addr, (unsigned long long)s.ubo[st][i].size);
                for (uint64_t w = 0; w < 72 && w * 4 + 4 <= s.ubo[st][i].size; w++) { float f; std::memcpy(&f, mem + s.ubo[st][i].addr + w * 4, 4); std::fprintf(dbg_.trace, " %g", double(f)); }
                std::fputc('\n', dbg_.trace); }
        std::fputs(draw_tex_.c_str(), dbg_.trace);
        for (int i = 0; i < s.n_color; i++) if (s.color_rt[i].tex) std::fprintf(dbg_.trace, "  rt%d obj %llu %ux%u fmt 0x%x blend %d eq 0x%x src %u/%u dst %u/%u mask %x\n", i, (unsigned long long)s.color_rt[i].tex->id, s.color_rt[i].tex->d.width, s.color_rt[i].tex->d.height, s.color_rt[i].tex->d.format, (s.color.blend_enable >> i) & 1, s.blend[i].eq, s.blend[i].src_rgb, s.blend[i].src_a, s.blend[i].dst_rgb, s.blend[i].dst_a, (s.cmask.mask >> (4 * i)) & 0xF);
        if (s.depth_rt.tex) std::fprintf(dbg_.trace, "  depth rt obj %llu fmt 0x%x\n", (unsigned long long)s.depth_rt.tex->id, s.depth_rt.tex->d.format);
        std::fprintf(dbg_.trace, "  depth flags 0x%x func %u stencil a/b %02x %02x | cull %u front %u polymode %u | a2c %d ms %x | alpha func %u ref %g | viewport %g,%g %gx%g%s\n", s.ds.flags, s.ds.depth_func, s.ds.front_a, s.ds.front_b, s.poly.cull, s.poly.front_face, s.poly.mode, int(s.ms.flags & 2), s.ms.flags, s.color.alpha_func, s.alpha_ref, s.vp[0][0], s.vp[0][1], s.vp[0][2], s.vp[0][3], s.sc_set ? " (scissor)" : "");
        for (int i = 0; i < 16; i++) if (s.attr_on[i]) {
            const VertexAttribData& a = s.attr[i]; const Range& r = s.vbuf[a.stream & 15];
            std::fprintf(dbg_.trace, "  attr %d format 0x%x (%s) offset %u stream %u stride %u divisor %u buffer 0x%llx+%llu first:", i, a.format, format_info(a.format).name, a.offset, a.stream, s.stream[a.stream & 15].stride, s.stream[a.stream & 15].divisor, (unsigned long long)r.addr, (unsigned long long)r.size);
            if (r.size >= uint64_t(a.offset) + 16) for (int b = 0; b < 16; b++) std::fprintf(dbg_.trace, " %02x", mem[r.addr + a.offset + uint64_t(b)]);
            // the same attribute of the draw's first vertex (base vertex / first), which is what the guest's own data looks like; floats when 32-bit float, bytes otherwise
            const uint64_t v0 = uint64_t(s.stream[a.stream & 15].stride) * uint64_t(std::max(trace_vertex_, 0)) + a.offset;
            if (trace_vertex_ > 0 && r.size >= v0 + 16) {
                std::fputs(" | vertex base:", dbg_.trace);
                if (std::strstr(format_info(a.format).name, "32F")) for (int b = 0; b < 4; b++) { float f; std::memcpy(&f, mem + r.addr + v0 + uint64_t(b) * 4, 4); std::fprintf(dbg_.trace, " %g", double(f)); }
                else for (int b = 0; b < 16; b++) std::fprintf(dbg_.trace, " %02x", mem[r.addr + v0 + uint64_t(b)]);
            }
            std::fputc('\n', dbg_.trace);
        }
        std::fflush(dbg_.trace);
        // NXRT_NVN_DUMP_RT=<dir>: the colour target of every traced draw as <dir>/f<frame>_d<draw>_obj<id>.png (GL row order: bottom row first)
        if (!dbg_.dump_rt.empty() && s.n_color > 0 && s.color_rt[0].tex && s.color_rt[0].tex->gl && format_info(s.color_rt[0].tex->d.format).is_color()) {
            const TextureObj& t = *s.color_rt[0].tex;
            std::vector<uint8_t> px(size_t(t.d.width) * t.d.height * 4);
            gl_.glGetTextureImage(t.gl, 0, GL_RGBA, GL_UNSIGNED_BYTE, GLsizei(px.size()), px.data());
            char name[600]; std::snprintf(name, sizeof name, "%s/f%llu_d%03d_obj%llu.png", dbg_.dump_rt.c_str(), (unsigned long long)draw_frame_, cur_draw_idx_, (unsigned long long)t.id);
            write_png(name, t.d.width, t.d.height, px.data());
            if (std::getenv("NXRT_NVN_DUMP_RT_FLOAT")) {
                std::vector<float> fp(size_t(t.d.width) * t.d.height * 4);
                gl_.glGetTextureImage(t.gl, 0, GL_RGBA, GL_FLOAT, GLsizei(fp.size() * 4), fp.data());
                std::snprintf(name, sizeof name, "%s/f%llu_d%03d_obj%llu.rgba32f", dbg_.dump_rt.c_str(), (unsigned long long)draw_frame_, cur_draw_idx_, (unsigned long long)t.id);
                if (FILE* ff = std::fopen(name, "wb")) { std::fwrite(fp.data(), 4, fp.size(), ff); std::fclose(ff); }
            }
        }
    }
    if (!nvn_.cfg.log) return;
    std::fprintf(stderr, "[nvn]   %s mode %u count %d: %u samples passed, rt0 %ux%u fmt 0x%x (obj %llu), blend %d\n", what, mode, count, n,
                 s.color_rt[0].tex ? s.color_rt[0].tex->d.width : 0u, s.color_rt[0].tex ? s.color_rt[0].tex->d.height : 0u, s.color_rt[0].tex ? s.color_rt[0].tex->d.format : 0u,
                 (unsigned long long)(s.color_rt[0].tex ? s.color_rt[0].tex->id : 0), int(s.color.blend_enable));
}

void Gpu::exec(const Cmd& c) {
    State& s = *st_;
    cur_op_ = int(c.op);
    switch (c.op) {
    case Op::Nop: break;
    case Op::BindBlend: { BlendStateData b; std::memcpy(&b, c.state, 8); s.blend[b.target_overlap & 7] = b; break; }
    case Op::BindChannelMask: std::memcpy(&s.cmask, c.state, 4); break;
    case Op::BindColor: std::memcpy(&s.color, c.state, 4); break;
    case Op::BindMultisample: std::memcpy(&s.ms, c.state, sizeof s.ms); break;
    case Op::BindPolygon: std::memcpy(&s.poly, c.state, 4); break;
    case Op::BindDepthStencil: std::memcpy(&s.ds, c.state, 8); break;
    case Op::BindVertexAttrib: { int i = int(c.u); if (i < 16) { std::memcpy(&s.attr[i], c.state, 4); s.attr_on[i] = s.attr[i].format != 0; } break; }
    case Op::BindVertexStream: { int i = int(c.u); if (i < 16) std::memcpy(&s.stream[i], c.state, 8); break; }
    case Op::BindProgram: { auto p = std::static_pointer_cast<ProgramObj>(c.o0); for (uint32_t st = 0; st < 5; st++) if (c.u & (1u << st)) s.prog[st] = p; break; }
    case Op::BindVertexBuffers: for (size_t i = 0; i < c.v.size() / 2; i++) { uint32_t idx = uint32_t(c.a[0] + i); if (idx < 16) s.vbuf[idx] = {c.v[2 * i], c.v[2 * i + 1]}; } break;
    case Op::BindUniformBuffers: for (size_t i = 0; i < c.v.size() / 2; i++) { uint32_t idx = uint32_t(c.a[0] + i); if (idx < 16 && c.u < 6) s.ubo[c.u][idx] = {c.v[2 * i], c.v[2 * i + 1]}; } break;
    case Op::BindStorageBuffers: die("storage buffers (shader storage blocks) are not implemented");
    case Op::BindTextures:
        for (size_t i = 0; i < c.v.size(); i++) {
            uint32_t idx = uint32_t(c.a[0] + i);
            if (idx >= 128 || c.u >= 6) die("texture binding %u of stage %u out of range", idx, c.u);
            if (nvn_.cfg.log && c.v[i] && bind_logs_++ < 60) std::fprintf(stderr, "[nvn] BindTexture stage %u index %u handle 0x%llx%s\n", c.u, idx, (unsigned long long)c.v[i], c.a[1] ? " (separate)" : "");
            s.tex_handle[c.u][idx] = c.v[i];
            if (!c.a[1]) s.samp_handle[c.u][idx] = 0;              // a combined handle carries its sampler; a separate texture keeps the bound sampler
        }
        break;
    case Op::BindSamplers:
        for (size_t i = 0; i < c.v.size(); i++) {
            uint32_t idx = uint32_t(c.a[0] + i);
            if (idx >= 128 || c.u >= 6) die("sampler binding %u of stage %u out of range", idx, c.u);
            s.samp_handle[c.u][idx] = c.v[i];
        }
        break;
    case Op::SetPrimitiveRestart: s.prim_restart = c.u; s.restart_index = uint32_t(c.a[0]); break;
    case Op::SetViewports: {
        for (size_t i = 0; i * 4 + 3 < c.v.size(); i++) { uint32_t idx = uint32_t(c.a[0] + i); if (idx >= 16) break; for (int k = 0; k < 4; k++) { uint32_t b = uint32_t(c.v[i * 4 + k]); std::memcpy(&s.vp[idx][k], &b, 4); } s.vp_count = std::max<int>(s.vp_count, int(idx) + 1); }
        s.vp_set = true; break; }
    case Op::SetScissors: {
        for (size_t i = 0; i * 4 + 3 < c.v.size(); i++) { uint32_t idx = uint32_t(c.a[0] + i); if (idx >= 16) break; for (int k = 0; k < 4; k++) s.sc[idx][k] = int32_t(uint32_t(c.v[i * 4 + k])); s.vp_count = std::max<int>(s.vp_count, int(idx) + 1); }
        s.sc_set = true; break; }
    case Op::SetDepthRanges: for (size_t i = 0; i * 2 + 1 < c.v.size(); i++) { uint32_t idx = uint32_t(c.a[0] + i); if (idx >= 16) break; for (int k = 0; k < 2; k++) { uint32_t b = uint32_t(c.v[i * 2 + k]); std::memcpy(&s.dr[idx][k], &b, 4); } } break;
    case Op::SetDepthBounds: s.depth_bounds[0] = float(c.u); s.depth_bounds[1] = c.f(0); s.depth_bounds[2] = c.f(1); break;
    case Op::SetStencilValueMask: for (int f = 0; f < 2; f++) if (c.u & (1u << f)) s.stencil_vmask[f] = uint32_t(c.a[0]); break;
    case Op::SetStencilMask: for (int f = 0; f < 2; f++) if (c.u & (1u << f)) s.stencil_mask[f] = uint32_t(c.a[0]); break;
    case Op::SetStencilRef: for (int f = 0; f < 2; f++) if (c.u & (1u << f)) s.stencil_ref[f] = uint32_t(c.a[0]); break;
    case Op::SetBlendColor: for (int i = 0; i < 4; i++) s.blend_color[i] = c.f(i); break;
    case Op::SetPointSize: s.point_size = c.f(0); break;
    case Op::SetLineWidth: s.line_width = c.f(0); break;
    case Op::SetPolygonOffsetClamp: s.poly_offset[0] = c.f(0); s.poly_offset[1] = c.f(1); s.poly_offset[2] = c.f(2); break;
    case Op::SetAlphaRef: s.alpha_ref = c.f(0); break;
    case Op::SetSampleMask: s.sample_mask = uint32_t(c.a[0]); break;
    case Op::SetRasterizerDiscard: s.raster_discard = c.u; break;
    case Op::SetDepthClamp: s.depth_clamp = c.u; break;
    case Op::SetRenderEnable: s.render_enable = c.u; break;
    case Op::SetRenderTargets: {
        s.n_color = int(c.u);
        auto rts = std::static_pointer_cast<RtSet>(c.o0); auto* objs = &rts->v;
        for (int i = 0; i < 8; i++) s.color_rt[i] = {};
        for (int i = 0; i < s.n_color && size_t(i) < objs->size(); i++) s.color_rt[i] = {(*objs)[size_t(i)].first, (*objs)[size_t(i)].second};
        s.depth_rt = c.o1 ? RT{std::static_pointer_cast<TextureObj>(c.o1), c.v0} : RT{};
        break; }
    case Op::SetTexturePool: s.tex_pool = std::static_pointer_cast<TexPool>(c.o0); break;
    case Op::SetSamplerPool: s.samp_pool = std::static_pointer_cast<SamplerPoolObj>(c.o0); break;
    case Op::SetShaderScratch: break;
    case Op::DrawArrays:
        if (!s.render_enable) break;
        if (!draw_gate()) break;
        apply_and_prepare_draw(false);
        trace_begin();
        draw_arrays(c.u, int(c.a[0]), int(c.a[1]), int(c.a[3]), int(c.a[2]));
        trace_end("DrawArrays", c.u, int(c.a[1]));
        check_gl("draw"); break;
    case Op::DrawElements:
        if (!s.render_enable) break;
        if (!draw_gate()) break;
        apply_and_prepare_draw(true);
        trace_begin();
        draw_elements(c.u, uint32_t(c.a[4]), int(c.a[0]), c.a[1], int(c.a[2]), int(c.a[3] >> 32), int(uint32_t(c.a[3])));
        trace_end("DrawElements", c.u, int(c.a[0]));
        check_gl("indexed draw"); break;
    case Op::DrawArraysIndirect: {
        if (!s.render_enable) break;
        struct D { uint32_t count, inst, first, base; } d; std::memcpy(&d, mem + c.a[0], sizeof d);
        apply_and_prepare_draw(false);
        draw_arrays(c.u, int(d.first), int(d.count), int(d.inst), int(d.base)); check_gl("indirect draw"); break; }
    case Op::DrawElementsIndirect: {
        if (!s.render_enable) break;
        struct D { uint32_t count, inst, first, base_vertex, base_inst; } d; std::memcpy(&d, mem + c.a[0], sizeof d);
        apply_and_prepare_draw(true);
        uint32_t type = uint32_t(c.a[2]);
        draw_elements(c.u, type, int(d.count), c.a[1] + uint64_t(d.first) * index_size(type), int(d.base_vertex), int(d.inst), int(d.base_inst)); check_gl("indirect draw"); break; }
    case Op::ClearColor: { uint32_t bits[4]; std::memcpy(bits, c.state, 16); clear_color(int(c.a[0]), bits, int(c.u), char(c.a[1])); break; }
    case Op::ClearDepthStencil: {
        apply_framebuffer(); apply_fixed_state();
        if (!s.depth_rt.tex) {   // no depth buffer bound: the hardware has nothing to clear (the title 1.3.1 clears before a pass without one)
            static bool warned = false;
            if (!warned) { warned = true; std::fprintf(stderr, "[nvn] depth/stencil clear without a depth/stencil target ignored\n"); }
            break;
        }
        const FormatInfo& df = format_info(s.depth_rt.tex->d.format);
        float depth = c.f(0); int stencil = int(c.a[2]);
        gl_.glDepthMask(c.a[1] != 0); gl_.glStencilMaskSeparate(GL_FRONT_AND_BACK, uint32_t(c.a[3]));
        if (df.kind == Kind::DepthStencil && c.a[1] && c.a[3]) gl_.glClearNamedFramebufferfi(s.cur_fbo, GL_DEPTH_STENCIL, 0, depth, stencil);
        else {
            if (df.is_depth() && c.a[1]) gl_.glClearNamedFramebufferfv(s.cur_fbo, GL_DEPTH, 0, &depth);
            if ((df.kind == Kind::Stencil || df.kind == Kind::DepthStencil) && c.a[3]) gl_.glClearNamedFramebufferiv(s.cur_fbo, GL_STENCIL, 0, &stencil);
        }
        check_gl("depth clear"); break; }
    case Op::ClearTexture: {
        TextureObj& t = static_cast<TextureObj&>(*c.o0);
        CopyRegion r; std::memcpy(&r, c.state, sizeof r);
        uint32_t id = ensure_texture(t);
        const FormatInfo& fi = format_info(t.d.format);
        int level = (c.v0.set_mask & 1) ? c.v0.level_min : 0;
        uint32_t bits[4]; std::memcpy(bits, c.state + 0, 0);
        const uint32_t* col = reinterpret_cast<const uint32_t*>(c.v.data());
        uint32_t fmt = fi.kind == Kind::UInt || fi.kind == Kind::SInt ? GL_RGBA_INTEGER : GL_RGBA;
        uint32_t type = c.a[1] == 'f' ? GL_FLOAT : c.a[1] == 'i' ? GL_INT : GL_UNSIGNED_INT;
        int y = r.y, h = r.h, z = r.z, d = std::max(r.d, 1);
        if (t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY) { y = r.z; h = d; z = 0; d = 1; }
        else if (t.d.target == NVN_TEXTURE_TARGET_1D) { y = 0; h = 1; z = 0; d = 1; }
        else if (t.d.target == NVN_TEXTURE_TARGET_2D || t.d.target == NVN_TEXTURE_TARGET_RECTANGLE) { z = 0; d = 1; }
        gl_.glClearTexSubImage(id, level, r.x, y, z, r.w, h, d, fmt, type, col);
        t.host_authoritative = true; check_gl("texture clear"); break; }
    case Op::CopyBufferToTexture: copy_buffer_to_texture(c); break;
    case Op::CopyTextureToBuffer: copy_texture_to_buffer(c); st_->upload_cache.clear(); break;
    case Op::CopyTextureToTexture: copy_texture_to_texture(c); break;
    case Op::CopyBufferToBuffer: std::memmove(mem + c.a[1], mem + c.a[0], c.a[2]); break;       // guest memory the cached uploads were read from changed
    case Op::ClearBuffer: { uint32_t* p = reinterpret_cast<uint32_t*>(mem + c.a[0]); for (uint64_t i = 0; i < c.a[1] / 4; i++) p[i] = uint32_t(c.a[2]); break; }
    case Op::UpdateUniformBuffer: std::memcpy(mem + c.a[0] + c.a[1], c.v.data(), c.a[2]); st_->upload_cache.clear(); break;
    case Op::Downsample: {
        TextureObj& src = static_cast<TextureObj&>(*c.o0); TextureObj& dst = static_cast<TextureObj&>(*c.o1);
        GLuint fb[2]; gl_.glCreateFramebuffers(2, fb);
        const FormatInfo& fi = format_info(src.d.format);
        uint32_t att = fi.is_depth() ? (fi.kind == Kind::Depth ? GL_DEPTH_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT) : GL_COLOR_ATTACHMENT0;
        gl_.glNamedFramebufferTexture(fb[0], att, ensure_texture(src), 0); gl_.glNamedFramebufferTexture(fb[1], att, ensure_texture(dst), 0);
        uint32_t mask = fi.is_depth() ? (uint32_t(GL_DEPTH_BUFFER_BIT) | (fi.kind == Kind::DepthStencil ? uint32_t(GL_STENCIL_BUFFER_BIT) : 0u)) : uint32_t(GL_COLOR_BUFFER_BIT);
        gl_.glDisable(GL_SCISSOR_TEST);
        gl_.glBlitNamedFramebuffer(fb[0], fb[1], 0, 0, src.d.width, src.d.height, 0, 0, dst.d.width, dst.d.height, mask, GL_NEAREST);
        gl_.glDeleteFramebuffers(2, fb); dst.host_authoritative = true; check_gl("downsample"); break; }
    case Op::Barrier: gl_.glMemoryBarrier(GL_ALL_BARRIER_BITS); break;
    case Op::FenceSync: fence(std::static_pointer_cast<SyncObj>(c.o0)); break;
    case Op::WaitSync: wait_sync(std::static_pointer_cast<SyncObj>(c.o0)); break;
    case Op::SignalEvent: {
        auto ev = std::static_pointer_cast<EventObj>(c.o0);
        uint32_t* p = reinterpret_cast<uint32_t*>(mem + ev->va());
        if (c.u == NVN_EVENT_SIGNAL_MODE_ADD) *p += uint32_t(c.a[0]); else *p = uint32_t(c.a[0]);
        break; }
    case Op::WaitEvent: {
        auto ev = std::static_pointer_cast<EventObj>(c.o0);
        volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(mem + ev->va());
        auto t = std::chrono::steady_clock::now();
        for (;;) {
            uint32_t v = *p, want = uint32_t(c.a[0]);
            if (c.u == NVN_EVENT_WAIT_MODE_EQUAL ? v == want : int32_t(v - want) >= 0) break;
            if (std::chrono::steady_clock::now() - t > std::chrono::seconds(30)) die("WaitEvent never satisfied (value 0x%x, wanted 0x%x)", v, want);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        break; }
    case Op::CallCommands:
        for (uint64_t h : c.v) {
            std::shared_ptr<const CmdList> l;
            { std::lock_guard<std::mutex> lk(nvn_.hm); auto it = nvn_.lists.find(h); if (it != nvn_.lists.end()) l = it->second; }
            if (!l) die("CallCommands/SubmitCommands of unknown command handle 0x%llx", (unsigned long long)h);
            run_list(l);
        }
        break;
    case Op::ReportValue: {
        uint64_t* p = reinterpret_cast<uint64_t*>(mem + c.a[1]);
        p[0] = c.a[0]; p[1] = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0_).count());
        break; }
    case Op::DrawTexture: die("nvnCommandBufferDrawTexture is not implemented");
    }
}

// ---- presentation ---------------------------------------------------------------------------------------------------------------------------
void Gpu::present(std::shared_ptr<WindowObj> w, int index, int interval) {
    TextureObj& t = *w->tex.at(size_t(index));
    uint32_t id = ensure_texture(t);
    const FormatInfo& fi = format_info(t.d.format);
    if (!(fi.kind == Kind::UNorm) || fi.compressed || fi.bytes < 4) die("presented texture has format %s; only 8-bit RGBA/BGRA window textures are supported", fi.name);
    // The GPU may run behind the worker by up to two frames; the readback below waits for this frame itself.
    if (dbg_.sync_fences) finish_gl("present");
    else {
        frame_fences_.push_back(gl_.glFenceSync(0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0));
        gl_.glFlush();
        ScopedPhase pw(prof_.get(), Phase::PresentWait);
        while (frame_fences_.size() > 2) {
            void* old = frame_fences_.front(); frame_fences_.pop_front();
            for (int waited = 0;; waited++) {
                GLenum r = gl_.glClientWaitSync(old, 1 /* GL_SYNC_FLUSH_COMMANDS_BIT */, 1000000000ull);
                if (r == 0x911A || r == 0x911C) break;
                if (r == 0x911D) die("glClientWaitSync failed while waiting for an earlier frame");
                if (waited >= 9) { dump_recent(); die("the GL queue did not finish a frame for 10 s (GPU hang?); see the recent draws above"); }
            }
            gl_.glDeleteSync(old);
        }
    }
    // Without a presenter that wants this frame (headless, or --no-present between screenshots) the pixels are never read back.
    const bool wanted = nvn_.cfg.presenter && nvn_.cfg.presenter->wants(present_seq_);
    std::vector<uint8_t> px(wanted ? uint64_t(t.d.width) * uint64_t(t.d.height) * 4 : 0);
    std::optional<ScopedPhase> readback;
    if (wanted) readback.emplace(prof_.get(), Phase::Readback);
    if (wanted) {
        gl_.glGetTextureImage(id, 0, GL_RGBA, GL_UNSIGNED_BYTE, GLsizei(px.size()), px.data());
        check_gl("present readback");
        // The display ignores alpha (a Switch window texture is effectively RGBX), but the game leaves whatever its last blend wrote there;
        // a presenter or PNG viewer that honours it shows those pixels as transparent. Present every frame opaque.
        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    }
    // Window y = 0 is memory row 0. With an upper-left origin that is the top of the picture; with the (default) lower-left origin
    // row 0 is the bottom, so the rows are reversed for display (see docs/NVN.md).
    if (wanted && nvn_.device && nvn_.device->window_origin == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT) {
        size_t row = size_t(t.d.width) * 4;
        std::vector<uint8_t> tmp(row);
        for (size_t a = 0, b = size_t(t.d.height) - 1; a < b; a++, b--) { std::memcpy(tmp.data(), &px[a * row], row); std::memcpy(&px[a * row], &px[b * row], row); std::memcpy(&px[b * row], tmp.data(), row); }
    }
    readback.reset();
    // The frame now waits for its turn on the display thread; the worker goes on with the next command list.
    stat_views_ = st_->views.size(); stat_fbos_ = st_->fbos.size(); stat_samplers_ = st_->samplers.size();
    ShownFrame sf; sf.w = w; sf.px = std::move(px); sf.width = uint32_t(t.d.width); sf.height = uint32_t(t.d.height); sf.seq = present_seq_++; sf.interval = interval; sf.wanted = wanted;
    { std::lock_guard<std::mutex> lk(dm_); dq_.push_back(std::move(sf)); }
    dcv_.notify_one();
    if (prof_ && prof_->frame_done(present_seq_ - 1)) std::fputs(prof_->report().c_str(), stderr);
}

void Gpu::display_loop() {
    for (;;) {
        ShownFrame f;
        {
            std::unique_lock<std::mutex> lk(dm_);
            dcv_.wait(lk, [&] { return dstop_ || !dq_.empty(); });
            if (dq_.empty()) return;
            f = std::move(dq_.front()); dq_.pop_front(); d_busy_ = true;
        }
        // pace to the present interval (60 Hz display); interval 0 presents immediately
        {
            auto t0 = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point at;
            { std::lock_guard<std::mutex> lk(dm_); at = pacer_.show_at(t0, f.interval, std::chrono::nanoseconds(int64_t(16667000.0 / nvn_.cfg.time_scale))); }
            if (at > t0) std::this_thread::sleep_until(at);
            if (prof_) prof_->add_pace(std::chrono::steady_clock::now() - t0);
        }
        if (f.wanted) { Frame fr{f.width, f.height, f.px.data(), f.seq}; nvn_.cfg.presenter->present(fr); }
        const uint64_t shown = frames_.fetch_add(1);
        if (prof_) prof_->shown();
        if (nvn_.cfg.on_frame) nvn_.cfg.on_frame(shown);
        if (dbg_.stats) {                                                    // NXRT_NVN_STATS=1: one line every 30 s
            auto tnow = std::chrono::steady_clock::now();
            if (tnow - stats_t_ >= std::chrono::seconds(30)) {
                double secs = std::chrono::duration<double>(tnow - stats_t_).count();
                size_t nlists; { std::lock_guard<std::mutex> lk(nvn_.hm); nlists = nvn_.lists.size(); }
                std::fprintf(stderr, "[nvn] stats: frame %llu, %.1f fps over the last %.0f s, rss %llu MiB, list handles %zu, GL textures retired so far %llu, live views %zu, framebuffers %zu, samplers %zu\n", (unsigned long long)frames_.load(),
                             double(frames_.load() - stats_frames_) / secs, secs, (unsigned long long)(host_resident_bytes() >> 20), nlists, (unsigned long long)retired_total_.load(), stat_views_.load(), stat_fbos_.load(), stat_samplers_.load());
                std::fprintf(stderr, "[nvn] stats: %s\n", nvn_.describe_objects().c_str());
                stats_t_ = tnow; stats_frames_ = frames_.load();
            }
        }
        { std::lock_guard<std::mutex> lk(f.w->m); f.w->in_flight--; }
        f.w->cv.notify_all();
        { std::lock_guard<std::mutex> lk(dm_); d_busy_ = false; }
        dcv_idle_.notify_all();
    }
}

} // namespace nxrt::nvn
