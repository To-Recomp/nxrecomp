// The GPU: a worker thread that owns the OpenGL context and plays back submitted command lists.
#pragma once
#include <chrono>
#include <cstdio>
#include <string>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <set>
#include <thread>
#include "gl_api.hpp"
#include "gl_context.hpp"
#include "nvn_state.hpp"
#include "profile.hpp"

namespace nxrt::nvn {

class Gpu {
public:
    explicit Gpu(Nvn& n);
    ~Gpu();
    bool start(std::string& err);                 // creates the context on the worker thread, and starts the display thread
    void post(std::function<void()> f);           // runs after everything posted before
    void finish();                                // blocks until the worker has run everything posted so far and the display thread has shown every queued frame
    void run_list(std::shared_ptr<const CmdList> l);          // GPU thread: execute a recorded list
    void present(std::shared_ptr<WindowObj> w, int index, int interval);   // GPU thread
    // GPU thread only
    void read_texels(TextureObj& t, const ViewDesc& v, const CopyRegion& r, uint8_t* dst, uint64_t row_stride, uint64_t image_stride);
    void write_texels(TextureObj& t, const ViewDesc& v, const CopyRegion& r, const uint8_t* src, uint64_t row_stride, uint64_t image_stride);
    static void retire_texture(uint32_t gl);      // any thread: delete a GL texture on the worker later
    static void retire_program(uint32_t gl);
    const gl::Api& api() const { return gl_; }
    uint64_t frames_presented() const { return frames_; }
    uint8_t* mem;
    void fence(std::shared_ptr<SyncObj> s);                 // GPU thread: signal `s` when everything issued to GL so far has completed (does not block the worker)
    void wait_sync(const std::shared_ptr<SyncObj>& s);       // GPU thread: block until `s` is signaled (keeps polling GL fences, which it may be waiting for)
    void submit(std::shared_ptr<const CmdList> l);   // GPU thread: one nvnQueueSubmitCommands (fresh upload cache, then run_list)
    Profiler* profiler() { return prof_.get(); }     // null unless --profile

private:
    struct Range { uint64_t addr = 0, size = 0; };
    struct RT { std::shared_ptr<TextureObj> tex; ViewDesc view; };
    struct State;
    struct FboKey;
    void loop();
    void exec(const Cmd& c);
    void trace_begin();
    void trace_end(const char* what, uint32_t mode, int count);
    uint32_t trace_query_ = 0;
    struct Dbg { int after = -1, frame = -1, skip = -1, only = -1, min_draws = 0; bool no_a2c = false, stats = false, no_cull = false, no_depth = false, flip_front = false, no_cache = false, sync_fences = false; FILE* trace = nullptr; std::string dump_rt, trigger; } dbg_;
    std::chrono::steady_clock::time_point stats_t_ = std::chrono::steady_clock::now(); uint64_t stats_frames_ = 0; static inline std::atomic<uint64_t> retired_total_{0};
    uint64_t draw_frame_ = ~0ull; uint32_t draw_idx_ = 0; int cur_draw_idx_ = 0, trace_vertex_ = 0; bool trace_armed_ = false; bool cur_draw_active_ = false, tracing_ = false;
    std::string draw_tex_;
    std::set<uint64_t> dumped_tex_;                // NXRT_NVN_DUMP_RT: textures already written for the traced frame
    std::chrono::steady_clock::time_point t_start_;
    void poll_trace_trigger();                       // NXRT_NVN_TRACE_FILE: a file appearing starts the trace like TRACE_AFTER reached
    bool draw_gate();
    uint32_t bind_logs_ = 0;
    void apply_and_prepare_draw(bool indexed);
    void apply_fixed_state();
    void bind_unit(uint32_t unit, uint32_t tex, uint32_t sampler);
    void reset_shadows();
    void apply_framebuffer();
    uint32_t ensure_texture(TextureObj& t);
    uint32_t texture_for_view(TextureObj& t, const ViewDesc& v);
    uint32_t sampler_for(const SamplerDesc& d);
    uint32_t link_program(ProgramObj& p);
    uint64_t stream_upload(const uint8_t* src, uint64_t size, uint64_t pad_to = 0);
    uint64_t upload_cached(uint64_t addr, uint64_t size, uint64_t pad_to = 0);
    void upload_guest_texture(TextureObj& t, uint64_t base);
    void sync_guest_texture(TextureObj& t);
    uint64_t guest_signature(uint64_t base, uint64_t size, bool full) const;
    uint64_t list_epoch_ = 0;
    // The last draws handed to GL, printed when the host GL queue stops answering (a render thread waiting for a fence that never signals).
    struct DrawRec { uint64_t frame = 0; bool indexed = false; uint32_t mode = 0, type = 0; int count = 0, first_or_base = 0, instances = 0, base_instance = 0; uint64_t addr = 0; std::shared_ptr<ProgramObj> vs, fs; };
    DrawRec recent_[64]; std::atomic<uint64_t> recent_n_{0};
    void note_draw(const DrawRec& r) { recent_[recent_n_.load() & 63] = r; recent_n_++; }
public:
    void dump_recent();
    int cur_op_ = -1;
    static void NXGL_CALL gl_debug_cb(unsigned source, unsigned type, unsigned id, unsigned severity, int length, const char* msg, const void* user);
    void finish_gl(const char* why);
private:
    struct PendingFence { void* gl_sync; std::shared_ptr<SyncObj> obj; };
    std::deque<PendingFence> fences_;                        // GPU thread: fences issued by fence(), in order
    std::deque<void*> frame_fences_;                         // GPU thread: one GL fence per presented frame, to bound how far the GPU may lag
    void poll_fences();                                      // signals the completed fences at the front (non-blocking)
    void wait_front_fence(std::chrono::nanoseconds max);     // blocks in GL up to `max` for the oldest pending fence, then polls

