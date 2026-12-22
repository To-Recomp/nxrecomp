#pragma once
#include <cstdint>
#include <string>
namespace nxrt::nvn {
// Writes an RGBA8 image (first row at the top) as an uncompressed PNG. Returns false when the file cannot be written.
bool write_png(const std::string& path, uint32_t w, uint32_t h, const uint8_t* rgba);
}
