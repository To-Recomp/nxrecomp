// NVDEC: VP9 decoding. The guest describes a frame with a picture-info block, a probability table and the tile data; the
// frame is rebuilt as an ordinary VP9 frame (vp9_header.cpp) and handed to libvpx. Reference surfaces are tracked by their
// device address and mapped onto libvpx's eight reference slots.
#include "nxrt/video.hpp"
#include "vp9_header.hpp"
#include "vpx.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace nxrt {
namespace {

class Nvdec;
struct VideoState {
    explicit VideoState(Process&) {}
    std::mutex mtx;
    std::map<uint64_t, std::shared_ptr<const DecodedFrame>> frames;
    std::deque<uint64_t> order;
    std::vector<Nvdec*> engines;
    void put(uint64_t addr, std::shared_ptr<const DecodedFrame> f) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!frames.count(addr)) order.push_back(addr);
        frames[addr] = std::move(f);
        while (order.size() > 24) { frames.erase(order.front()); order.pop_front(); }
    }
};
VideoState& video_state(Process& p) { return p.ext<VideoState>("video"); }

template <class T> T rd(const uint8_t* b, size_t off) { T v; std::memcpy(&v, b + off, sizeof(T)); return v; }

class Nvdec : public VideoEngine {
public:
    explicit Nvdec(Process& p) : p_(p) { VideoState& vs = video_state(p); std::lock_guard<std::mutex> lk(vs.mtx); vs.engines.push_back(this); }
    ~Nvdec() override {
        VideoState& vs = video_state(p_); { std::lock_guard<std::mutex> lk(vs.mtx); vs.engines.erase(std::remove(vs.engines.begin(), vs.engines.end(), this), vs.engines.end()); }
        if (open_) vpx_api().destroy(&ctx_);
    }
    void method(uint32_t m, uint32_t a) override {
        if (m < 0x400) r_[m] = a;
        if (p_.cfg.log_services) p_.log("nvdec", "method 0x%03x = 0x%08x", m, a);
        if (m == 0xC0) execute();
    }
    // VIC wants the picture at `luma`: decode it now if it is the frame held back (it is shown, or VIC would not ask).
    void flush_for(uint64_t luma) {
        std::lock_guard<std::recursive_mutex> lk(m_);
        if (pending_ && pending_cur_ == luma) decode_pending(true);
    }
private:
    struct Slot { uint64_t addr = 0; uint64_t age = 0; };

    uint64_t addr(uint32_t m) const { return uint64_t(r_[m]) << 8; }

