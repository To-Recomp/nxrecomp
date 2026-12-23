// audout:u (IAudioOut): guest PCM16 buffers are queued, consumed at the stream's sample rate by the
// host audio sink and handed back through the buffer event. audren:u is registered only to make the
// first use abort with its command number (the CRI Atom library may use either).
#include "nxrt/service_list.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include <chrono>
#include <deque>
#include <thread>

namespace nxrt {

namespace {

struct AudioStream {
    AudioStream(Process& p, uint32_t r, uint32_t ch) : proc(p), rate(r), channels(ch), event(p.new_event()) {
        sink = p.host->make_audio(r, ch, [this](int16_t* out, uint32_t frames) { pull(out, frames); });
    }
    ~AudioStream() { if (sink) sink->stop(); }

    struct Buf { uint64_t tag; const uint8_t* data; uint64_t frames, pos; };

    void pull(int16_t* out, uint32_t frames) {
        bool released_any = false;
        {
            std::lock_guard<std::mutex> lk(m);
            uint32_t done = 0;
            while (done < frames && !queue.empty() && started) {
                Buf& b = queue.front();
                if (b.frames == 0) { released.push_back(b.tag); queue.pop_front(); released_any = true; continue; }
                uint32_t n = uint32_t(std::min<uint64_t>(frames - done, b.frames - b.pos));
                std::memcpy(out + size_t(done) * channels, b.data + b.pos * channels * 2, size_t(n) * channels * 2);
                b.pos += n; done += n; played += n;
                if (b.pos == b.frames) { released.push_back(b.tag); queue.pop_front(); released_any = true; }
            }
            if (done < frames) std::memset(out + size_t(done) * channels, 0, size_t(frames - done) * channels * 2);
        }
        if (released_any) event->signal();
    }
    Process& proc;
    uint32_t rate, channels;
    std::shared_ptr<KReadableEvent> event;
    std::unique_ptr<AudioSink> sink;
    std::mutex m;
    std::deque<Buf> queue;
    std::vector<uint64_t> released;
    uint64_t played = 0;
    bool started = false;
    float volume = 1.0f;
};

class IAudioOut : public Interface {
public:
    IAudioOut(Process& p, uint32_t rate, uint32_t ch) : Interface(p, "nn::audio::detail::IAudioOut"), s(std::make_unique<AudioStream>(p, rate, ch)) {
        cmd(0, "GetAudioOutState", &IAudioOut::GetState);
        cmd(1, "StartAudioOut", &IAudioOut::Start);
        cmd(2, "StopAudioOut", &IAudioOut::Stop);
        cmd(3, "AppendAudioOutBuffer", &IAudioOut::Append);
        cmd(4, "RegisterBufferEvent", &IAudioOut::RegisterEvent);
        cmd(5, "GetReleasedAudioOutBuffers", &IAudioOut::GetReleased);
        cmd(6, "ContainsAudioOutBuffer", &IAudioOut::Contains);
        cmd(7, "AppendAudioOutBufferAuto", &IAudioOut::Append);
        cmd(8, "GetReleasedAudioOutBuffersAuto", &IAudioOut::GetReleased);
        cmd(9, "GetAudioOutBufferCount", &IAudioOut::BufferCount);
        cmd(10, "GetAudioOutPlayedSampleCount", &IAudioOut::Played);
        cmd(11, "FlushAudioOutBuffers", &IAudioOut::Flush);
        cmd(12, "SetAudioOutVolume", &IAudioOut::SetVolume);
        cmd(13, "GetAudioOutVolume", &IAudioOut::GetVolume);
    }
    std::unique_ptr<AudioStream> s;
    Result GetState(IpcCall& c) { std::lock_guard<std::mutex> lk(s->m); c.push<uint32_t>(s->started ? 0 : 1); return 0; }
    Result Start(IpcCall&) { { std::lock_guard<std::mutex> lk(s->m); s->started = true; } s->sink->start(); return 0; }
    Result Stop(IpcCall&) { { std::lock_guard<std::mutex> lk(s->m); s->started = false; } return 0; }
    Result Append(IpcCall& c) {
        uint64_t tag = c.pop<uint64_t>();
        BufRef b = c.in_buf(0);
        if (!b || b.size < 0x28) return 0x1;
        uint64_t ptr, cap, size, off;
        std::memcpy(&ptr, b.p + 8, 8); std::memcpy(&cap, b.p + 16, 8); std::memcpy(&size, b.p + 24, 8); std::memcpy(&off, b.p + 32, 8);
        if (proc.cfg.log_services) proc.log("audio", "append tag=0x%llx descriptor=%llu bytes: ptr=0x%llx cap=0x%llx size=0x%llx off=0x%llx", (unsigned long long)tag, (unsigned long long)b.size, (unsigned long long)ptr, (unsigned long long)cap, (unsigned long long)size, (unsigned long long)off);
        if (size == 0) {       // empty buffer: completes at once (queueing it behind playing buffers crashes the game's audio thread: it
                               // dereferences a null buffer pointer when the release comes late; observed, cause not understood)
            std::lock_guard<std::mutex> lk(s->m); s->released.push_back(tag); s->event->signal(); return 0;
        }
        if (!proc.mem.is_mapped(ptr + off, size)) proc.fatal("audout AppendAudioOutBuffer: samples at 0x%llx+0x%llx (size 0x%llx) are not mapped", (unsigned long long)ptr, (unsigned long long)off, (unsigned long long)size);
        std::lock_guard<std::mutex> lk(s->m);
        s->queue.push_back({tag, proc.mem.host(ptr + off), size / (2ull * s->channels), 0});
        return 0;
    }
    Result RegisterEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(s->event)); return 0; }
    Result GetReleased(IpcCall& c) {
        BufRef o = c.out_buf(0);
        std::lock_guard<std::mutex> lk(s->m);
        size_t n = std::min<size_t>(s->released.size(), o ? o.size / 8 : 0);
        for (size_t i = 0; i < n; i++) std::memcpy(o.p + 8 * i, &s->released[i], 8);
        s->released.erase(s->released.begin(), s->released.begin() + n);
        if (s->released.empty()) s->event->clear();
        c.push<uint32_t>(uint32_t(n));
        return 0;
    }
    Result Contains(IpcCall& c) {
        uint64_t tag = c.pop<uint64_t>();
        std::lock_guard<std::mutex> lk(s->m);
        bool f = false; for (auto& b : s->queue) f |= b.tag == tag;
        c.push<uint8_t>(f);
        return 0;
    }
    Result BufferCount(IpcCall& c) { std::lock_guard<std::mutex> lk(s->m); c.push<uint32_t>(uint32_t(s->queue.size() + s->released.size())); return 0; }
    Result Played(IpcCall& c) { std::lock_guard<std::mutex> lk(s->m); c.push<uint64_t>(s->played); return 0; }
    Result Flush(IpcCall& c) {
        std::lock_guard<std::mutex> lk(s->m);
        bool any = !s->queue.empty();
        for (auto& b : s->queue) s->released.push_back(b.tag);
        s->queue.clear();
        if (any) { s->event->signal(); }
        c.push<uint8_t>(any);
        return 0;
    }
    Result SetVolume(IpcCall& c) { s->volume = c.pop<float>(); return 0; }
    Result GetVolume(IpcCall& c) { c.push<float>(s->volume); return 0; }
};

