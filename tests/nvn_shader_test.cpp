// Maxwell shader translation, end to end: hand-assembled SASS (encodings from the public Maxwell ISA tables) goes through nvnProgramSetShaders,
// is translated to GLSL and rendered; expected pixels are computed by hand. Skips (exit 77) without an OpenGL 4.5 context.
#include "nvn_harness.hpp"
#include "shader/translate.hpp"

using namespace nvt;

namespace {

// ---- a tiny Maxwell assembler -------------------------------------------------------------------------------------------------------------------
constexpr uint64_t PT = 7ull << 16;
uint64_t mov32i(int rd, uint32_t imm) { return 0x0100000000000000ull | (uint64_t(imm) << 20) | (0xFull << 12) | PT | uint64_t(rd); }
uint64_t movc(int rd, int bank, int word) { return 0x4C98000000000000ull | (0xFull << 39) | (uint64_t(bank) << 34) | (uint64_t(word) << 20) | PT | uint64_t(rd); }
uint64_t ald(int rd, int addr) { return 0xEFD8000000000000ull | (0xFFull << 39) | (uint64_t(addr) << 20) | (0xFFull << 8) | PT | uint64_t(rd); }
uint64_t ast(int addr, int rs) { return 0xEFF0000000000000ull | (0xFFull << 39) | (uint64_t(addr) << 20) | (0xFFull << 8) | PT | uint64_t(rs); }
uint64_t ipa(int rd, int addr, int op, int rb) { return 0xE000000000000000ull | (uint64_t(op) << 54) | (0xFFull << 39) | (uint64_t(addr) << 28) | (uint64_t(rb) << 20) | PT | (0xFFull << 8) | uint64_t(rd); }
uint64_t mufu(int rd, int ra, int op) { return 0x5080000000000000ull | (uint64_t(op) << 20) | (uint64_t(ra) << 8) | PT | uint64_t(rd); }
uint64_t fmul_r(int rd, int ra, int rb) { return 0x5C68000000000000ull | (uint64_t(rb) << 20) | (uint64_t(ra) << 8) | PT | uint64_t(rd); }
uint64_t texb(int rd, int ra, int rb, int mask) { return 0xDEB8000000000000ull | (uint64_t(2) << 28) | (uint64_t(mask) << 31) | (uint64_t(rb) << 20) | PT | (uint64_t(ra) << 8) | uint64_t(rd); }
uint64_t exit_() { return 0xE30000000007000Full; }
const uint64_t NOPSCHED = 0x001FC00FE2000000ull;     // scheduling word: not interpreted

// Lays the instructions out as the hardware stream: one scheduling word before every three instructions.
std::vector<uint64_t> stream(const std::vector<uint64_t>& insns) {
    std::vector<uint64_t> out;
    for (size_t i = 0; i < insns.size(); i++) { if (i % 3 == 0) out.push_back(NOPSCHED); out.push_back(insns[i]); }
    while (out.size() % 4) out.push_back(0);
    return out;
}

struct Shader { uint64_t data, control; };
// Guest-memory image of a shader: control section (magic, constant-data offset, SPH offset) + GPU code (prefix, 0x50-byte SPH, SASS, constants).
Shader build(Guest& g, uint32_t type, uint32_t stage, const std::vector<uint64_t>& insns, uint32_t omap_targets = 0, uint32_t imap0 = 0, std::vector<float> consts = {}) {
    uint64_t data = g.alloc(0x2000, 0x100), ctl = g.alloc(0x1000, 0x100);
    std::memset(g.h(data), 0, 0x2000); std::memset(g.h(ctl), 0, 0x1000);
    uint32_t* c = g.P<uint32_t>(ctl);
    c[0] = 0x98761234u; c[0x700 / 4] = 0x1000; c[0x708 / 4] = 0x30;
    uint32_t* sph = g.P<uint32_t>(data + 0x30);
    sph[0] = type | (3u << 5) | (stage << 10);
    sph[6] = imap0; sph[18] = omap_targets;
    std::vector<uint64_t> code = stream(insns);
    std::memcpy(g.h(data + 0x80), code.data(), code.size() * 8);
    for (size_t i = 0; i < consts.size(); i++) g.P<float>(data + 0x1000)[i] = consts[i];
    return {data, ctl};
}

void test_translate_errors(Guest& g) {
    // an opcode outside the implemented subset is reported by name together with a hash of the shader
    Shader s = build(g, 1, 1, {0x5C10000000070000ull /* IADD R0, R0, R0 */, exit_()});
    StageGlsl out; std::string err;
    CHECK(!translate_maxwell(g.c.mem, {s.data, s.control}, out, err));
    CHECK(err.find("Iadd") != std::string::npos);
    CHECK(err.find("shader hash") != std::string::npos);
    // a control section without the GLSLC magic is rejected
    Shader bad = build(g, 1, 1, {exit_()});
    *g.P<uint32_t>(bad.control) = 0;
    CHECK(!translate_maxwell(g.c.mem, {bad.data, bad.control}, out, err));
    CHECK(err.find("magic") != std::string::npos);
}

} // namespace