    void execute() {
        std::lock_guard<std::recursive_mutex> lk(m_);
        if (r_[0x80] != 9) { if (!warned_codec_++) std::fprintf(stderr, "[nvdec] codec %u is not supported (VP9 only); frames are not decoded\n", r_[0x80]); return; }
        if (!vpx_api().ok) { if (!warned_lib_++) std::fprintf(stderr, "[nvdec] libvpx was not found: VP9 video is not decoded (set NXRT_LIBVPX to its path)\n"); return; }
        const uint8_t* pic = nv_device_ptr(p_, addr(0x101), 0x100);
        const uint8_t* prob = nv_device_ptr(p_, addr(0x170), 0xEA0);
        if (!pic || !prob) { std::fprintf(stderr, "[nvdec] picture info or probability table is not mapped\n"); return; }
        const uint32_t size = rd<uint32_t>(pic, 0x30);
        const uint8_t* tiles = nv_device_ptr(p_, addr(0x102), size);
        if (!tiles) { std::fprintf(stderr, "[nvdec] bitstream (%u bytes) is not mapped\n", size); return; }

        Hw hw;
        vp9::Frame& f = hw.f;
        const uint32_t flags = rd<uint32_t>(pic, 0x68);
        f.key = flags & 1; f.error_resilient = (flags >> 3) & 1; f.intra_only = !f.key && ((flags >> 5) & 1);
        hw.last_shown = (flags >> 4) & 1;
        f.width = uint32_t(rd<int16_t>(pic, 0x60)); f.height = uint32_t(rd<int16_t>(pic, 0x62));
        for (int i = 0; i < 4; i++) f.sign_bias[i] = rd<int8_t>(pic, 0x6C + size_t(i));
        f.first_level = pic[0x70]; f.sharpness = pic[0x71]; f.base_q = pic[0x72];
        f.y_dc = rd<int8_t>(pic, 0x73); f.uv_ac = rd<int8_t>(pic, 0x74); f.uv_dc = rd<int8_t>(pic, 0x75);
        f.lossless = pic[0x76]; f.tx_mode = pic[0x77]; f.allow_hp = pic[0x78]; f.interp_filter = pic[0x79]; f.reference_mode = pic[0x7A];
        f.log2_tile_cols = pic[0x7E]; f.log2_tile_rows = pic[0x7F];
        f.seg.enabled = pic[0x80]; f.seg.update_map = pic[0x81]; f.seg.temporal_update = pic[0x82]; f.seg.abs_delta = pic[0x83];
        for (int i = 0; i < 8; i++) for (int j = 0; j < 4; j++) {
            f.seg.feature_enabled[i][j] = pic[0x84 + i * 4 + j];
            f.seg.feature_data[i][j] = rd<int16_t>(pic, 0xA4 + size_t(i * 4 + j) * 2);
        }
        std::memcpy(f.seg.tree_probs, prob + 0x387, 7); std::memcpy(f.seg.pred_probs, prob + 0x38E, 3);
        f.mode_ref_delta_enabled = pic[0xE4];
        for (int i = 0; i < 4; i++) f.ref_deltas[i] = rd<int8_t>(pic, 0xE5 + size_t(i));
        for (int i = 0; i < 2; i++) f.mode_deltas[i] = rd<int8_t>(pic, 0xE9 + size_t(i));
        read_probs(prob, f.probs);
        for (int i = 0; i < 3; i++) hw.refs[i] = nv_surface_key(p_, addr(0x10C + uint32_t(i)));
        hw.cur = nv_surface_key(p_, addr(0x10C + 3));
        hw.tiles.assign(tiles, tiles + size);
        if (p_.cfg.log_services) p_.log("nvdec", "VP9 frame %ux%u key %d intra_only %d err %d last_shown %d bytes %u tiles %d/%d tx %d interp %d refmode %d seg %d q %d lossless %d first bytes %02x %02x %02x %02x cur 0x%llx refs 0x%llx 0x%llx 0x%llx", f.width, f.height, f.key, f.intra_only, f.error_resilient, hw.last_shown, size, f.log2_tile_cols, f.log2_tile_rows, f.tx_mode, f.interp_filter, f.reference_mode, f.seg.enabled, f.base_q, f.lossless, size > 0 ? tiles[0] : 0, size > 1 ? tiles[1] : 0, size > 2 ? tiles[2] : 0, size > 3 ? tiles[3] : 0, (unsigned long long)hw.cur, (unsigned long long)hw.refs[0], (unsigned long long)hw.refs[1], (unsigned long long)hw.refs[2]);

        if (pending_) decode_pending(hw.last_shown);             // the new frame tells whether the held back one was shown
        pending_ = std::make_unique<Hw>(std::move(hw)); pending_cur_ = pending_->cur;
    }

    struct Hw { vp9::Frame f; std::vector<uint8_t> tiles; uint64_t refs[3] = {}, cur = 0; bool last_shown = true; };

