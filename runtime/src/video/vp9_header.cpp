#include "vp9_header.hpp"
#include <algorithm>
#include <cstring>

namespace nxrt::vp9 {

#include "vp9_defaults.inc"

const Probs& default_probs() {
    static const Probs p = [] {
        Probs d;
#define COPY(f, name) static_assert(sizeof(kDef_##name) == sizeof(d.f), #name); std::memcpy(d.f.data(), kDef_##name, sizeof(d.f))
        COPY(y_mode, y_mode); COPY(partition, partition); COPY(coef, coef); COPY(switchable_interp, switchable_interp); COPY(inter_mode, inter_mode);
        COPY(intra_inter, intra_inter); COPY(comp_inter, comp_inter); COPY(single_ref, single_ref); COPY(comp_ref, comp_ref);
        COPY(tx32, tx32); COPY(tx16, tx16); COPY(tx8, tx8); COPY(skip, skip); COPY(joints, joints); COPY(sign, sign); COPY(classes, classes);
        COPY(class0, class0); COPY(bits, bits); COPY(class0_fr, class0_fr); COPY(fr, fr); COPY(class0_hp, class0_hp); COPY(hp, hp);
#undef COPY
        return d;
    }();
    return p;
}

// ---- boolean encoder (inverse of the spec's boolean decoder) ------------------------------------------------------
BoolEncoder::BoolEncoder() { put(false, 128); }    // marker bit

void BoolEncoder::put(bool bit, int prob) {
    uint32_t split = 1 + (((range_ - 1) * uint32_t(prob)) >> 8), r = split;
    if (bit) { low_ += split; r = range_ - split; }
    int shift = 0; while ((r << shift) < 128) shift++;
    r <<= shift; count_ += shift;
    if (count_ >= 0) {
        int offset = shift - count_;
        if ((low_ << (offset - 1)) & 0x80000000u) {          // carry into the bytes already written
            int x = int(buf_.size()) - 1;
            while (x >= 0 && buf_[size_t(x)] == 0xFF) buf_[size_t(x--)] = 0;
            if (x >= 0) buf_[size_t(x)]++;
        }
        buf_.push_back(uint8_t(low_ >> (24 - offset)));
        low_ <<= offset; shift = count_; low_ &= 0xFFFFFF; count_ -= 8;
    }
    low_ <<= shift; range_ = r;
}

void BoolEncoder::literal(uint32_t v, int bits) { for (int i = bits - 1; i >= 0; i--) put((v >> i) & 1, 128); }

std::vector<uint8_t> BoolEncoder::finish() {
    for (int i = 0; i < 32; i++) put(false, 128);
    if (!buf_.empty() && (buf_.back() & 0xE0) == 0xC0) buf_.push_back(0);     // no ambiguity with a superframe index marker
    return buf_;
}

// ---- probability delta coding ---------------------------------------------------------------------------------------
namespace {

int inv_recenter(int v, int m) { return v > 2 * m ? v : ((v & 1) ? m - ((v + 1) >> 1) : m + (v >> 1)); }

const std::array<uint8_t, 254>& inv_map_table() {
    static const std::array<uint8_t, 254> t = [] {
        std::array<uint8_t, 254> a{}; bool used[256] = {};
        int n = 0;
        for (int k = 0; k < 20; k++) { a[size_t(n++)] = uint8_t(7 + 13 * k); used[7 + 13 * k] = true; }
        for (int v = 1; v <= 253; v++) if (!used[v]) a[size_t(n++)] = uint8_t(v);
        return a;
    }();
    return t;
}

void put_subexp(BoolEncoder& e, int d) {                // inverse of decode_term_subexp
    if (d < 16) { e.literal(0, 1); e.literal(uint32_t(d), 4); return; }
    e.literal(1, 1);
    if (d < 32) { e.literal(0, 1); e.literal(uint32_t(d - 16), 4); return; }
    e.literal(1, 1);
    if (d < 64) { e.literal(0, 1); e.literal(uint32_t(d - 32), 5); return; }
    e.literal(1, 1);
    int x = d - 64;
    if (x < 65) { e.literal(uint32_t(x), 7); return; }
    int v = (d + 1) >> 1, bit = (d + 1) & 1;
    e.literal(uint32_t(v), 7); e.literal(uint32_t(bit), 1);
}

// diff_update_prob: returns the probability the decoder ends up with.
uint8_t diff_update(BoolEncoder& e, uint8_t new_p, uint8_t old_p) {
    if (new_p == old_p) { e.put(false, 252); return old_p; }
    e.put(true, 252);
    put_subexp(e, remap_prob_index(new_p, old_p));
    return new_p;
}
// update_mv_prob: only odd values (v << 1) | 1 can be written; an even target that differs from the current value is rounded up to the next odd one.
uint8_t mv_update(BoolEncoder& e, uint8_t new_p, uint8_t old_p, int& lossy) {
    if (new_p == old_p) { e.put(false, 252); return old_p; }
    if (!(new_p & 1)) lossy++;
    e.put(true, 252); e.literal(uint32_t(new_p >> 1), 7);
    return uint8_t(new_p | 1);
}

struct Bits {
    std::vector<uint8_t> b; int n = 0;
    void put(uint32_t v, int bits) { for (int i = bits - 1; i >= 0; i--) { if (n % 8 == 0) b.push_back(0); if ((v >> i) & 1) b.back() |= uint8_t(0x80 >> (n % 8)); n++; } }
    void su(int v, int bits) { put(uint32_t(v < 0 ? -v : v), bits); put(v < 0, 1); }
    void delta_q(int v) { put(v != 0, 1); if (v) su(v, 4); }
};

int min_log2_tile_cols(uint32_t w) { int sb = int((w + 63) / 64), m = 0; while ((64 << m) < sb) m++; return m; }
int max_log2_tile_cols(uint32_t w) { int sb = int((w + 63) / 64), m = 1; while ((sb >> m) >= 4) m++; return m - 1; }

} // namespace

int inv_remap_prob(int delta, int prob) {
    int v = inv_map_table()[size_t(delta)], m = prob - 1;
    m = (m << 1) <= 255 ? 1 + inv_recenter(v, m) : 255 - inv_recenter(v, 254 - m);
    return m;
}

int remap_prob_index(int new_prob, int old_prob) {
    for (int d = 0; d < 254; d++) if (inv_remap_prob(d, old_prob) == new_prob) return d;
    return 0;
}

Composer::Composer() { ctx_.fill(default_probs()); }

std::vector<uint8_t> Composer::compose(const Frame& f, const uint8_t* tiles, size_t tiles_size) {
    const bool intra = f.key || f.intra_only;
    if (intra || f.error_resilient) {                          // vp9_setup_past_independence
        lf_ref_[0] = 1; lf_ref_[1] = 0; lf_ref_[2] = -1; lf_ref_[3] = -1; lf_mode_[0] = lf_mode_[1] = 0;
        if (f.key || f.error_resilient) ctx_.fill(default_probs());
    }
    // libvpx forces the context index to 0 on intra and error resilient frames; hidden frames get a context of their own
    const int ctx_idx = (!f.show && !intra && !f.error_resilient) ? 1 : 0;
    Probs cur = ctx_[size_t(ctx_idx)];                         // what the decoder holds when it reads the compressed header

    Bits h;
    h.put(2, 2); h.put(0, 1); h.put(0, 1);                      // frame marker, profile 0
    h.put(0, 1);                                               // show_existing_frame
    h.put(!f.key, 1); h.put(f.show, 1); h.put(f.error_resilient, 1);
    auto frame_size = [&] { h.put(f.width - 1, 16); h.put(f.height - 1, 16); h.put(0, 1); };   // + render_and_frame_size_different = 0
    if (f.key) {
        h.put(0x498342, 24); h.put(0, 3); h.put(0, 1);         // sync code, colour space unknown, studio range
        frame_size();
    } else {
        if (!f.show) h.put(f.intra_only, 1);
        if (!f.error_resilient) h.put(0, 2);                   // reset_frame_context
        if (f.intra_only) {
            h.put(0x498342, 24); h.put(f.refresh_flags, 8); frame_size();
        } else {
            h.put(f.refresh_flags, 8);
            for (int i = 0; i < 3; i++) { h.put(f.ref_idx[i], 3); h.put(uint32_t(f.sign_bias[i + 1]) & 1, 1); }
            h.put(0, 3);                                       // found_ref: none, the size follows
            frame_size();
            h.put(f.allow_hp, 1);
            h.put(f.interp_filter == 4, 1);
            if (f.interp_filter != 4) { static const uint8_t literal[4] = {1, 0, 2, 3}; h.put(literal[f.interp_filter & 3], 2); }
        }
    }
    if (!f.error_resilient) { h.put(1, 1); h.put(1, 1); }      // refresh_frame_context, frame_parallel_decoding_mode: the probabilities come from the table
    h.put(uint32_t(ctx_idx), 2);

    h.put(uint32_t(f.first_level), 6); h.put(uint32_t(f.sharpness), 3);
    h.put(f.mode_ref_delta_enabled, 1);
    if (f.mode_ref_delta_enabled) {
        bool ref_upd[4], mode_upd[2], any = false;
        for (int i = 0; i < 4; i++) any |= ref_upd[i] = f.ref_deltas[i] != lf_ref_[i];
        for (int i = 0; i < 2; i++) any |= mode_upd[i] = f.mode_deltas[i] != lf_mode_[i];
        h.put(any, 1);
        if (any) {
            for (int i = 0; i < 4; i++) { h.put(ref_upd[i], 1); if (ref_upd[i]) { h.su(f.ref_deltas[i], 6); lf_ref_[i] = f.ref_deltas[i]; } }
            for (int i = 0; i < 2; i++) { h.put(mode_upd[i], 1); if (mode_upd[i]) { h.su(f.mode_deltas[i], 6); lf_mode_[i] = f.mode_deltas[i]; } }
        }
    }
    h.put(uint32_t(f.base_q), 8); h.delta_q(f.y_dc); h.delta_q(f.uv_dc); h.delta_q(f.uv_ac);

    const Segmentation& s = f.seg;
    h.put(s.enabled, 1);
    if (s.enabled) {
        h.put(s.update_map, 1);
        if (s.update_map) {
            for (int i = 0; i < 7; i++) { h.put(s.tree_probs[i] != 255, 1); if (s.tree_probs[i] != 255) h.put(s.tree_probs[i], 8); }
            h.put(s.temporal_update, 1);
            if (s.temporal_update) for (int i = 0; i < 3; i++) { h.put(s.pred_probs[i] != 255, 1); if (s.pred_probs[i] != 255) h.put(s.pred_probs[i], 8); }
        }
        h.put(1, 1);                                           // update_data: the features are always sent in full
        h.put(s.abs_delta, 1);
        static const int bits[4] = {8, 6, 2, 0};
        for (int i = 0; i < 8; i++) for (int j = 0; j < 4; j++) {
            h.put(s.feature_enabled[i][j], 1);
            if (!s.feature_enabled[i][j]) continue;
            int v = s.feature_data[i][j];
            h.put(uint32_t(v < 0 ? -v : v), bits[j]);
            if (j < 2) h.put(v < 0, 1);
        }
    }
    const int minl = min_log2_tile_cols(f.width), maxl = max_log2_tile_cols(f.width);
    for (int i = minl; i < maxl; i++) { bool more = i < f.log2_tile_cols; h.put(more, 1); if (!more) break; }
    h.put(f.log2_tile_rows != 0, 1);
    if (f.log2_tile_rows) h.put(f.log2_tile_rows > 1, 1);

    // ---- compressed header ----
    BoolEncoder e; int lossy = 0;
    const Probs& t = f.probs;
    if (!f.lossless) {
        if (f.tx_mode >= 3) { e.literal(3, 2); e.literal(f.tx_mode == 4, 1); } else e.literal(uint32_t(f.tx_mode), 2);
    }
    if (f.tx_mode == 4) {
        for (size_t i = 0; i < 2; i++) cur.tx8[i] = diff_update(e, t.tx8[i], cur.tx8[i]);
        for (size_t i = 0; i < 4; i++) cur.tx16[i] = diff_update(e, t.tx16[i], cur.tx16[i]);
        for (size_t i = 0; i < 6; i++) cur.tx32[i] = diff_update(e, t.tx32[i], cur.tx32[i]);
    }
    {
        static const int biggest[5] = {0, 1, 2, 3, 3};
        const size_t per_tx = 2 * 2 * 6 * 6 * 3;
        for (int tx = 0; tx <= biggest[f.tx_mode]; tx++) {
            const size_t base = size_t(tx) * per_tx;
            bool differs = !std::equal(t.coef.begin() + long(base), t.coef.begin() + long(base + per_tx), cur.coef.begin() + long(base));
            e.literal(differs, 1);
            if (!differs) continue;
            size_t idx = base;
            for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) for (int k = 0; k < 6; k++) for (int l = 0; l < 6; l++, idx += 3)
                if (k != 0 || l < 3) for (size_t m = 0; m < 3; m++) cur.coef[idx + m] = diff_update(e, t.coef[idx + m], cur.coef[idx + m]);
        }
    }
    for (size_t i = 0; i < 3; i++) cur.skip[i] = diff_update(e, t.skip[i], cur.skip[i]);
    if (!intra) {
        for (size_t i = 0; i < 7; i++) for (size_t j = 0; j < 3; j++) cur.inter_mode[i * 4 + j] = diff_update(e, t.inter_mode[i * 4 + j], cur.inter_mode[i * 4 + j]);
        if (f.interp_filter == 4) for (size_t i = 0; i < 8; i++) cur.switchable_interp[i] = diff_update(e, t.switchable_interp[i], cur.switchable_interp[i]);
        for (size_t i = 0; i < 4; i++) cur.intra_inter[i] = diff_update(e, t.intra_inter[i], cur.intra_inter[i]);
        int ref_mode = 0;
        if (f.sign_bias[2] != f.sign_bias[1] || f.sign_bias[3] != f.sign_bias[1]) {            // compound prediction is possible
            ref_mode = f.reference_mode;
            e.literal(ref_mode != 0, 1);
            if (ref_mode != 0) e.literal(ref_mode == 2, 1);
        }
        if (ref_mode == 2) for (size_t i = 0; i < 5; i++) cur.comp_inter[i] = diff_update(e, t.comp_inter[i], cur.comp_inter[i]);
        if (ref_mode != 1) for (size_t i = 0; i < 10; i++) cur.single_ref[i] = diff_update(e, t.single_ref[i], cur.single_ref[i]);
        if (ref_mode != 0) for (size_t i = 0; i < 5; i++) cur.comp_ref[i] = diff_update(e, t.comp_ref[i], cur.comp_ref[i]);
        for (size_t i = 0; i < 36; i++) cur.y_mode[i] = diff_update(e, t.y_mode[i], cur.y_mode[i]);
        for (size_t i = 0; i < 16; i++) for (size_t j = 0; j < 3; j++) cur.partition[i * 4 + j] = diff_update(e, t.partition[i * 4 + j], cur.partition[i * 4 + j]);
        for (size_t i = 0; i < 3; i++) cur.joints[i] = mv_update(e, t.joints[i], cur.joints[i], lossy);
        for (size_t i = 0; i < 2; i++) {
            cur.sign[i] = mv_update(e, t.sign[i], cur.sign[i], lossy);
            for (size_t j = 0; j < 10; j++) cur.classes[i * 10 + j] = mv_update(e, t.classes[i * 10 + j], cur.classes[i * 10 + j], lossy);
            cur.class0[i] = mv_update(e, t.class0[i], cur.class0[i], lossy);
            for (size_t j = 0; j < 10; j++) cur.bits[i * 10 + j] = mv_update(e, t.bits[i * 10 + j], cur.bits[i * 10 + j], lossy);
        }
        for (size_t i = 0; i < 2; i++) {
            for (size_t j = 0; j < 6; j++) cur.class0_fr[i * 6 + j] = mv_update(e, t.class0_fr[i * 6 + j], cur.class0_fr[i * 6 + j], lossy);
            for (size_t j = 0; j < 3; j++) cur.fr[i * 3 + j] = mv_update(e, t.fr[i * 3 + j], cur.fr[i * 3 + j], lossy);
        }
        if (f.allow_hp) for (size_t i = 0; i < 2; i++) { cur.class0_hp[i] = mv_update(e, t.class0_hp[i], cur.class0_hp[i], lossy); cur.hp[i] = mv_update(e, t.hp[i], cur.hp[i], lossy); }
    }
    lossy_ = lossy;
    std::vector<uint8_t> comp = e.finish();
    if (!f.error_resilient) ctx_[size_t(ctx_idx)] = cur;       // refresh_frame_context: the decoder stores what it just used

    h.put(uint32_t(comp.size()), 16);
    std::vector<uint8_t> out = std::move(h.b);
    out.insert(out.end(), comp.begin(), comp.end());
    out.insert(out.end(), tiles, tiles + tiles_size);
    return out;
}

} // namespace nxrt::vp9