int main() {
    std::string why;
    if (!gpu_available(why)) { std::printf("SKIP: no OpenGL 4.5 context (%s)\n", why.c_str()); return 77; }
    Guest g(nullptr);
    test_translate_errors(g);
    Rig r(g);
    constexpr int W = 32, H = 32;
    uint64_t rt = r.texture(NVN_TEXTURE_TARGET_2D, W, H, 1, NVN_FORMAT_RGBA8);

    // vertex shader: position (attribute 0: a[0x80], a[0x84]), colour (attribute 1: a[0x90..0x9c]) -> o_0, uv (attribute 2: a[0xa0], a[0xa4]) -> o_1
    Shader vs = build(g, 1, 1, {
        ald(0, 0x80), ald(1, 0x84), ald(2, 0x90), ald(3, 0x94), ald(4, 0x98), ald(5, 0x9c), ald(8, 0xa0), ald(9, 0xa4),
        mov32i(6, 0), mov32i(7, 0x3f800000),
        ast(0x70, 0), ast(0x74, 1), ast(0x78, 6), ast(0x7c, 7),
        ast(0x80, 2), ast(0x84, 3), ast(0x88, 4), ast(0x8c, 5),
        ast(0x90, 8), ast(0x94, 9),
        exit_()});
    // fragment shader A: perspective-correct colour (IPA of attribute 0 scaled by 1/w, the way the compiler emits it)
    Shader fs_col = build(g, 2, 5, {
        ipa(8, 0x7c, 0, 255), mufu(8, 8, 4),
        ipa(0, 0x80, 1, 8), ipa(1, 0x84, 1, 8), ipa(2, 0x88, 1, 8), ipa(3, 0x8c, 1, 8),
        exit_()}, 0xF, 0xAA);
    // fragment shader B: texture sample through the c[2] handle table (binding 3 -> word 8 + 2 * 3), coordinates from attribute 1
    Shader fs_tex = build(g, 2, 5, {
        movc(10, 2, 14),
        ipa(8, 0x7c, 0, 255), mufu(8, 8, 4),
        ipa(4, 0x90, 1, 8), ipa(5, 0x94, 1, 8),
        texb(0, 4, 10, 0xF),
        exit_()}, 0xF, 0xAA00);
    // fragment shader C: constant-buffer colour (c[3] = uniform buffer 0 of the stage) scaled by a shader constant c[1][0] = 0.5
    Shader fs_cb = build(g, 2, 5, {
        movc(8, 1, 0),
        movc(0, 3, 0), movc(1, 3, 1), movc(2, 3, 2), movc(3, 3, 3),
        fmul_r(0, 0, 8), fmul_r(1, 1, 8), fmul_r(2, 2, 8),
        exit_()}, 0xF, 0, {0.5f});

    uint64_t pvs = r.program(vs.data, vs.control), pcol = r.program(fs_col.data, fs_col.control), ptex = r.program(fs_tex.data, fs_tex.control), pcb = r.program(fs_cb.data, fs_cb.control);

    // vertex data: position, colour, uv. One triangle covering the viewport, all vertices (0.2, 0.4, 0.6, 1.0)
    struct V { float x, y, r, g, b, a, u, v; };
    V tri[3] = {{-1, -1, .2f, .4f, .6f, 1, 0, 0}, {3, -1, .2f, .4f, .6f, 1, 2, 0}, {-1, 3, .2f, .4f, .6f, 1, 0, 2}};
    uint64_t vb = r.buffer(tri, sizeof tri);
    uint64_t attrs = g.alloc(12), stream = g.alloc(8), ds = g.alloc(8);
    g.call("nvnVertexAttribStateSetDefaults", {attrs});     g.call("nvnVertexAttribStateSetFormat", {attrs, NVN_FORMAT_RG32F, 0});
    g.call("nvnVertexAttribStateSetDefaults", {attrs + 4}); g.call("nvnVertexAttribStateSetFormat", {attrs + 4, NVN_FORMAT_RGBA32F, 8});
    g.call("nvnVertexAttribStateSetDefaults", {attrs + 8}); g.call("nvnVertexAttribStateSetFormat", {attrs + 8, NVN_FORMAT_RG32F, 24});
    for (int i = 0; i < 3; i++) g.call("nvnVertexAttribStateSetStreamIndex", {attrs + 4u * uint64_t(i), 0});
    g.call("nvnVertexStreamStateSetDefaults", {stream}); g.call("nvnVertexStreamStateSetStride", {stream, sizeof(V)});
    g.call("nvnDepthStencilStateSetDefaults", {ds}); g.call("nvnDepthStencilStateSetDepthTestEnable", {ds, 0});

    auto draw = [&](uint64_t pfs, const std::function<void()>& extra) {
        uint64_t clr = g.alloc(16); float z[4] = {0, 0, 0, 1}; std::memcpy(g.h(clr), z, 16);
        g.call("nvnCommandBufferBeginRecording", {r.cb});
        r.set_rt(rt);
        g.call("nvnCommandBufferSetScissor", {r.cb, 0, 0, W, H}); g.call("nvnCommandBufferSetViewport", {r.cb, 0, 0, W, H});
        g.call("nvnCommandBufferClearColor", {r.cb, 0, clr, 0xF});
        g.call("nvnCommandBufferBindDepthStencilState", {r.cb, ds});
        g.call("nvnCommandBufferBindVertexAttribState", {r.cb, 3, attrs}); g.call("nvnCommandBufferBindVertexStreamState", {r.cb, 1, stream});
        g.call("nvnCommandBufferBindVertexBuffer", {r.cb, 0, r.addr(vb), sizeof tri});
        g.call("nvnCommandBufferBindProgram", {r.cb, pvs, 1}); g.call("nvnCommandBufferBindProgram", {r.cb, pfs, 2});
        extra();
        g.call("nvnCommandBufferDrawArrays", {r.cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3});
        r.submit(g.call("nvnCommandBufferEndRecording", {r.cb}));
        return r.read(rt, W, H);
    };

    // A: interpolated colour 0.2 / 0.4 / 0.6 / 1.0 -> 51 / 102 / 153 / 255
    auto img = draw(pcol, [] {});
    CHECK(near4(px(img, W, 3, 3), {51, 102, 153, 255})); CHECK(near4(px(img, W, 28, 20), {51, 102, 153, 255}));

    // C: uniform colour (1.0, 0.8, 0.4, 1.0) * 0.5 on rgb -> 128 (127.5), 102, 51, alpha 255
    float color[4] = {1.0f, 0.8f, 0.4f, 1.0f};
    uint64_t ub = r.buffer(color, 16);
    img = draw(pcb, [&] { g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ub), 16}); });
    CHECK(near4(px(img, W, 10, 10), {128, 102, 51, 255}));

    // fixed-function alpha test (colour state GREATER, reference 0.5): alpha 1.0 passes, alpha 0.4 is discarded and leaves the black clear colour
    {
        uint64_t cs = g.alloc(4), cs0 = g.alloc(4);
        g.call("nvnColorStateSetDefaults", {cs}); g.call("nvnColorStateSetAlphaTest", {cs, NVN_ALPHA_FUNC_GREATER}); g.call("nvnColorStateSetDefaults", {cs0});
        auto alpha_draw = [&](float a) {
            float col[4] = {1.0f, 0.8f, 0.4f, a}; std::memcpy(g.h(r.pmem + (r.addr(ub) - r.pmem)), col, 16);
            return draw(pcb, [&] {
                g.call("nvnCommandBufferBindUniformBuffer", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 0, r.addr(ub), 16});
                g.call("nvnCommandBufferBindColorState", {r.cb, cs}); g.call("nvnCommandBufferSetAlphaRef", {r.cb}, {0.5f});
            });
        };
        auto passed = alpha_draw(1.0f);
        CHECK(near4(px(passed, W, 10, 10), {128, 102, 51, 255}));
        auto rejected = alpha_draw(0.4f);
        CHECK(near4(px(rejected, W, 10, 10), {0, 0, 0, 255}));
        draw(pcb, [&] { g.call("nvnCommandBufferBindColorState", {r.cb, cs0}); });                     // back to the default state
    }

    // B: texture 2x2 through the handle table; uv = (0..2): REPEAT wrap, nearest -> the quadrant colours repeat every uv unit
    uint64_t tex = r.texture(NVN_TEXTURE_TARGET_2D, 2, 2, 1, NVN_FORMAT_RGBA8);
    uint8_t texels[16] = {255, 0, 0, 255,  0, 255, 0, 255,  0, 0, 255, 255,  255, 255, 255, 255};
    uint64_t td = g.alloc(16), reg = g.alloc(24); std::memcpy(g.h(td), texels, 16);
    int32_t rg[6] = {0, 0, 0, 2, 2, 1}; std::memcpy(g.h(reg), rg, 24);
    g.call("nvnTextureWriteTexels", {tex, 0, reg, td});
    uint64_t sbld = g.alloc(kSizeSamplerBuilder), samp = g.alloc(kSizeSampler);
    g.call("nvnSamplerBuilderSetDevice", {sbld, r.dev}); g.call("nvnSamplerBuilderSetDefaults", {sbld});
    g.call("nvnSamplerBuilderSetMinMagFilter", {sbld, NVN_MIN_FILTER_NEAREST, NVN_MAG_FILTER_NEAREST});
    CHECK_EQ(g.call("nvnSamplerInitialize", {samp, sbld}), 1ull);
    uint64_t tpool = g.alloc(kSizeTexturePool), spool = g.alloc(kSizeSamplerPool);
    CHECK_EQ(g.call("nvnTexturePoolInitialize", {tpool, r.pool, r.pool_alloc(0x1000), 64}), 1ull);
    CHECK_EQ(g.call("nvnSamplerPoolInitialize", {spool, r.pool, r.pool_alloc(0x1000), 8}), 1ull);
    g.call("nvnTexturePoolRegisterTexture", {tpool, 7, tex, 0}); g.call("nvnSamplerPoolRegisterSampler", {spool, 2, samp});
    uint64_t handle = g.call("nvnDeviceGetTextureHandle", {r.dev, 7, 2});
    img = draw(ptex, [&] {
        g.call("nvnCommandBufferSetTexturePool", {r.cb, tpool}); g.call("nvnCommandBufferSetSamplerPool", {r.cb, spool});
        g.call("nvnCommandBufferBindTexture", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 3, handle});
    });
    // pixel (x, y) of a 32x32 target covers uv ~ ((x + .5) * 2/32 ... ) over the oversized triangle: u = 2 * (x+.5)/32 * ... : the triangle spans uv 0..2 over clip -1..3, i.e. u = (ndc.x + 1) / 2
    // ndc.x = (x + 0.5) / 16 - 1  ->  u = (x + 0.5) / 32.  With the upper-left origin, v grows with the row index like u grows with the column: v = (31.5 - y)/32?  (NDC y = +1 is row 0)
    // so u = (x+.5)/32, v = (31 - y + .5)/32 is *not* used here: attribute v = (ndc.y + 1) / 2 and ndc.y = 1 - (y + .5) / 16 -> v = 1 - (y + .5) / 32.
    // texel = (u < .5 ? 0 : 1, v < .5 ? 0 : 1): column < 16 -> left, row >= 16 -> v < .5 -> row 0 of the texture
    CHECK(near4(px(img, W, 4, 28), {255, 0, 0, 255}));        // u < .5, v < .5 -> texel (0,0) red
    CHECK(near4(px(img, W, 28, 28), {0, 255, 0, 255}));       // u > .5, v < .5 -> texel (1,0) green
    CHECK(near4(px(img, W, 4, 4), {0, 0, 255, 255}));         // u < .5, v > .5 -> texel (0,1) blue
    CHECK(near4(px(img, W, 28, 4), {255, 255, 255, 255}));    // texel (1,1) white

    // a handle naming an unregistered descriptor must not crash the draw
    uint64_t missing = g.call("nvnDeviceGetTextureHandle", {r.dev, 9, 2});     // descriptor 9 was never registered
    img = draw(ptex, [&] { g.call("nvnCommandBufferBindTexture", {r.cb, NVN_SHADER_STAGE_FRAGMENT, 3, missing}); });
    CHECK(near4(px(img, W, 4, 4), {0, 0, 0, 255}));        // an incomplete texture samples as (0,0,0,1)
    return g_failures ? 1 : (std::puts("ok"), 0);
}