    static void read_probs(const uint8_t* t, vp9::Probs& d) {
        std::memcpy(d.inter_mode.data(), t + 0x400, 28); std::memcpy(d.intra_inter.data(), t + 0x41C, 4);
        std::memcpy(d.tx8.data(), t + 0x470, 2); std::memcpy(d.tx16.data(), t + 0x472, 4); std::memcpy(d.tx32.data(), t + 0x476, 6);
        for (size_t i = 0; i < 4; i++) for (size_t j = 0; j < 9; j++) d.y_mode[i * 9 + j] = j < 8 ? t[0x480 + i * 8 + j] : t[0x47C + i];
        std::memcpy(d.partition.data(), t + 0x4E0, 64); std::memcpy(d.switchable_interp.data(), t + 0x52A, 8);
        std::memcpy(d.comp_inter.data(), t + 0x532, 5); std::memcpy(d.skip.data(), t + 0x537, 3);
        std::memcpy(d.joints.data(), t + 0x53B, 3); std::memcpy(d.sign.data(), t + 0x53E, 2); std::memcpy(d.class0.data(), t + 0x540, 2);
        std::memcpy(d.fr.data(), t + 0x542, 6); std::memcpy(d.class0_hp.data(), t + 0x548, 2); std::memcpy(d.hp.data(), t + 0x54A, 2);
        std::memcpy(d.classes.data(), t + 0x54C, 20); std::memcpy(d.class0_fr.data(), t + 0x560, 12); std::memcpy(d.bits.data(), t + 0x56C, 20);
        std::memcpy(d.single_ref.data(), t + 0x580, 10); std::memcpy(d.comp_ref.data(), t + 0x58A, 5);
        for (size_t i = 0; i < 2304; i += 4) { size_t j = i - i / 4; d.coef[j] = t[0x5A0 + i]; d.coef[j + 1] = t[0x5A0 + i + 1]; d.coef[j + 2] = t[0x5A0 + i + 2]; }
    }

    // NXRT_VIDEO_DUMP=<dir>: every decoded picture as a PGM (luma) for inspection.
    void dump(const char* dir, const DecodedFrame& d, uint64_t cur, const vp9::Frame& f) {
        char name[512]; std::snprintf(name, sizeof(name), "%s/v%05u_%s%s_%llx.pgm", dir, dumped_++, f.key ? "key" : "inter", f.show ? "" : "_hidden", (unsigned long long)cur);
        if (FILE* o = std::fopen(name, "wb")) { std::fprintf(o, "P5\n%d %d\n255\n", d.width, d.height); std::fwrite(d.y.data(), 1, d.y.size(), o); std::fclose(o); }
    }
    int find_slot(uint64_t a) const { for (int i = 0; i < 8; i++) if (slots_[i].addr == a && a) return i; return -1; }