class IAudioOutManager : public Interface {
public:
    IAudioOutManager(Process& p) : Interface(p, "audout:u") {
        cmd(0, "ListAudioOuts", &IAudioOutManager::List);
        cmd(1, "OpenAudioOut", &IAudioOutManager::Open);
        cmd(2, "ListAudioOutsAuto", &IAudioOutManager::List);
        cmd(3, "OpenAudioOutAuto", &IAudioOutManager::Open);
    }
    Result List(IpcCall& c) {
        BufRef o = c.out_buf(0);
        if (o && o.size >= 0x20) { std::memset(o.p, 0, 0x20); std::memcpy(o.p, "DeviceOut", 10); }
        c.push<int32_t>(1);
        return 0;
    }
    Result Open(IpcCall& c) {
        uint32_t rate = c.pop<uint32_t>(); uint16_t ch = c.pop<uint16_t>(); c.pop<uint16_t>(); c.pop<uint64_t>();
        if (rate == 0) rate = 48000;
        if (ch == 0) ch = 2;
        if (ch != 1 && ch != 2 && ch != 6) proc.fatal("audout OpenAudioOut: %u channels are not supported", ch);
        BufRef o = c.out_buf(0);
        if (o && o.size >= 0x20) { std::memset(o.p, 0, 0x20); std::memcpy(o.p, "DeviceOut", 10); }
        proc.log("audio", "audout:u OpenAudioOut rate=%u channels=%u", rate, ch);
        c.push<uint32_t>(rate); c.push<uint32_t>(ch); c.push<uint32_t>(2); c.push<uint32_t>(1);
        c.out_object(std::make_shared<IAudioOut>(proc, rate, ch));
        return 0;
    }
};

