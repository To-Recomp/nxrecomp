// An OpenGL 4.5 core context without a visible window: EGL (surfaceless, falling back to a pbuffer) on
// Linux/BSD, a hidden window with WGL on Windows. Frames reach the user's window as CPU pixels (see
// nxrt/nvn.hpp: Presenter), so no GL context is ever shared with a window system.
#pragma once
#include <memory>
#include <string>

namespace nxrt::nvn::gl {

class Context {
public:
    virtual ~Context() = default;
    virtual bool make_current() = 0;          // on the calling thread
    virtual void release() = 0;
    virtual void* proc(const char* name) = 0;
    // Creates a context; on failure returns null and describes why in `err` (no GL library, no device, version < 4.5...).
    static std::unique_ptr<Context> create(std::string& err);
};

} // namespace nxrt::nvn::gl
