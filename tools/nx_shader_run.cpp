// nx-shader-run: runs a dumped vertex + fragment shader pair (NXRT_NVN_SHADER_DUMP) in an offscreen OpenGL context with the uniform buffers and textures
// of a traced draw (NXRT_NVN_DRAW_TRACE prints the buffer words, NXRT_NVN_DUMP_RT writes the textures) and writes the result as PNG.
// It answers "does the translation of this shader compute what the game expects" without replaying the game: change one input, rerun in a second.
//
//   nx-shader-run --vs <hash.data> --fs <hash.data> --size WxH [--draw N] [--ubo vs|fs:INDEX:file.bin ...] [--tex UNIT:file.png ...] [--floats vs|fs:INDEX:f0,f1,...]
//                 -o out.png
//   --fs-glsl f  use this GLSL (an edited copy of what `nx-shader` prints) instead of the translation of --fs; the uniform buffer sizes still come from --fs
//   --vs-glsl f  the same for the vertex stage (hand-written: the varyings the fragment shader reads, `layout(location = N) out vec4 i_N`)
//   --draw N     vertex count of the draw (default 3: the fullscreen triangle the engines use for post-processing)
//   --ubo        raw bytes of a uniform buffer; --floats gives them as comma separated floats (missing words are zero)
//   --tex        RGBA8 PNG (as NXRT_NVN_DUMP_RT writes them), FILE.rgba@WxH (raw RGBA8) or FILE.rgba32f@WxH (raw floats, NXRT_NVN_DUMP_RT_FLOAT=1) bound to the texture unit the translated shader declares (`layout(binding = N)`: fragment shaders start at unit 16)
//   -o           the colour target, RGBA8, written bottom row first like NXRT_NVN_DUMP_RT; the centre pixel and the value range are printed
#include "../runtime/nvn/shader/translate.hpp"
#include "../runtime/nvn/gl_api.hpp"
#include "../runtime/nvn/gl_context.hpp"
#include "../runtime/nvn/png.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace nxrt::nvn;
using namespace nxrt::nvn::gl;

namespace {

bool slurp(const std::string& p, std::vector<uint8_t>& v) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    v.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool translate_pair(const std::string& data_path, StageGlsl& out, std::string& err) {
    std::string ctl_path = data_path.substr(0, data_path.rfind('.')) + ".ctl";
    std::vector<uint8_t> d, c;
    if (!slurp(data_path, d) || !slurp(ctl_path, c)) { err = "cannot read " + data_path + " / " + ctl_path; return false; }
    constexpr size_t kPad = 0x40000, kDataAt = 0x1000;
    size_t ctl_at = (kDataAt + d.size() + kPad + 0xFFF) & ~size_t(0xFFF);
    std::vector<uint8_t> mem(ctl_at + std::max<size_t>(c.size(), 0x878) + kPad, 0);
    std::memcpy(mem.data() + kDataAt, d.data(), d.size());
    std::memcpy(mem.data() + ctl_at, c.data(), c.size());
    ShaderSource src; src.data = kDataAt; src.control = ctl_at;
    return translate_maxwell(mem.data(), src, out, err);
}

struct Png { uint32_t w = 0, h = 0; std::vector<uint8_t> rgba; };
bool read_png(const std::string& path, Png& out);

} // namespace

