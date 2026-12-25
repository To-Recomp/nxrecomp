// Frame profiler and present pacing of the NVN back end (nx-run --profile, see docs/PERF.md).
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace nxrt::nvn {

// Nearest-rank percentile (q in [0, 1]) of `v`, which is sorted in place; 0 for no samples.
inline double percentile(std::vector<double>& v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t rank = size_t(std::ceil(q * double(v.size())));
    return v[std::min(std::max<size_t>(rank, 1), v.size()) - 1];
}

struct SampleStats { size_t n = 0; double mean = 0, p50 = 0, p90 = 0, p99 = 0, max = 0; };
inline SampleStats summarize(std::vector<double>& v) {
    SampleStats s;
    if (v.empty()) return s;
    s.n = v.size();
    double sum = 0; for (double x : v) sum += x;
    s.mean = sum / double(v.size());
    s.p50 = percentile(v, 0.50); s.p90 = percentile(v, 0.90); s.p99 = percentile(v, 0.99); s.max = v.back();
    return s;
}

// When a frame presented with `interval` display refreshes may be shown. Interval 0 is shown at once; otherwise the frame waits for the schedule,
// which then advances by `interval` periods from the later of the schedule and the arrival: a late frame does not make the next ones catch up in a burst.
class PresentPacer {
public:
    using Clock = std::chrono::steady_clock;
    explicit PresentPacer(Clock::time_point start) : next_(start) {}
    Clock::time_point show_at(Clock::time_point now, int interval, Clock::duration period) {
        if (interval <= 0) return now;
        Clock::time_point at = std::max(next_, now);
        next_ = at + period * interval;
        return at;
    }
private:
    Clock::time_point next_;
};

// Phases measured on the GPU worker thread (per presented frame). Nesting: Exec contains Prepare (which contains Upload, Texture, Link), Draw and FenceWait.
enum class Phase : int { Wait, Exec, Prepare, Upload, Texture, Link, Draw, FenceWait, PresentWait, Readback, Pace, Count };
enum class Counter : int { Draws, Lists, UploadBytes, TextureUploads, TextureBytes, ProgramLinks, ViewCreates, FboCreates, TextureDeletes, Count };

class Profiler {
public:
    using Clock = std::chrono::steady_clock;
    explicit Profiler(double report_seconds) : report_(report_seconds), window_start_(Clock::now()) {}

    // GPU thread
    void add(Phase p, Clock::duration d) { acc_[size_t(p)] += std::chrono::duration<double, std::milli>(d).count(); }
    void count(Counter c, uint64_t n = 1) { cnt_[size_t(c)] += double(n); }
    // Display thread: time spent waiting for the frame's turn (counted into the frame the GPU thread finishes next).
    void add_pace(Clock::duration d) { pace_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(d).count(); }
    // Display thread: a frame went to the screen (the frame time the player sees).
    void shown() {
        auto now = Clock::now();
        std::lock_guard<std::mutex> l(m_);
        if (have_last_) present_ms_.push_back(std::chrono::duration<double, std::milli>(now - last_present_).count());
        last_present_ = now; have_last_ = true;
    }
    // GPU thread, at the end of a frame it handed to the display thread: stores the frame's totals. Returns true when the report interval has elapsed.
    bool frame_done(uint64_t frame_number) {
        auto now = Clock::now();
        acc_[size_t(Phase::Pace)] += double(pace_ns_.exchange(0)) / 1e6;
        std::lock_guard<std::mutex> l(m_);
        if (window_frames_ == 0) first_frame_ = frame_number;
        last_frame_ = frame_number; window_frames_++;
        for (size_t i = 0; i < acc_.size(); i++) { phase_[i].push_back(acc_[i]); acc_[i] = 0; }
        for (size_t i = 0; i < cnt_.size(); i++) { cnt_sum_[i] += cnt_[i]; cnt_[i] = 0; }
        return report_ > 0 && std::chrono::duration<double>(now - window_start_).count() >= report_;
    }
    // Guest thread (nvnQueuePresentTexture): the interval the game asked for, the time since the previous guest present and how much of it was spent blocked inside NVN calls.
    void guest_present(int interval) {
        auto now = Clock::now();
        std::lock_guard<std::mutex> l(m_);
        if (have_guest_) {
            guest_ms_.push_back(std::chrono::duration<double, std::milli>(now - guest_last_).count());
            guest_blocked_ms_.push_back(blocked_ns_ / 1e6);
            guest_acquire_ms_.push_back(acquire_ns_ / 1e6);
        }
        blocked_ns_ = 0; acquire_ns_ = 0; guest_last_ = now; have_guest_ = true;
        interval_hist_[interval >= 0 && interval < 8 ? size_t(interval) : 8]++;
    }
    void guest_blocked(Clock::duration d) { std::lock_guard<std::mutex> l(m_); blocked_ns_ += double(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); }
    void guest_acquire_blocked(Clock::duration d) { std::lock_guard<std::mutex> l(m_); double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); blocked_ns_ += ns; acquire_ns_ += ns; }

    // The report of the window so far (empty when no frame was presented); clears the window.
    std::string report() {
        std::lock_guard<std::mutex> l(m_);
        std::string out;
        auto now = Clock::now();
        double secs = std::chrono::duration<double>(now - window_start_).count();
        if (window_frames_ == 0) { window_start_ = now; return out; }
        char b[512];
        std::snprintf(b, sizeof b, "[prof] frames %llu..%llu: %llu presented in %.1f s = %.1f fps; guest present interval histogram (refreshes: count) ",
                      (unsigned long long)first_frame_, (unsigned long long)last_frame_, (unsigned long long)window_frames_, secs, double(window_frames_) / secs);
        out += b;
        for (size_t i = 0; i < interval_hist_.size(); i++) if (interval_hist_[i]) { std::snprintf(b, sizeof b, "%s%s: %llu ", i == 8 ? ">=" : "", std::to_string(i).c_str(), (unsigned long long)interval_hist_[i]); out += b; }
        out += "\n";
        auto line = [&](const char* name, std::vector<double>& v, const char* note) {
            SampleStats s = summarize(v);
            if (!s.n) return;
            std::snprintf(b, sizeof b, "[prof]   %-26s mean %7.2f  p50 %7.2f  p90 %7.2f  p99 %7.2f  max %7.2f ms%s\n", name, s.mean, s.p50, s.p90, s.p99, s.max, note);
            out += b;
        };
        line("present-to-present", present_ms_, "   (display thread: the frame time seen by the screen)");
        line("guest frame interval", guest_ms_, "   (guest thread, nvnQueuePresentTexture to the next)");
        line("  guest blocked in NVN", guest_blocked_ms_, "   (acquire + fence/sync/finish waits)");
        line("  of which acquire", guest_acquire_ms_, "   (waiting for a window texture: the GPU thread lags)");
        static const char* names[] = {"gpu thread idle (no work)", "exec (all lists)", "  prepare draw state", "    buffer uploads", "    texture sync/upload", "    program compile/link", "  draw calls", "  fence waits (GL fences)", "present wait (frame fences)", "readback", "pacing sleep (display thread)"};
        static const char* notes[] = {"   (the guest has not submitted: guest CPU bound)", "", "   (GL state, bindings, vertex setup)", "", "", "", "", "   (GPU execution time seen by a fence)", "   (GPU execution time seen by the present)", "", "   (waits for the present interval)"};
        for (size_t i = 0; i < phase_.size(); i++) line(names[i], phase_[i], notes[i]);
        static const char* cn[] = {"draws", "command lists", "bytes uploaded to the ring", "guest texture uploads", "guest texture bytes", "program links", "texture views created", "framebuffers created", "GL textures deleted"};
        out += "[prof]   per frame:";
        for (size_t i = 0; i < cnt_sum_.size(); i++) { std::snprintf(b, sizeof b, " %s %.1f;", cn[i], cnt_sum_[i] / double(window_frames_)); out += b; }
        out += "\n";
        for (auto& v : phase_) v.clear();
        present_ms_.clear(); guest_ms_.clear(); guest_blocked_ms_.clear(); guest_acquire_ms_.clear();
        cnt_sum_.fill(0); interval_hist_.fill(0); window_frames_ = 0; window_start_ = now;
        return out;
    }

private:
    double report_;
    std::mutex m_;
    std::array<double, size_t(Phase::Count)> acc_{};                      // GPU thread, current frame
    std::array<double, size_t(Counter::Count)> cnt_{}, cnt_sum_{};
    std::array<std::vector<double>, size_t(Phase::Count)> phase_;
    std::vector<double> present_ms_, guest_ms_, guest_blocked_ms_, guest_acquire_ms_;
    std::array<uint64_t, 9> interval_hist_{};
    uint64_t window_frames_ = 0, first_frame_ = 0, last_frame_ = 0;
    Clock::time_point window_start_, last_present_, guest_last_;
    bool have_last_ = false, have_guest_ = false;
    double blocked_ns_ = 0, acquire_ns_ = 0;
    std::atomic<int64_t> pace_ns_{0};
};

// Adds the time between construction and destruction to a phase; does nothing without a profiler.
class ScopedPhase {
public:
    ScopedPhase(Profiler* p, Phase ph) : p_(p), ph_(ph) { if (p_) t_ = Profiler::Clock::now(); }
    ~ScopedPhase() { if (p_) p_->add(ph_, Profiler::Clock::now() - t_); }
    ScopedPhase(const ScopedPhase&) = delete; ScopedPhase& operator=(const ScopedPhase&) = delete;
private:
    Profiler* p_; Phase ph_; Profiler::Clock::time_point t_;
};

} // namespace nxrt::nvn