// ---- audren:u ---------------------------------------------------------------------------------------------------
// Audio renderer protocol: the guest submits update blocks (memory pools, voices, effects, sinks); the server
// answers with status blocks. Voices are driven by time: a started voice consumes its queued wave buffers at its
// sample rate, so buffer-release accounting and the system event behave like on hardware. The DSP itself (voice
// mixing, effects, sinks) is NOT implemented: the renderer produces no sound.
struct RendererConfig { uint32_t sample_rate, sample_count, mix_buffers, sub_mixes, voices, sinks, effects, perf_managers;
                        uint8_t voice_drop; uint32_t splitters, splitter_dests, external_ctx, revision; };

RendererConfig read_config(IpcCall& c) {
    RendererConfig r{};
    r.sample_rate = c.pop<uint32_t>(); r.sample_count = c.pop<uint32_t>(); r.mix_buffers = c.pop<uint32_t>(); r.sub_mixes = c.pop<uint32_t>();
    r.voices = c.pop<uint32_t>(); r.sinks = c.pop<uint32_t>(); r.effects = c.pop<uint32_t>(); r.perf_managers = c.pop<uint32_t>();
    r.voice_drop = c.pop<uint8_t>(); c.pop<uint8_t>(); c.pop<uint16_t>();
    r.splitters = c.pop<uint32_t>(); r.splitter_dests = c.pop<uint32_t>(); r.external_ctx = c.pop<uint32_t>(); r.revision = c.pop<uint32_t>();
    return r;
}
uint32_t kRendererPoolIn = 0x20, kVoiceIn = 0x170, kEffectIn = 0xC0, kSinkIn = 0x140;