    void draw_arrays(uint32_t mode, int first, int count, int instances, int base_instance);
    void draw_elements(uint32_t mode, uint32_t type, int count, uint64_t addr, int base_vertex, int instances, int base_instance);
    void clear_color(int index, const uint32_t* bits, int mask, char kind);
    void copy_buffer_to_texture(const Cmd& c);
    void copy_texture_to_buffer(const Cmd& c);
    void copy_texture_to_texture(const Cmd& c);
    void host_to_texture(TextureObj& t, const ViewDesc& v, const CopyRegion& r, const uint8_t* src, uint64_t row_stride, uint64_t image_stride);
    void texture_to_host(TextureObj& t, const ViewDesc& v, const CopyRegion& r, uint8_t* dst, uint64_t row_stride, uint64_t image_stride);
    void st_cache_clear();
    void check_gl(const char* what);
    [[noreturn]] void die(const char* fmt, ...) NVN_PRINTF(2, 3);

    Nvn& nvn_;
    std::unique_ptr<gl::Context> ctx_;
    gl::Api gl_;
    std::thread th_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_ = false;
    std::promise<std::string> started_;
    std::atomic<uint64_t> frames_{0};                        // frames shown so far (display thread)
    std::atomic<size_t> stat_views_{0}, stat_fbos_{0}, stat_samplers_{0};      // sizes of the GPU thread's caches for the stats line of the display thread
    uint64_t present_seq_ = 0;                               // GPU thread: number of the next frame handed to the display thread
    // Display thread: waits for each frame's turn (present interval), hands it to the presenter and gives the window texture back to the game, so that
    // the worker is never asleep and keeps playing commands and polling fences while a frame waits for the screen.
    struct ShownFrame { std::shared_ptr<WindowObj> w; std::vector<uint8_t> px; uint32_t width = 0, height = 0; uint64_t seq = 0; int interval = 0; bool wanted = false; };
    std::thread disp_th_;
    std::mutex dm_; std::condition_variable dcv_, dcv_idle_;
    std::deque<ShownFrame> dq_; bool dstop_ = false, d_busy_ = false;
    void display_loop();
    void drain_display();
    std::chrono::steady_clock::time_point t0_;
    PresentPacer pacer_{std::chrono::steady_clock::now()};
    std::unique_ptr<Profiler> prof_;
    bool screenshot_done_ = false;
    std::unique_ptr<State> st_;
    uint32_t ubo_align_ = 256, max_ubo_bindings_ = 36;
    bool astc_ = false, anisotropy_ = false;
    friend struct TextureObjAccess;
};

} // namespace nxrt::nvn