int main(int argc, char** argv) {
    std::string vs_path, fs_path, fs_glsl, vs_glsl, out_path = "out.png";
    int W = 64, H = 64, count = 3;
    struct Buf { bool fragment; int index; std::vector<uint8_t> bytes; };
    std::vector<Buf> bufs;
    std::map<int, std::string> texs;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--vs") vs_path = next();
        else if (a == "--fs") fs_path = next();
        else if (a == "--fs-glsl") fs_glsl = next();
        else if (a == "--vs-glsl") vs_glsl = next();
        else if (a == "--size") std::sscanf(next().c_str(), "%dx%d", &W, &H);
        else if (a == "--draw") count = std::atoi(next().c_str());
        else if (a == "-o") out_path = next();
        else if (a == "--ubo" || a == "--floats") {
            std::string v = next(); size_t c1 = v.find(':'), c2 = v.find(':', c1 + 1);
            if (c1 == std::string::npos || c2 == std::string::npos) { std::fprintf(stderr, "bad %s argument\n", a.c_str()); return 2; }
            Buf b; b.fragment = v.substr(0, c1) == "fs"; b.index = std::atoi(v.substr(c1 + 1, c2 - c1 - 1).c_str());
            std::string rest = v.substr(c2 + 1);
            if (a == "--ubo") { if (!slurp(rest, b.bytes)) { std::fprintf(stderr, "cannot read %s\n", rest.c_str()); return 2; } }
            else { size_t p = 0; while (p <= rest.size()) { size_t q = rest.find(',', p); if (q == std::string::npos) q = rest.size(); float f = std::strtof(rest.substr(p, q - p).c_str(), nullptr); uint8_t t[4]; std::memcpy(t, &f, 4); b.bytes.insert(b.bytes.end(), t, t + 4); p = q + 1; } }
            bufs.push_back(std::move(b));
        } else if (a == "--tex") {
            std::string v = next(); size_t c = v.find(':');
            if (c == std::string::npos) { std::fprintf(stderr, "bad --tex argument\n"); return 2; }
            texs[std::atoi(v.substr(0, c).c_str())] = v.substr(c + 1);
        } else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
    }
    if (vs_path.empty() || fs_path.empty()) { std::fprintf(stderr, "usage: nx-shader-run --vs v.data --fs f.data --size WxH [--ubo|--floats vs|fs:N:...] [--tex UNIT:file.png] -o out.png\n"); return 2; }

    StageGlsl vs, fs; std::string err;
    if (!translate_pair(vs_path, vs, err)) { std::fprintf(stderr, "vertex shader: %s\n", err.c_str()); return 1; }
    if (!translate_pair(fs_path, fs, err)) { std::fprintf(stderr, "fragment shader: %s\n", err.c_str()); return 1; }

    if (!fs_glsl.empty()) { std::vector<uint8_t> g; if (!slurp(fs_glsl, g)) { std::fprintf(stderr, "cannot read %s\n", fs_glsl.c_str()); return 2; } fs.source.assign(g.begin(), g.end()); }   // a hand-edited copy of the translation (nx-shader prints it)
    if (!vs_glsl.empty()) { std::vector<uint8_t> g; if (!slurp(vs_glsl, g)) { std::fprintf(stderr, "cannot read %s\n", vs_glsl.c_str()); return 2; } vs.source.assign(g.begin(), g.end()); }   // e.g. a vertex shader that writes the varyings the fragment shader reads

    auto ctx = Context::create(err);
    if (!ctx) { std::fprintf(stderr, "no OpenGL 4.5 context: %s\n", err.c_str()); return 77; }
    ctx->make_current();
    Api gl;
    if (const char* miss = gl.load([&](const char* n) { return ctx->proc(n); })) { std::fprintf(stderr, "missing GL entry point %s\n", miss); return 77; }

    auto build = [&](GLenum type, const std::string& src, const char* what) -> GLuint {
        GLuint sh = gl.glCreateShader(type); const char* s = src.c_str();
        gl.glShaderSource(sh, 1, &s, nullptr); gl.glCompileShader(sh);
        GLint ok = 0; gl.glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) { char log[4096] = {}; gl.glGetShaderInfoLog(sh, sizeof log - 1, nullptr, log); std::fprintf(stderr, "%s shader does not compile:\n%s\n", what, log); std::exit(1); }
        return sh;
    };
    GLuint prog = gl.glCreateProgram();
    GLuint v = build(GL_VERTEX_SHADER, vs.source, "vertex"), f = build(GL_FRAGMENT_SHADER, fs.source, "fragment");
    gl.glAttachShader(prog, v); gl.glAttachShader(prog, f); gl.glLinkProgram(prog);
    GLint ok = 0; gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096] = {}; gl.glGetProgramInfoLog(prog, sizeof log - 1, nullptr, log); std::fprintf(stderr, "link error:\n%s\n", log); return 1; }

    GLuint vao = 0; gl.glCreateVertexArrays(1, &vao); gl.glBindVertexArray(vao);
    GLuint rt = 0, fbo = 0;
    gl.glCreateTextures(GL_TEXTURE_2D, 1, &rt); gl.glTextureStorage2D(rt, 1, GL_RGBA32F, W, H);
    gl.glCreateFramebuffers(1, &fbo); gl.glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, rt, 0);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo); { float vp[4] = {0, 0, float(W), float(H)}; gl.glViewportArrayv(0, 1, vp); }
    float zero[4] = {0, 0, 0, 0}; gl.glClearNamedFramebufferfv(fbo, GL_COLOR, 0, zero);

    // The fragment stage's uniform buffers use bindings 16 + index in the game's draw state; the translated GLSL declares the binding itself.
    for (const Buf& b : bufs) {
        const StageGlsl& s = b.fragment ? fs : vs;
        uint32_t words = b.index < 14 ? s.ubo_vec4[b.index] * 4u : 0;
        std::vector<uint8_t> bytes = b.bytes; bytes.resize(std::max<size_t>(bytes.size(), size_t(words) * 4), 0);
        GLuint ub = 0; gl.glCreateBuffers(1, &ub); gl.glNamedBufferStorage(ub, GLsizeiptr(bytes.size()), bytes.data(), 0);
        gl.glBindBufferRange(GL_UNIFORM_BUFFER, GLuint((b.fragment ? 16 : 0) + b.index), ub, 0, GLsizeiptr(bytes.size()));
    }
    { GLuint drv = 0; float z32[8] = {}; gl.glCreateBuffers(1, &drv); gl.glNamedBufferStorage(drv, sizeof z32, z32, 0); gl.glBindBufferRange(GL_UNIFORM_BUFFER, 35, drv, 0, sizeof z32); }   // the driver block of alpha-tested shaders: func 0 = always
    for (auto& [unit, path] : texs) {
        Png p; std::vector<float> fl;
        if (size_t at = path.rfind("@"); at != std::string::npos && path.find(".rgba32f") != std::string::npos) {     // FILE.rgba32f@WxH: raw RGBA32F (NXRT_NVN_DUMP_RT_FLOAT)
            unsigned w = 0, h = 0; std::sscanf(path.c_str() + at + 1, "%ux%u", &w, &h);
            std::vector<uint8_t> raw;
            if (!slurp(path.substr(0, at), raw) || raw.size() != size_t(w) * h * 16) { std::fprintf(stderr, "bad float texture %s\n", path.c_str()); return 2; }
            fl.resize(raw.size() / 4); std::memcpy(fl.data(), raw.data(), raw.size()); p.w = w; p.h = h;
        } else if (at != std::string::npos && path.find(".rgba") != std::string::npos) {      // FILE.rgba@WxH: raw RGBA8, row 0 first
            unsigned w = 0, h = 0; std::sscanf(path.c_str() + at + 1, "%ux%u", &w, &h);
            if (!slurp(path.substr(0, at), p.rgba) || p.rgba.size() != size_t(w) * h * 4) { std::fprintf(stderr, "bad raw texture %s\n", path.c_str()); return 2; }
            p.w = w; p.h = h;
        } else if (!read_png(path, p)) { std::fprintf(stderr, "cannot read PNG %s\n", path.c_str()); return 2; }
        GLuint t = 0; gl.glCreateTextures(GL_TEXTURE_2D, 1, &t); gl.glTextureStorage2D(t, 1, fl.empty() ? GL_RGBA8 : GL_RGBA32F, int(p.w), int(p.h));
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (fl.empty()) gl.glTextureSubImage2D(t, 0, 0, 0, int(p.w), int(p.h), GL_RGBA, GL_UNSIGNED_BYTE, p.rgba.data());
        else gl.glTextureSubImage2D(t, 0, 0, 0, int(p.w), int(p.h), GL_RGBA, GL_FLOAT, fl.data());
        gl.glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, GL_LINEAR); gl.glTextureParameteri(t, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTextureParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); gl.glTextureParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.glBindTextureUnit(GLuint(unit), t);
    }
    gl.glUseProgram(prog);
    gl.glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 0, count, 1, 0);
    gl.glFinish();
    std::vector<float> px(size_t(W) * H * 4);
    gl.glGetTextureImage(rt, 0, GL_RGBA, GL_FLOAT, GLsizei(px.size() * 4), px.data());
    std::vector<uint8_t> out(px.size());
    float lo[4] = {1e30f, 1e30f, 1e30f, 1e30f}, hi[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    for (size_t i = 0; i < px.size(); i++) {
        lo[i & 3] = std::min(lo[i & 3], px[i]); hi[i & 3] = std::max(hi[i & 3], px[i]);
        float c = std::min(1.f, std::max(0.f, px[i])); out[i] = uint8_t(c * 255.f + 0.5f);
    }
    write_png(out_path, uint32_t(W), uint32_t(H), out.data());
    size_t mid = (size_t(H / 2) * W + W / 2) * 4;
    std::printf("%s: %dx%d, centre %g %g %g %g, min %g %g %g %g, max %g %g %g %g\n", out_path.c_str(), W, H, double(px[mid]), double(px[mid + 1]), double(px[mid + 2]), double(px[mid + 3]),
                double(lo[0]), double(lo[1]), double(lo[2]), double(lo[3]), double(hi[0]), double(hi[1]), double(hi[2]), double(hi[3]));
    return 0;
}