class IAudioRenderer : public Interface {
public:
    IAudioRenderer(Process& p, RendererConfig cfg) : Interface(p, "nn::audio::detail::IAudioRenderer"), cfg_(cfg), event_(p.new_event()) {
        cmd(0, "GetSampleRate", &IAudioRenderer::GetSampleRate);
        cmd(1, "GetSampleCount", &IAudioRenderer::GetSampleCount);
        cmd(2, "GetMixBufferCount", &IAudioRenderer::GetMixBufferCount);
        cmd(3, "GetState", &IAudioRenderer::GetState);
        cmd(4, "RequestUpdate", &IAudioRenderer::RequestUpdate);
        cmd(5, "Start", &IAudioRenderer::Start);
        cmd(6, "Stop", &IAudioRenderer::Stop);
        cmd(7, "QuerySystemEvent", &IAudioRenderer::QuerySystemEvent);
        cmd(8, "SetRenderingTimeLimit", &IAudioRenderer::SetLimit);
        cmd(9, "GetRenderingTimeLimit", &IAudioRenderer::GetLimit);
        cmd(10, "RequestUpdateAuto", &IAudioRenderer::RequestUpdate);
        cmd(11, "ExecuteAudioRendererRendering", &IAudioRenderer::Execute);
        voices_.resize(cfg.voices);
        last_ = std::chrono::steady_clock::now();
        th_ = std::thread([this] { run(); });
    }
    ~IAudioRenderer() override { stop_ = true; if (th_.joinable()) th_.join(); }
    Result GetSampleRate(IpcCall& c) { c.push<uint32_t>(cfg_.sample_rate); return 0; }
    Result GetSampleCount(IpcCall& c) { c.push<uint32_t>(cfg_.sample_count); return 0; }
    Result GetMixBufferCount(IpcCall& c) { c.push<uint32_t>(cfg_.mix_buffers); return 0; }
    Result GetState(IpcCall& c) { c.push<uint32_t>(started_ ? 0 : 1); return 0; }
    Result Start(IpcCall&) { started_ = true; return 0; }
    Result Stop(IpcCall&) { started_ = false; return 0; }
    Result QuerySystemEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(event_)); return 0; }
    Result SetLimit(IpcCall& c) { limit_ = c.pop<uint32_t>(); return 0; }
    Result GetLimit(IpcCall& c) { c.push<uint32_t>(limit_); return 0; }
    Result Execute(IpcCall&) { return 0; }

    struct Wave { uint64_t samples; };
    struct Voice { bool in_use = false, playing = false; uint32_t rate = 48000; std::deque<Wave> queue; uint64_t played = 0, consumed_bufs = 0; double frac = 0; uint32_t drops = 0; };

    // one frame (sample_count samples) elapses: advance every playing voice
    void advance(uint64_t samples_at_48k_equiv) {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& v : voices_) {
            if (!v.in_use || !v.playing) continue;
            double n = double(samples_at_48k_equiv) * v.rate / cfg_.sample_rate + v.frac;
            uint64_t whole = uint64_t(n); v.frac = n - double(whole);
            while (whole && !v.queue.empty()) {
                uint64_t take = std::min<uint64_t>(whole, v.queue.front().samples - 0);
                v.queue.front().samples -= take; v.played += take; whole -= take;
                if (v.queue.front().samples == 0) { v.queue.pop_front(); v.consumed_bufs++; }
            }
        }
    }
    void run() {
        const auto frame = std::chrono::nanoseconds(proc.real_ns(int64_t(uint64_t(cfg_.sample_count) * 1000000000ull / cfg_.sample_rate)));
        auto next = std::chrono::steady_clock::now();
        while (!stop_) {
            next += frame;
            std::this_thread::sleep_until(next);
            if (!started_) continue;
            advance(cfg_.sample_count);
            event_->signal();
        }
    }

    Result RequestUpdate(IpcCall& c) {
        BufRef in = c.in_buf(0), out = c.out_buf(0);
        if (!in || !out || in.size < 0x40) return 0x3F;       // audren: invalid update info
        const uint8_t* d = in.p;
        auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, d + o, 4); return v; };
        uint32_t rev = u32(0), beh = u32(4), pools = u32(8), voices = u32(12), vres = u32(16), effects = u32(20), mixes = u32(24), sinks = u32(28), perf = u32(32), render_info = u32(40);
        size_t total_in = 0x40ull + beh + pools + voices + vres + effects + mixes + sinks + perf + render_info;
        if (total_in > in.size || pools % kRendererPoolIn || voices % kVoiceIn || effects % kEffectIn || sinks % kSinkIn) {
            proc.log("audren", "RequestUpdate: unexpected block sizes (behavior %u pools %u voices %u resources %u effects %u mixes %u sinks %u perf %u info %u, buffer %llu)",
                     beh, pools, voices, vres, effects, mixes, sinks, perf, render_info, (unsigned long long)in.size);
            return 0x3F;
        }
        const uint8_t* pb = d + 0x40 + beh;
        const uint8_t* vb = pb + pools + 0 + 0;
        // pools are followed by voice resources? order in the input: behavior, memory pools, voice channel resources, voices, effects, mixes, sinks, performance
        const uint8_t* vr = pb + pools;
        const uint8_t* vo = vr + vres;
        std::vector<uint8_t> o(0x40, 0);
        auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) { uint8_t b[4]; std::memcpy(b, &x, 4); v.insert(v.end(), b, b + 4); };
        std::vector<uint8_t> body;
        // behavior out: 0xC bytes (error info count 0)
        body.resize(0xC, 0);
        // memory pools
        uint32_t npools = pools / kRendererPoolIn;
        for (uint32_t i = 0; i < npools; i++) {
            uint32_t st; std::memcpy(&st, pb + i * kRendererPoolIn + 0x10, 4);
            uint32_t out_state = st == 4 ? 5 : st == 2 ? 3 : st;     // RequestAttach -> Attached, RequestDetach -> Detached
            put32(body, out_state); put32(body, 0); put32(body, 0); put32(body, 0);
        }
        // voices
        uint32_t nvoices = voices / kVoiceIn;
        {
            std::lock_guard<std::mutex> lk(m_);
            for (uint32_t i = 0; i < nvoices; i++) {
                const uint8_t* v = vo + i * kVoiceIn;
                uint32_t id; std::memcpy(&id, v, 4);
                uint8_t is_new = v[8], in_use = v[9], play = v[0xA];
                uint32_t rate; std::memcpy(&rate, v + 0xC, 4);
                if (id < voices_.size()) {
                    Voice& vs = voices_[id];
                    if (is_new) vs = Voice{};
                    vs.in_use = in_use; vs.playing = in_use && play == 0; vs.rate = rate ? rate : 48000;
                    if (in_use) for (int w = 0; w < 4; w++) {
                        const uint8_t* wb = v + 0x60 + w * 0x38;
                        if (wb[26] /* sent to server */ ) continue;
                        int32_t first, last; std::memcpy(&first, wb + 16, 4); std::memcpy(&last, wb + 20, 4);
                        uint64_t n = last >= first ? uint64_t(last - first) : 0;
                        if (n) vs.queue.push_back({n});
                        else vs.consumed_bufs++;
                    }
                    put32(body, 0); put32(body, 0);                    // played sample count: u64 written below
                    std::memcpy(&body[body.size() - 8], &vs.played, 8);
                    put32(body, uint32_t(vs.consumed_bufs)); put32(body, vs.drops);
                } else { for (int k = 0; k < 4; k++) put32(body, 0); }
            }
        }
        uint32_t neffects = effects / kEffectIn;
        for (uint32_t i = 0; i < neffects; i++) { put32(body, 1); put32(body, 0); put32(body, 0); put32(body, 0); }   // effect state: enabled/unused as requested is not tracked
        uint32_t nsinks = sinks / kSinkIn;
        for (uint32_t i = 0; i < nsinks; i++) for (int k = 0; k < 8; k++) put32(body, 0);
        uint32_t total = uint32_t(0x40 + body.size());
        if (total > out.size) return 0x3F;
        std::memset(out.p, 0, size_t(out.size));
        auto w32 = [&](size_t off, uint32_t x) { std::memcpy(out.p + off, &x, 4); };
        w32(0, rev); w32(4, 0xC); w32(8, npools * 0x10); w32(12, nvoices * 0x10); w32(16, neffects * 0x10); w32(20, nsinks * 0x20);
        w32(24, 0); w32(28, 0); w32(32, 0); w32(0x3C, total);
        std::memcpy(out.p + 0x40, body.data(), body.size());
        (void)vb; (void)o;
        return 0;
    }
