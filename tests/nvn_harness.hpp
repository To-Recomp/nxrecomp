// Shared harness of the NVN tests: a fake guest process whose "game code" calls the NVN host functions through the same guest-callable
// function table the real game uses.
#pragma once
#include "fixture.hpp"
#include "nxrt/nvn.hpp"
#include "nxrt/rt.hpp"
#include "nvn_state.hpp"
#include <array>
#include <cmath>
#include <cstring>

namespace nvt {
using namespace nxt;
using namespace nxrt;
using namespace nxrt::nvn;

struct Guest {
    Fix f;
    Ctx c{};
    uint64_t bump = 0;
    Nvn* n = nullptr;
    GeneratedExport exp[1] = {{"nvnBootstrapLoader", 0x1000}};
    GeneratedProgram prog{0, nullptr, 1, exp, 0};
    std::vector<uint8_t> frame_px; uint32_t fw = 0, fh = 0; int frames = 0;
    struct Cap : Presenter {
        Guest* g; explicit Cap(Guest* g_) : g(g_) {}
        void present(const Frame& fr) override { g->fw = fr.width; g->fh = fr.height; g->frame_px.assign(fr.rgba, fr.rgba + size_t(fr.width) * fr.height * 4); g->frames++; }
    };

    explicit Guest(ShaderCompiler comp) {
        bump = f.heap(0x800000);
        c.mem = f.p->mem.base(); c.rt = f.tmain;
        Config cfg; cfg.shader_compiler = std::move(comp); cfg.presenter = std::make_shared<Cap>(this);
        std::string err;
        if (!install(*f.p, prog, std::move(cfg), err)) { std::fprintf(stderr, "install: %s\n", err.c_str()); std::exit(2); }
        n = &f.p->ext<Nvn>("nvn");
    }
    uint64_t alloc(uint64_t size, uint64_t align = 0x1000) { bump = (bump + align - 1) & ~(align - 1); uint64_t a = bump; bump += size; return a; }
    uint8_t* h(uint64_t a) { return c.mem + a; }
    template <class T> T* P(uint64_t a) { return reinterpret_cast<T*>(c.mem + a); }
    uint64_t str(const char* s) { uint64_t a = alloc(std::strlen(s) + 1, 8); std::strcpy(reinterpret_cast<char*>(h(a)), s); return a; }
    uint64_t call(const char* name, std::initializer_list<uint64_t> xs = {}, std::initializer_list<float> fs = {}) {
        uint64_t a = n->proc_address(name);
        if (!a) { std::fprintf(stderr, "no NVN function %s\n", name); g_failures++; return 0; }
        std::memset(c.x, 0, sizeof c.x);
        int i = 0; for (uint64_t x : xs) c.x[i++] = x;
        i = 0; for (float x : fs) { c.v[i].u64[0] = 0; c.v[i].f32[0] = x; i++; }
        nxrt_dispatch(c, a);
        return c.x[0];
    }
};


// A device with one memory pool, one queue and one command buffer, and the object factories the rendering tests need.
struct Rig {
    Guest& g; uint64_t dev = 0, pool = 0, pmem = 0, poff = 0, queue = 0, cb = 0;
    explicit Rig(Guest& g_, uint64_t pool_size = 0x400000) : g(g_) {
        dev = g.alloc(kSizeDevice); uint64_t db = g.alloc(kSizeDeviceBuilder);
        g.call("nvnDeviceBuilderSetDefaults", {db});
        CHECK_EQ(g.call("nvnDeviceInitialize", {dev, db}), 1ull);
        g.call("nvnDeviceSetWindowOriginMode", {dev, NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT});
        uint64_t mpb = g.alloc(kSizeMemoryPoolBuilder); pool = g.alloc(kSizeMemoryPool); pmem = g.alloc(pool_size);
        g.call("nvnMemoryPoolBuilderSetDevice", {mpb, dev}); g.call("nvnMemoryPoolBuilderSetDefaults", {mpb});
        g.call("nvnMemoryPoolBuilderSetStorage", {mpb, pmem, pool_size});
        CHECK_EQ(g.call("nvnMemoryPoolInitialize", {pool, mpb}), 1ull);
        uint64_t qb = g.alloc(kSizeQueueBuilder); queue = g.alloc(kSizeQueue); cb = g.alloc(kSizeCommandBuffer);
        g.call("nvnQueueBuilderSetDevice", {qb, dev}); g.call("nvnQueueBuilderSetDefaults", {qb});
        CHECK_EQ(g.call("nvnQueueInitialize", {queue, qb}), 1ull);
        CHECK_EQ(g.call("nvnCommandBufferInitialize", {cb, dev}), 1ull);
    }
    uint64_t pool_alloc(uint64_t size) { uint64_t o = poff; poff += (size + 0xFFF) & ~0xFFFull; return o; }
    uint64_t texture(uint32_t target, int w, int h, int d, uint32_t fmt, int levels = 1, uint32_t flags = 0) {
        uint64_t b = g.alloc(kSizeTextureBuilder), t = g.alloc(kSizeTexture);
        g.call("nvnTextureBuilderSetDevice", {b, dev}); g.call("nvnTextureBuilderSetDefaults", {b});
        g.call("nvnTextureBuilderSetTarget", {b, target}); g.call("nvnTextureBuilderSetWidth", {b, uint64_t(w)}); g.call("nvnTextureBuilderSetHeight", {b, uint64_t(h)});
        g.call("nvnTextureBuilderSetDepth", {b, uint64_t(d)}); g.call("nvnTextureBuilderSetFormat", {b, fmt}); g.call("nvnTextureBuilderSetLevels", {b, uint64_t(levels)});
        g.call("nvnTextureBuilderSetFlags", {b, flags});
        uint64_t sz = g.call("nvnTextureBuilderGetStorageSize", {b});
        g.call("nvnTextureBuilderSetStorage", {b, pool, pool_alloc(sz)});
        CHECK_EQ(g.call("nvnTextureInitialize", {t, b}), 1ull);
        return t;
    }
    uint64_t buffer(const void* data, uint64_t size) {
        uint64_t b = g.alloc(kSizeBufferBuilder), buf = g.alloc(kSizeBuffer), off = pool_alloc(size);
        g.call("nvnBufferBuilderSetDevice", {b, dev}); g.call("nvnBufferBuilderSetDefaults", {b}); g.call("nvnBufferBuilderSetStorage", {b, pool, off, size});
        CHECK_EQ(g.call("nvnBufferInitialize", {buf, b}), 1ull);
        std::memcpy(g.h(pmem + off), data, size);
        return buf;
    }
    uint64_t addr(uint64_t buf) { return g.call("nvnBufferGetAddress", {buf}); }
    // One program per stage, as the game does it: nvnProgramSetShaders(1, {data, control}).
    uint64_t program(uint64_t data, uint64_t control) {
        uint64_t pr = g.alloc(kSizeProgram), sd = g.alloc(16);
        CHECK_EQ(g.call("nvnProgramInitialize", {pr, dev}), 1ull);
        g.P<uint64_t>(sd)[0] = data; g.P<uint64_t>(sd)[1] = control;
        CHECK_EQ(g.call("nvnProgramSetShaders", {pr, 1, sd}), 1ull);
        return pr;
    }
    void submit(uint64_t handle) {
        uint64_t hp = g.alloc(8); *g.P<uint64_t>(hp) = handle;
        g.call("nvnQueueSubmitCommands", {queue, 1, hp}); g.call("nvnQueueFinish", {queue});
    }
    std::vector<uint8_t> read(uint64_t tex, int w, int h) {
        uint64_t reg = g.alloc(24), dst = g.alloc(uint64_t(w) * uint64_t(h) * 4);
        int32_t r[6] = {0, 0, 0, w, h, 1}; std::memcpy(g.h(reg), r, 24);
        g.call("nvnTextureReadTexels", {tex, 0, reg, dst});
        return std::vector<uint8_t>(g.h(dst), g.h(dst) + size_t(w) * size_t(h) * 4);
    }
    void set_rt(uint64_t tex) { uint64_t arr = g.alloc(8); *g.P<uint64_t>(arr) = tex; g.call("nvnCommandBufferSetRenderTargets", {cb, 1, arr, 0, 0, 0}); }
};
inline std::array<int, 4> px(const std::vector<uint8_t>& v, int w, int x, int y) { const uint8_t* p = &v[(size_t(y) * size_t(w) + size_t(x)) * 4]; return {p[0], p[1], p[2], p[3]}; }
inline bool near4(std::array<int, 4> a, std::array<int, 4> b, int tol = 1) { for (int i = 0; i < 4; i++) if (std::abs(a[i] - b[i]) > tol) return false; return true; }

} // namespace nvt
