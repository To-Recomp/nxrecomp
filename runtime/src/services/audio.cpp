// audout:u (IAudioOut): guest PCM16 buffers are queued, consumed at the stream's sample rate by the
// host audio sink and handed back through the buffer event. audren:u is registered only to make the
// first use abort with its command number (the CRI Atom library may use either).
#include "nxrt/service_list.hpp"
#include <deque>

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
        if (!proc.mem.is_mapped(ptr + off, size ? size : 1)) proc.fatal("audout AppendAudioOutBuffer: samples at 0x%llx+0x%llx are not mapped", (unsigned long long)ptr, (unsigned long long)off);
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

class IAudioRendererManager : public Interface {   // no commands: first use aborts and shows its number
public:
    explicit IAudioRendererManager(Process& p) : Interface(p, "audren:u") {}
};

} // namespace

void register_audio_services(Process& p) {
    p.services["audout:u"] = [](Process& pr) { return std::make_shared<IAudioOutManager>(pr); };
    p.services["audren:u"] = [](Process& pr) { return std::make_shared<IAudioRendererManager>(pr); };
}

} // namespace nxrt