private:
    RendererConfig cfg_;
    std::shared_ptr<KReadableEvent> event_;
    std::mutex m_;
    std::vector<Voice> voices_;
    std::atomic<bool> started_{false}, stop_{false};
    uint32_t limit_ = 80;
    std::chrono::steady_clock::time_point last_;
    std::thread th_;
};

class IAudioDevice : public Interface {
public:
    explicit IAudioDevice(Process& p) : Interface(p, "nn::audio::detail::IAudioDevice"), ev_(p.new_event()) {
        cmd(0, "ListAudioDeviceName", &IAudioDevice::List);
        cmd(1, "SetAudioDeviceOutputVolume", &IAudioDevice::SetVolume);
        cmd(2, "GetAudioDeviceOutputVolume", &IAudioDevice::GetVolume);
        cmd(3, "GetActiveAudioDeviceName", &IAudioDevice::Active);
        cmd(4, "QueryAudioDeviceSystemEvent", &IAudioDevice::Event);
        cmd(5, "GetActiveChannelCount", &IAudioDevice::Channels);
        cmd(6, "ListAudioDeviceNameAuto", &IAudioDevice::List);
        cmd(7, "SetAudioDeviceOutputVolumeAuto", &IAudioDevice::SetVolume);
        cmd(8, "GetAudioDeviceOutputVolumeAuto", &IAudioDevice::GetVolume);
        cmd(10, "GetActiveAudioDeviceNameAuto", &IAudioDevice::Active);
        cmd(11, "QueryAudioDeviceInputEvent", &IAudioDevice::Event);
        cmd(12, "QueryAudioDeviceOutputEvent", &IAudioDevice::Event);
    }
    Result List(IpcCall& c) {
        BufRef o = c.out_buf(0);
        if (o && o.size >= 0x100) { std::memset(o.p, 0, 0x100); std::memcpy(o.p, "AudioStereoJackOutput", 22); }
        c.push<int32_t>(1); return 0;
    }
    Result SetVolume(IpcCall& c) { vol_ = c.pop<float>(); return 0; }
    Result GetVolume(IpcCall& c) { c.push<float>(vol_); return 0; }
    Result Active(IpcCall& c) { BufRef o = c.out_buf(0); if (o && o.size >= 0x100) { std::memset(o.p, 0, 0x100); std::memcpy(o.p, "AudioStereoJackOutput", 22); } return 0; }
    Result Event(IpcCall& c) { c.out_copy_handle(proc.add_handle(ev_)); return 0; }
    Result Channels(IpcCall& c) { c.push<uint32_t>(2); return 0; }
private:
    std::shared_ptr<KReadableEvent> ev_; float vol_ = 1.0f;
};