// ---- a minimal PNG reader: 8-bit RGB/RGBA, non-interlaced, zlib via miniz-free inflate is not available, so stored (uncompressed) deflate blocks only ----
// The dumps written by write_png (png.cpp) use stored blocks, which is all this tool needs to read back.
namespace {
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
bool read_png(const std::string& path, Png& out) {
    std::vector<uint8_t> f;
    if (!slurp(path, f) || f.size() < 33 || std::memcmp(f.data(), "\x89PNG\r\n\x1a\n", 8)) return false;
    size_t pos = 8; std::vector<uint8_t> idat; int depth = 0, ctype = 0;
    while (pos + 12 <= f.size()) {
        uint32_t len = be32(&f[pos]); const uint8_t* t = &f[pos + 4]; const uint8_t* d = &f[pos + 8];
        if (!std::memcmp(t, "IHDR", 4)) { out.w = be32(d); out.h = be32(d + 4); depth = d[8]; ctype = d[9]; }
        else if (!std::memcmp(t, "IDAT", 4)) idat.insert(idat.end(), d, d + len);
        else if (!std::memcmp(t, "IEND", 4)) break;
        pos += 12 + len;
    }
    if (depth != 8 || (ctype != 6 && ctype != 2) || idat.size() < 6) return false;
    size_t bpp = ctype == 6 ? 4 : 3, stride = out.w * bpp + 1;
    std::vector<uint8_t> raw;
    size_t p = 2;                                                  // zlib header
    for (;;) {                                                     // stored blocks
        if (p + 5 > idat.size()) return false;
        uint8_t hdr = idat[p]; uint16_t n = uint16_t(idat[p + 1] | idat[p + 2] << 8);
        if ((hdr >> 1 & 3) != 0) return false;
        p += 5; if (p + n > idat.size()) return false;
        raw.insert(raw.end(), idat.begin() + long(p), idat.begin() + long(p + n)); p += n;
        if (hdr & 1) break;
    }
    if (raw.size() < stride * out.h) return false;
    out.rgba.assign(size_t(out.w) * out.h * 4, 255);
    std::vector<uint8_t> prev(out.w * bpp, 0), cur(out.w * bpp);
    for (uint32_t y = 0; y < out.h; y++) {
        const uint8_t* row = &raw[y * stride]; int ft = row[0];
        for (size_t i = 0; i < out.w * bpp; i++) {
            int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0, x = row[1 + i], r = 0;
            switch (ft) { case 0: r = x; break; case 1: r = x + a; break; case 2: r = x + b; break; case 3: r = x + ((a + b) >> 1); break;
                          case 4: { int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c); r = x + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c); break; } default: return false; }
            cur[i] = uint8_t(r);
        }
        for (uint32_t xx = 0; xx < out.w; xx++) for (size_t k = 0; k < bpp; k++) out.rgba[(size_t(y) * out.w + xx) * 4 + k] = cur[xx * bpp + k];
        prev = cur;
    }
    return true;
}
} // namespace
