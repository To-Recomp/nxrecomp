#include <cstdlib>
#include "gl_context.hpp"
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
namespace nxrt::nvn::gl {
namespace {
class WglContext final : public Context {
public:
    ~WglContext() override {
        if (ctx) { wglMakeCurrent(nullptr, nullptr); wglDeleteContext(ctx); }
        if (dc) ReleaseDC(wnd, dc);
        if (wnd) DestroyWindow(wnd);
    }
    bool init(std::string& err) {
        lib = LoadLibraryA("opengl32.dll");
        if (!lib) { err = "opengl32.dll not found"; return false; }
        WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "nxrt_nvn_gl";
        RegisterClassA(&wc);
        wnd = CreateWindowA("nxrt_nvn_gl", "nvn", WS_OVERLAPPED, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
        if (!wnd) { err = "cannot create the hidden GL window"; return false; }
        dc = GetDC(wnd);
        PIXELFORMATDESCRIPTOR pfd{}; pfd.nSize = sizeof pfd; pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL; pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32; pfd.cDepthBits = 24;
        int pf = ChoosePixelFormat(dc, &pfd);
        if (!pf || !SetPixelFormat(dc, pf, &pfd)) { err = "no pixel format for the hidden GL window"; return false; }
        HGLRC tmp = wglCreateContext(dc);
        if (!tmp || !wglMakeCurrent(dc, tmp)) { err = "wglCreateContext failed"; return false; }
        using CreateAttribs = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
        auto create = reinterpret_cast<CreateAttribs>(wglGetProcAddress("wglCreateContextAttribsARB"));
        if (!create) { wglMakeCurrent(nullptr, nullptr); wglDeleteContext(tmp); err = "WGL_ARB_create_context missing"; return false; }
        const int attribs[] = {0x2091, 4, 0x2092, 5, 0x9126, 1, 0};   // major 4, minor 5, core profile
        ctx = create(dc, nullptr, attribs);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(tmp);
        if (!ctx) { err = "the driver offers no OpenGL 4.5 core context"; return false; }
        return true;
    }
    bool make_current() override { return wglMakeCurrent(dc, ctx) != 0; }
    void release() override { wglMakeCurrent(nullptr, nullptr); }
    void* proc(const char* n) override {
        void* p = reinterpret_cast<void*>(wglGetProcAddress(n));
        if (!p || p == reinterpret_cast<void*>(1) || p == reinterpret_cast<void*>(2) || p == reinterpret_cast<void*>(3) || p == reinterpret_cast<void*>(-1))
            p = reinterpret_cast<void*>(GetProcAddress(lib, n));
        return p;
    }
    HMODULE lib = nullptr; HWND wnd = nullptr; HDC dc = nullptr; HGLRC ctx = nullptr;
};
} // namespace
std::unique_ptr<Context> Context::create(std::string& err) {
    auto c = std::make_unique<WglContext>();
    if (!c->init(err)) return nullptr;
    return c;
}
} // namespace nxrt::nvn::gl

#else  // ---- EGL through dlopen: no EGL headers or link dependency -------------------------------------------------------------
#include <dlfcn.h>
namespace nxrt::nvn::gl {
namespace {
using EGLDisplay = void*; using EGLConfig = void*; using EGLContext = void*; using EGLSurface = void*; using EGLint = int; using EGLBoolean = unsigned; using EGLenum = unsigned;
constexpr EGLint EGL_NONE = 0x3038, EGL_SURFACE_TYPE = 0x3033, EGL_PBUFFER_BIT = 1, EGL_RENDERABLE_TYPE = 0x3040, EGL_OPENGL_BIT = 8,
    EGL_CONTEXT_MAJOR_VERSION = 0x3098, EGL_CONTEXT_MINOR_VERSION = 0x30FB, EGL_CONTEXT_OPENGL_PROFILE_MASK = 0x30FD, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT = 1,
    EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056;
constexpr EGLenum EGL_OPENGL_API = 0x30A2, EGL_PLATFORM_SURFACELESS_MESA = 0x31DD;

class EglContext final : public Context {
public:
    ~EglContext() override {
        if (dpy && fMakeCurrent) fMakeCurrent(dpy, nullptr, nullptr, nullptr);
        if (ctx) fDestroyContext(dpy, ctx);
        if (surf) fDestroySurface(dpy, surf);
        if (lib) dlclose(lib);
    }
    bool init(std::string& err) {
        for (const char* n : {"libEGL.so.1", "libEGL.so"}) { lib = dlopen(n, RTLD_NOW | RTLD_LOCAL); if (lib) break; }
        if (!lib) { err = "libEGL not found"; return false; }
        auto sym = [&](const char* n) { return dlsym(lib, n); };
        fGetProc = reinterpret_cast<void* (*)(const char*)>(sym("eglGetProcAddress"));
        auto getDisplay = reinterpret_cast<EGLDisplay (*)(void*)>(sym("eglGetDisplay"));
        auto getPlatformDisplay = reinterpret_cast<EGLDisplay (*)(EGLenum, void*, const void*)>(sym("eglGetPlatformDisplay"));
        auto initialize = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*)>(sym("eglInitialize"));
        auto bindApi = reinterpret_cast<EGLBoolean (*)(EGLenum)>(sym("eglBindAPI"));
        auto choose = reinterpret_cast<EGLBoolean (*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*)>(sym("eglChooseConfig"));
        auto create = reinterpret_cast<EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*)>(sym("eglCreateContext"));
        auto createPbuffer = reinterpret_cast<EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint*)>(sym("eglCreatePbufferSurface"));
        fMakeCurrent = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext)>(sym("eglMakeCurrent"));
        fDestroyContext = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLContext)>(sym("eglDestroyContext"));
        fDestroySurface = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(sym("eglDestroySurface"));
        if (!fGetProc || !getDisplay || !initialize || !bindApi || !choose || !create || !fMakeCurrent) { err = "libEGL lacks the EGL 1.4 entry points"; return false; }
        // Prefer the surfaceless platform (works without a display server), then whatever the default display is.
        EGLDisplay cand[2] = {getPlatformDisplay ? getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr) : nullptr, getDisplay(nullptr)};
        for (EGLDisplay d : cand) {
            if (!d) continue;
            EGLint maj = 0, min = 0;
            if (!initialize(d, &maj, &min)) continue;
            if (!bindApi(EGL_OPENGL_API)) continue;
            const EGLint cfgAttr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
            EGLConfig cfg = nullptr; EGLint n = 0;
            if (!choose(d, cfgAttr, &cfg, 1, &n) || n < 1) continue;
            const bool dbg = std::getenv("NXRT_NVN_GL_DEBUG") != nullptr;                      // debug context: GL reports the call that raised an error (see Gpu::loop)
            const EGLint ctxAttr[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                                      0x31B0 /* EGL_CONTEXT_OPENGL_DEBUG */, dbg ? 1 : 0, EGL_NONE};
            EGLContext c = create(d, cfg, nullptr, ctxAttr);
            if (!c) continue;
            dpy = d; ctx = c;
            if (fMakeCurrent(dpy, nullptr, nullptr, ctx)) { fMakeCurrent(dpy, nullptr, nullptr, nullptr); return true; }   // surfaceless
            if (createPbuffer) {
                const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
                surf = createPbuffer(dpy, cfg, pb);
                if (surf && fMakeCurrent(dpy, surf, surf, ctx)) { fMakeCurrent(dpy, nullptr, nullptr, nullptr); return true; }
            }
            fDestroyContext(dpy, ctx); ctx = nullptr; dpy = nullptr;
        }
        err = "EGL could not create an OpenGL 4.5 core context (no usable display/device)";
        return false;
    }
    bool make_current() override { return fMakeCurrent(dpy, surf, surf, ctx) != 0; }
    void release() override { fMakeCurrent(dpy, nullptr, nullptr, nullptr); }
    void* proc(const char* n) override { void* p = fGetProc(n); return p ? p : dlsym(lib, n); }
    void* lib = nullptr; EGLDisplay dpy = nullptr; EGLContext ctx = nullptr; EGLSurface surf = nullptr;
    void* (*fGetProc)(const char*) = nullptr;
    EGLBoolean (*fMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLBoolean (*fDestroyContext)(EGLDisplay, EGLContext) = nullptr;
    EGLBoolean (*fDestroySurface)(EGLDisplay, EGLSurface) = nullptr;
};
} // namespace
std::unique_ptr<Context> Context::create(std::string& err) {
    auto c = std::make_unique<EglContext>();
    if (!c->init(err)) return nullptr;
    return c;
}
} // namespace nxrt::nvn::gl
#endif