class IAudioRendererManager : public Interface {
public:
    explicit IAudioRendererManager(Process& p) : Interface(p, "audren:u") {
        cmd(0, "OpenAudioRenderer", &IAudioRendererManager::Open);
        cmd(1, "GetWorkBufferSize", &IAudioRendererManager::WorkBufferSize);
        cmd(2, "GetAudioDeviceService", &IAudioRendererManager::GetDevice);
        cmd(4, "GetAudioDeviceServiceWithRevisionInfo", &IAudioRendererManager::GetDevice);
    }
    Result Open(IpcCall& c) {
        RendererConfig cfg = read_config(c);
        c.pop<uint32_t>(); c.pop<uint64_t>(); c.pop<uint64_t>();       // pad, work buffer size, aruid
        if (cfg.sample_rate == 0 || cfg.sample_count == 0) return 0x3F;
        proc.log("audren", "OpenAudioRenderer rate=%u samples=%u voices=%u effects=%u sinks=%u mix=%u revision=0x%x (voices are time-driven, no mixing)",
                 cfg.sample_rate, cfg.sample_count, cfg.voices, cfg.effects, cfg.sinks, cfg.mix_buffers, cfg.revision);
        c.out_object(std::make_shared<IAudioRenderer>(proc, cfg));
        return 0;
    }
    Result WorkBufferSize(IpcCall& c) {
        RendererConfig cfg = read_config(c);
        uint64_t size = 0x4000 + uint64_t(cfg.voices) * 0x1000 + uint64_t(cfg.effects) * 0x4000 + uint64_t(cfg.sinks) * 0x1000 +
                        uint64_t(cfg.mix_buffers) * cfg.sample_count * 4 * 2 + uint64_t(cfg.sub_mixes) * 0x400 + 0x100000;
        c.push<uint64_t>((size + 0xFFF) & ~0xFFFull);
        return 0;
    }
    Result GetDevice(IpcCall& c) { c.out_object(std::make_shared<IAudioDevice>(proc)); return 0; }
};

} // namespace

void register_audio_services(Process& p) {
    p.services["audout:u"] = [](Process& pr) { return std::make_shared<IAudioOutManager>(pr); };
    p.services["audren:u"] = [](Process& pr) { return std::make_shared<IAudioRendererManager>(pr); };
}

} // namespace nxrt
