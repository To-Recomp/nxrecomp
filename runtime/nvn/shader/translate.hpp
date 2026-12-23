// Maxwell (Tegra X1) shader binary -> GLSL 4.5. Input is what nvnProgramSetShaders receives: a GPU-code blob (shader program header
// followed by SASS) and the GLSLC control section. See docs/NVN.md for the supported subset and the reverse-engineered layouts.
#pragma once
#include "nxrt/nvn.hpp"

namespace nxrt::nvn {

// The default shader compiler of the run-time (Config::shader_compiler when empty).
bool translate_maxwell(const uint8_t* guest_mem, const ShaderSource& src, StageGlsl& out, std::string& error);

} // namespace nxrt::nvn

namespace nxrt::nvn {
// One line per 64-bit word of the shader code (pc, raw word, decoded form); for tools/debugging.
bool disassemble_maxwell(const uint8_t* guest_mem, const ShaderSource& src, std::string& out, std::string& error);
}
