// Virtual RomFS image computed at run time from the player's romfs folder.
//
// The Nintendo SDK parses the RomFS binary format itself on top of an IStorage (nn::fs::MountRom
// reads the header and hash tables with plain reads), so the content storage must look like a real
// RomFS image. The image is synthesised here: header, directory/file hash tables and metadata are
// built in memory; file data is read from the host files on demand and never copied.
//
// Layout (all little endian):
//   0x00 header { u64 header_size=0x50, {u64 off,size} dir_hash, dir_meta, file_hash, file_meta, u64 data_off }
//   dir entry : u32 parent, sibling, child_dir, child_file, next_hash, name_len; name (padded to 4)
//   file entry: u32 parent, sibling; u64 data_off, data_size; u32 next_hash, name_len; name (padded to 4)
//   hash(parent, name) = fold over bytes: h = (h >> 5 | h << 27) ^ c, starting at parent ^ 123456789
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace nxrt {

class RomFsImage {
public:
    ~RomFsImage();
    bool build(const std::filesystem::path& root, std::string& err);
    uint64_t size() const { return total_; }
    // Read up to n bytes at `offset` (short only at the end of the image). Returns bytes read.
    size_t read(uint64_t offset, void* dst, size_t n);
    // Name of the file (or 'metadata') containing the image offset, for diagnostics.
    std::string describe(uint64_t offset) const;
    // Compare bytes returned for [offset, offset+n) with the host files (fresh stream per file, independent of read()).
    // Returns an empty string when every file byte matches (metadata and padding are not compared), else a description.
    std::string verify(uint64_t offset, const void* data, size_t n) const;
    size_t file_count() const { return files_.size(); }
    static uint32_t table_size(uint32_t entries);   // number of hash buckets for `entries` entries
    static uint32_t hash(uint32_t parent, const char* name, size_t len);
private:
    struct File { std::filesystem::path path; uint64_t off, size; };
    // (declaration order matters for describe)
    std::vector<uint8_t> meta_;     // everything before the data area
    std::vector<File> files_;       // ordered by data offset
    uint64_t data_off_ = 0, total_ = 0;
    std::mutex mtx_;
    std::FILE* cur_ = nullptr; size_t cur_idx_ = size_t(-1);
};

} // namespace nxrt
