#include "vpx.hpp"
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace nxrt {

const VpxApi& vpx_api() {
    static const VpxApi api = [] {
        VpxApi a;
        static const char* const names[] = {
#ifdef _WIN32
            "libvpx-1.dll", "libvpx-2.dll", "libvpx.dll", "vpx.dll",
#elif defined(__APPLE__)
            "libvpx.dylib",
#else
            "libvpx.so.12", "libvpx.so.11", "libvpx.so.10", "libvpx.so.9", "libvpx.so.8", "libvpx.so.7", "libvpx.so",
#endif
        };
        const char* env = std::getenv("NXRT_LIBVPX");                 // explicit path wins
#ifdef _WIN32
        HMODULE h = env ? LoadLibraryA(env) : nullptr;
        for (const char* n : names) if (!h) h = LoadLibraryA(n);
        auto sym = [&](const char* s) { return h ? reinterpret_cast<void*>(GetProcAddress(h, s)) : nullptr; };
#else
        void* h = env ? dlopen(env, RTLD_NOW) : nullptr;
        for (const char* n : names) if (!h) h = dlopen(n, RTLD_NOW);
        auto sym = [&](const char* s) { return h ? dlsym(h, s) : nullptr; };
#endif
        a.vp9_dx = reinterpret_cast<decltype(a.vp9_dx)>(sym("vpx_codec_vp9_dx"));
        a.dec_init_ver = reinterpret_cast<decltype(a.dec_init_ver)>(sym("vpx_codec_dec_init_ver"));
        a.decode = reinterpret_cast<decltype(a.decode)>(sym("vpx_codec_decode"));
        a.get_frame = reinterpret_cast<decltype(a.get_frame)>(sym("vpx_codec_get_frame"));
        a.destroy = reinterpret_cast<decltype(a.destroy)>(sym("vpx_codec_destroy"));
        a.error_detail = reinterpret_cast<decltype(a.error_detail)>(sym("vpx_codec_error_detail"));
        a.control = reinterpret_cast<decltype(a.control)>(sym("vpx_codec_control_"));
        a.ok = a.vp9_dx && a.dec_init_ver && a.decode && a.get_frame && a.destroy;
        return a;
    }();
    return api;
}

} // namespace nxrt
