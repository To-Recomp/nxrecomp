// VP9 frame header composition for NVDEC. The Tegra video decoder takes a *parsed* frame: the application hands it the
// header fields (picture info), the already updated probability tables and only the tile data of the compressed frame.
// A software decoder wants the frame as it is stored in a .webm file, so this module writes the uncompressed header and
// the compressed header (probability deltas against the frame context the decoder holds) back. Written from the VP9
// bitstream specification (sections 6.2 uncompressed header, 6.3 compressed header, 9.2 boolean encoder inverse).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nxrt::vp9 {

// Probabilities as libvpx's FRAME_CONTEXT orders them (the subset a compressed header can carry).
struct Probs {
    std::array<uint8_t, 4 * 9> y_mode{};            // [4][9]
    std::array<uint8_t, 16 * 4> partition{};        // [16][4] (4th unused)
    std::array<uint8_t, 4 * 2 * 2 * 6 * 6 * 3> coef{};   // [tx 4][plane 2][ref 2][band 6][ctx 6][3]
    std::array<uint8_t, 8> switchable_interp{};     // [4][2]
    std::array<uint8_t, 7 * 4> inter_mode{};        // [7][4] (4th unused)
    std::array<uint8_t, 4> intra_inter{};
    std::array<uint8_t, 5> comp_inter{};
    std::array<uint8_t, 10> single_ref{};           // [5][2]
    std::array<uint8_t, 5> comp_ref{};
    std::array<uint8_t, 6> tx32{};                  // [2][3]
    std::array<uint8_t, 4> tx16{};                  // [2][2]
    std::array<uint8_t, 2> tx8{};                   // [2][1]
    std::array<uint8_t, 3> skip{};
    std::array<uint8_t, 3> joints{};
    std::array<uint8_t, 2> sign{};
    std::array<uint8_t, 20> classes{};              // [2][10]
    std::array<uint8_t, 2> class0{};
    std::array<uint8_t, 20> bits{};                 // [2][10]
    std::array<uint8_t, 12> class0_fr{};            // [2][2][3]
    std::array<uint8_t, 6> fr{};                    // [2][3]
    std::array<uint8_t, 2> class0_hp{};
    std::array<uint8_t, 2> hp{};
};

// The default probabilities a key frame resets the contexts to.
const Probs& default_probs();

struct Segmentation {
    bool enabled = false, update_map = false, temporal_update = false, abs_delta = false;
    uint8_t feature_enabled[8][4] = {};
    int16_t feature_data[8][4] = {};
    uint8_t tree_probs[7] = {255, 255, 255, 255, 255, 255, 255};
    uint8_t pred_probs[3] = {255, 255, 255};
};

// Everything one frame needs (host-independent: filled by the NVDEC front end).
struct Frame {
    bool key = false, intra_only = false, show = true, error_resilient = false, lossless = false, allow_hp = false;
    uint32_t width = 0, height = 0;
    int8_t sign_bias[4] = {};                        // index 1..3: LAST, GOLDEN, ALTREF
    int base_q = 0, y_dc = 0, uv_dc = 0, uv_ac = 0;
    int tx_mode = 0;                                 // 0..4 (4 = per block)
    int interp_filter = 0;                           // 0..3 filter type (EIGHTTAP, SMOOTH, SHARP, BILINEAR), 4 = switchable
    int reference_mode = 0;                          // 0 single, 1 compound, 2 select
    int log2_tile_cols = 0, log2_tile_rows = 0;
    int8_t ref_deltas[4] = {}, mode_deltas[2] = {};
    bool mode_ref_delta_enabled = false;
    int first_level = 0, sharpness = 0;
    Segmentation seg;
    Probs probs;                                     // the table the frame is decoded with
    uint8_t refresh_flags = 0;                       // slots the frame is stored into
    uint8_t ref_idx[3] = {};                         // slots of LAST, GOLDEN, ALTREF
};

// Keeps what the software decoder remembers between frames (frame contexts, loop filter deltas).
class Composer {
public:
    Composer();
    // Returns uncompressed header + compressed header + `tiles`.
    std::vector<uint8_t> compose(const Frame& f, const uint8_t* tiles, size_t tiles_size);
    // Motion vector probabilities of the last composed frame that the format cannot carry exactly (even values that changed).
    int lossy_mv_probs() const { return lossy_; }
private:
    std::array<Probs, 4> ctx_;
    int8_t lf_ref_[4] = {1, 0, -1, -1}, lf_mode_[2] = {0, 0};
    int lossy_ = 0;
};

// ---- pieces exposed for the tests ------------------------------------------------------------------------------
class BoolEncoder {
public:
    BoolEncoder();
    void put(bool bit, int prob);
    void literal(uint32_t v, int bits);               // MSB first, probability 128
    std::vector<uint8_t> finish();
private:
    std::vector<uint8_t> buf_;
    uint32_t low_ = 0, range_ = 255; int count_ = -24;
};
// Delta index d such that inv_remap_prob(d, old_prob) == new_prob.
int remap_prob_index(int new_prob, int old_prob);
// Spec inverse (decoder side), used by the tests.
int inv_remap_prob(int delta, int prob);

} // namespace nxrt::vp9
