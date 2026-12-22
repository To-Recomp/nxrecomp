// NSO0 executable module: parse a plain (already extracted) file into its three segments.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt {

struct NsoSegment {
    uint32_t mem_offset = 0;           // offset from the module base
    std::vector<uint8_t> data;         // decompressed bytes (size = decompressed size)
};

struct Nso {
    NsoSegment text, rodata, data;
    uint32_t bss_size = 0;
    uint8_t build_id[32] = {};
    // Located from the first instruction words: MOD0 offset sits at text offset 4.
    uint32_t mod0_offset = 0;          // module-relative; 0 if absent
    // Dynamic symbol/string table ranges inside rodata (module-relative offsets), 0 if absent.
    uint32_t dynsym_offset = 0, dynsym_size = 0, dynstr_offset = 0, dynstr_size = 0;
    uint32_t image_size() const;       // end of data + bss, page aligned
};

// Parse NSO bytes. Returns false and sets `error` on malformed input. LZ4 block decompression is
// implemented here (no external dependency).
bool parse_nso(const std::vector<uint8_t>& file, Nso& out, std::string& error);
bool read_nso(const std::string& path, Nso& out, std::string& error);

// NRO0 relocatable module (a plugin the game loads with nn::ro): header at 0x0-0x80 inside the text segment, segments contiguous (file offset ==
// module offset), uncompressed. Fills the same structure as an NSO: build_id (32 bytes at 0x40), bss_size, mod0_offset.
bool parse_nro(const std::vector<uint8_t>& file, Nso& out, std::string& error);
bool read_nro(const std::string& path, Nso& out, std::string& error);

// Decompress one LZ4 block into exactly `usize` bytes.
bool lz4_block_decompress(const uint8_t* src, size_t ssize, uint8_t* dst, size_t usize);

// A module placed in guest memory.
struct LoadedModule {
    std::string name;
    uint64_t base = 0;
    Nso nso;
};

// Lay the modules out the way Horizon's process loader does: first at `first_base`, each next one
// after the previous image (including BSS) rounded up to 0x1000... plus nothing else. Order is the
// order given (rtld, main, subsdk*, sdk). Fills `base`.
void layout_modules(std::vector<LoadedModule>& mods, uint64_t first_base = 0x8000000ull);

} // namespace nxrt