    void decode_pending(bool shown) {
        std::unique_ptr<Hw> hw = std::move(pending_);
        vp9::Frame& f = hw->f;
        f.show = shown;
        if (!open_) {
            vpx_codec_dec_cfg_t cfg{}; cfg.threads = 2;
            if (vpx_api().dec_init_ver(&ctx_, vpx_api().vp9_dx(), &cfg, 0, VPX_DECODER_ABI_VERSION) != VPX_CODEC_OK) { std::fprintf(stderr, "[nvdec] libvpx refused to open a VP9 decoder\n"); vpx_failed_ = true; return; }
            open_ = true;
        }
        if (vpx_failed_) return;
        if (need_key_ && !f.key) return;                          // libvpx refuses everything until the next key frame after an error
        ++tick_;
        bool prot[8] = {};
        if (!f.key) for (int i = 0; i < 3; i++) { int s = find_slot(hw->refs[i]); if (s < 0) s = 0; prot[s] = true; f.ref_idx[i] = uint8_t(s); }
        if (f.key) f.refresh_flags = 0xFF;
        else {
            int target = -1;
            for (int pass = 0; pass < 2 && target < 0; pass++)
                for (int i = 0; i < 8; i++) {
                    if (prot[i]) continue;
                    bool referenced = false; for (int k = 0; k < 3; k++) referenced |= slots_[i].addr == hw->refs[k];
                    if (pass == 0 && (referenced && slots_[i].addr)) continue;
                    if (target < 0 || slots_[i].age < slots_[target].age) target = i;
                }
            if (target < 0) target = 7;
            f.refresh_flags = uint8_t(1u << target);
        }
        std::vector<uint8_t> bytes = composer_.compose(f, hw->tiles.data(), hw->tiles.size());
        need_key_ = false;
        if (composer_.lossy_mv_probs() && p_.cfg.log_services) p_.log("nvdec", "frame #%llu: %d motion vector probabilities are not representable", (unsigned long long)tick_, composer_.lossy_mv_probs());
        if (vpx_api().decode(&ctx_, bytes.data(), unsigned(bytes.size()), nullptr, 0) != VPX_CODEC_OK) {
            need_key_ = true;
            std::fprintf(stderr, "[nvdec] libvpx: %s (frame #%llu: key %d shown %d %u bytes, tiles %d/%d, tx %d, interp %d, refmode %d, hp %d, seg %d, err %d, refresh 0x%02x, refs %d %d %d, lossy mv probs %d)\n", vpx_api().error_detail ? vpx_api().error_detail(&ctx_) : "decode failed",
                         (unsigned long long)tick_, f.key, f.show, unsigned(hw->tiles.size()), f.log2_tile_cols, f.log2_tile_rows, f.tx_mode, f.interp_filter, f.reference_mode, f.allow_hp, f.seg.enabled, f.error_resilient, f.refresh_flags, f.ref_idx[0], f.ref_idx[1], f.ref_idx[2], composer_.lossy_mv_probs());
        }
        for (int i = 0; i < 8; i++) if (f.refresh_flags & (1u << i)) { slots_[i].addr = hw->cur; slots_[i].age = tick_; }
        vpx_codec_iter_t it = nullptr;
        while (vpx_image_t* img = vpx_api().get_frame(&ctx_, &it)) {
            auto d = std::make_shared<DecodedFrame>();
            d->width = int(img->d_w); d->height = int(img->d_h);
            const int cw = (d->width + 1) / 2, ch = (d->height + 1) / 2;
            d->y.resize(size_t(d->width) * size_t(d->height)); d->u.resize(size_t(cw) * size_t(ch)); d->v.resize(d->u.size());
            for (int r = 0; r < d->height; r++) std::memcpy(&d->y[size_t(r) * size_t(d->width)], img->planes[0] + ptrdiff_t(r) * img->stride[0], size_t(d->width));
            for (int r = 0; r < ch; r++) {
                std::memcpy(&d->u[size_t(r) * size_t(cw)], img->planes[1] + ptrdiff_t(r) * img->stride[1], size_t(cw));
                std::memcpy(&d->v[size_t(r) * size_t(cw)], img->planes[2] + ptrdiff_t(r) * img->stride[2], size_t(cw));
            }
            if (const char* dir = std::getenv("NXRT_VIDEO_DUMP")) dump(dir, *d, hw->cur, f);
            video_state(p_).put(hw->cur, std::move(d));
        }
    }

    Process& p_;
    uint32_t r_[0x400] = {};
    std::recursive_mutex m_;
    vp9::Composer composer_;
    vpx_codec_ctx_t ctx_{};
    bool open_ = false, vpx_failed_ = false, need_key_ = false;
    int warned_codec_ = 0, warned_lib_ = 0; unsigned dumped_ = 0;
    Slot slots_[8]; uint64_t tick_ = 0;
    std::unique_ptr<Hw> pending_; uint64_t pending_cur_ = 0;
    friend std::shared_ptr<const DecodedFrame> nxrt::video_take_frame(Process&, uint64_t);
};

} // namespace

std::shared_ptr<const DecodedFrame> video_take_frame(Process& p, uint64_t luma) {
    VideoState& vs = video_state(p);
    std::vector<Nvdec*> engines; { std::lock_guard<std::mutex> lk(vs.mtx); engines = vs.engines; }
    for (Nvdec* e : engines) e->flush_for(luma);
    std::lock_guard<std::mutex> lk(vs.mtx);
    auto it = vs.frames.find(luma);
    return it == vs.frames.end() ? nullptr : it->second;
}

std::unique_ptr<VideoEngine> make_nvdec_engine(Process& p) { return std::make_unique<Nvdec>(p); }
bool video_decoder_available() { return vpx_api().ok; }

} // namespace nxrt
