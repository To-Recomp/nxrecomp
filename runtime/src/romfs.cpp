#include "nxrt/romfs.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>

namespace fs = std::filesystem;

namespace nxrt {

uint32_t RomFsImage::table_size(uint32_t n) {
    uint32_t c = n;
    if (c < 3) c = 3;
    else if (c < 19) c |= 1;
    else while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 || c % 17 == 0) c++;
    return c;
}
uint32_t RomFsImage::hash(uint32_t parent, const char* name, size_t len) {
    uint32_t h = parent ^ 123456789u;
    for (size_t i = 0; i < len; i++) { h = (h >> 5) | (h << 27); h ^= uint8_t(name[i]); }
    return h;
}

namespace {
struct Dir { std::string name; uint32_t parent_idx; std::vector<uint32_t> dirs, files; fs::path path; uint32_t off = 0; };
struct FileEnt { std::string name; uint32_t parent_idx; fs::path path; uint64_t size; uint64_t data_off = 0; uint32_t off = 0; };
void put32(std::vector<uint8_t>& v, size_t o, uint32_t x) { std::memcpy(&v[o], &x, 4); }
void put64(std::vector<uint8_t>& v, size_t o, uint64_t x) { std::memcpy(&v[o], &x, 8); }
std::string u8name(const fs::path& p) { auto s = p.filename().u8string(); return std::string(s.begin(), s.end()); }
int seek64(std::FILE* f, uint64_t off) {
#if defined(_WIN32)
    return _fseeki64(f, static_cast<long long>(off), SEEK_SET);
#else
    return fseeko(f, off_t(off), SEEK_SET);
#endif
}
size_t pad4(size_t n) { return (n + 3) & ~size_t(3); }
}

bool RomFsImage::build(const fs::path& root, std::string& err) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) { err = "romfs folder does not exist: " + root.string(); return false; }
    std::vector<Dir> dirs; std::vector<FileEnt> files;
    dirs.push_back(Dir{"", 0, {}, {}, root});
    // pre-order walk, entries of a directory sorted by name (byte order)
    struct Walker {
        std::vector<Dir>& dirs; std::vector<FileEnt>& files; std::string& err;
        bool walk(uint32_t di) {
            std::error_code ec;
            std::vector<std::pair<std::string, fs::directory_entry>> ents;
            for (auto& e : fs::directory_iterator(dirs[di].path, ec)) ents.emplace_back(u8name(e.path()), e);
            if (ec) { err = "cannot list " + dirs[di].path.string(); return false; }
            std::sort(ents.begin(), ents.end(), [](auto& a, auto& b) { return a.first < b.first; });
            for (auto& [name, e] : ents) {
                if (e.is_directory(ec)) {
                    uint32_t idx = uint32_t(dirs.size());
                    dirs.push_back(Dir{name, di, {}, {}, e.path()});
                    dirs[di].dirs.push_back(idx);
                    if (!walk(idx)) return false;
                } else if (e.is_regular_file(ec)) {
                    uint32_t idx = uint32_t(files.size());
                    files.push_back(FileEnt{name, di, e.path(), uint64_t(e.file_size(ec)), 0, 0});
                    dirs[di].files.push_back(idx);
                }
            }
            return true;
        }
    } w{dirs, files, err};
    if (!w.walk(0)) return false;

    // offsets inside the metadata tables
    uint32_t dir_bytes = 0, file_bytes = 0;
    for (auto& d : dirs) { d.off = dir_bytes; dir_bytes += uint32_t(0x18 + pad4(d.name.size())); }
    for (auto& f : files) { f.off = file_bytes; file_bytes += uint32_t(0x20 + pad4(f.name.size())); }
    uint64_t at = 0;
    for (auto& f : files) { f.data_off = at; at += (f.size + 0xF) & ~uint64_t(0xF); }
    uint32_t dh = table_size(uint32_t(dirs.size())), fh = table_size(uint32_t(files.size()));
    uint64_t o_dh = 0x50, o_dm = o_dh + uint64_t(dh) * 4, o_fh = o_dm + dir_bytes, o_fm = o_fh + uint64_t(fh) * 4;
    uint64_t meta_end = o_fm + file_bytes;
    data_off_ = (meta_end + 0x1FF) & ~uint64_t(0x1FF);
    meta_.assign(size_t(data_off_), 0);
    put64(meta_, 0x00, 0x50);
    put64(meta_, 0x08, o_dh); put64(meta_, 0x10, uint64_t(dh) * 4);
    put64(meta_, 0x18, o_dm); put64(meta_, 0x20, dir_bytes);
    put64(meta_, 0x28, o_fh); put64(meta_, 0x30, uint64_t(fh) * 4);
    put64(meta_, 0x38, o_fm); put64(meta_, 0x40, file_bytes);
    put64(meta_, 0x48, data_off_);
    std::fill(meta_.begin() + o_dh, meta_.begin() + o_dh + uint64_t(dh) * 4, 0xFF);
    std::fill(meta_.begin() + o_fh, meta_.begin() + o_fh + uint64_t(fh) * 4, 0xFF);
    for (uint32_t i = 0; i < dirs.size(); i++) {
        Dir& d = dirs[i];
        uint8_t* e = &meta_[o_dm + d.off];
        uint32_t parent = d.off == 0 ? 0 : dirs[d.parent_idx].off;
        // sibling: next directory with the same parent
        uint32_t sib = 0xFFFFFFFFu;
        if (i != 0) { auto& v = dirs[d.parent_idx].dirs; auto it = std::find(v.begin(), v.end(), i); if (it + 1 != v.end()) sib = dirs[*(it + 1)].off; }
        uint32_t child = d.dirs.empty() ? 0xFFFFFFFFu : dirs[d.dirs[0]].off;
        uint32_t cfile = d.files.empty() ? 0xFFFFFFFFu : files[d.files[0]].off;
        uint32_t b = hash(parent, d.name.data(), d.name.size()) % dh;
        uint32_t head; std::memcpy(&head, &meta_[o_dh + b * 4], 4);
        std::memcpy(&meta_[o_dh + b * 4], &d.off, 4);
        uint32_t v[6] = {parent, sib, child, cfile, head, uint32_t(d.name.size())};
        std::memcpy(e, v, 24); std::memcpy(e + 24, d.name.data(), d.name.size());
    }
    for (uint32_t i = 0; i < files.size(); i++) {
        FileEnt& f = files[i];
        uint8_t* e = &meta_[o_fm + f.off];
        uint32_t parent = dirs[f.parent_idx].off;
        uint32_t sib = 0xFFFFFFFFu;
        { auto& v = dirs[f.parent_idx].files; auto it = std::find(v.begin(), v.end(), i); if (it + 1 != v.end()) sib = files[*(it + 1)].off; }
        uint32_t b = hash(parent, f.name.data(), f.name.size()) % fh;
        uint32_t head; std::memcpy(&head, &meta_[o_fh + b * 4], 4);
        std::memcpy(&meta_[o_fh + b * 4], &f.off, 4);
        std::memcpy(e, &parent, 4); std::memcpy(e + 4, &sib, 4);
        std::memcpy(e + 8, &f.data_off, 8); std::memcpy(e + 16, &f.size, 8);
        uint32_t nl = uint32_t(f.name.size());
        std::memcpy(e + 24, &head, 4); std::memcpy(e + 28, &nl, 4);
        std::memcpy(e + 32, f.name.data(), f.name.size());
    }
    for (auto& f : files) files_.push_back(File{f.path, f.data_off, f.size});
    total_ = data_off_ + at;
    return true;
}

std::string RomFsImage::describe(uint64_t off) const {
    if (off < data_off_) return "romfs metadata";
    uint64_t rel = off - data_off_;
    for (const auto& f : files_)
        if (rel >= f.off && rel < f.off + ((f.size + 0xF) & ~uint64_t(0xF))) return f.path.filename().string() + "+0x" + [&] { char b[32]; std::snprintf(b, sizeof b, "%llx", (unsigned long long)(rel - f.off)); return std::string(b); }();
    return "past end";
}

std::string RomFsImage::verify(uint64_t off, const void* data, size_t n) const {
    if (off + n <= data_off_) return {};
    const uint8_t* d = static_cast<const uint8_t*>(data);
    uint64_t lo = off > data_off_ ? off - data_off_ : 0, hi = off + n - data_off_;
    for (const auto& f : files_) {
        uint64_t fs_ = f.off, fe = f.off + f.size;
        uint64_t a = std::max(lo, fs_), b = std::min(hi, fe);
        if (a >= b) continue;
        std::ifstream in(f.path, std::ios::binary);
        std::vector<char> ref(size_t(b - a));
        in.seekg(std::streamoff(a - fs_));
        in.read(ref.data(), std::streamsize(ref.size()));
        const uint8_t* got = d + (data_off_ + a - off);
        if (std::memcmp(ref.data(), got, ref.size()) != 0) return f.path.filename().string() + " differs in [0x" + std::to_string(a - fs_) + ", +" + std::to_string(b - a) + ")";
    }
    return {};
}

RomFsImage::~RomFsImage() { if (cur_) std::fclose(cur_); }

size_t RomFsImage::read(uint64_t off, void* dst, size_t n) {
    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    std::lock_guard<std::mutex> lk(mtx_);
    while (done < n && off < total_) {
        uint64_t cur = off;
        if (cur < data_off_) {
            size_t k = size_t(std::min<uint64_t>(n - done, data_off_ - cur));
            std::memcpy(out + done, meta_.data() + cur, k);
            done += k; off += k; continue;
        }
        uint64_t rel = cur - data_off_;
        // find the file whose [off, off+size) contains rel, or the padding after it
        size_t lo = 0, hi = files_.size();
        while (lo < hi) { size_t mid = (lo + hi) / 2; if (files_[mid].off + ((files_[mid].size + 0xF) & ~uint64_t(0xF)) <= rel) lo = mid + 1; else hi = mid; }
        if (lo == files_.size()) break;
        const File& f = files_[lo];
        uint64_t in_file = rel - f.off;
        size_t k = size_t(std::min<uint64_t>(n - done, ((f.size + 0xF) & ~uint64_t(0xF)) - in_file));
        size_t real = in_file < f.size ? size_t(std::min<uint64_t>(k, f.size - in_file)) : 0;
        if (real) {
            if (cur_idx_ != lo) {
                if (cur_) std::fclose(cur_);
                cur_ = std::fopen(f.path.string().c_str(), "rb"); cur_idx_ = lo;
            }
            if (!cur_) return done;
            seek64(cur_, in_file);
            size_t got = std::fread(out + done, 1, real, cur_);
            if (got < real) std::memset(out + done + got, 0, real - got);
        }
        if (k > real) std::memset(out + done + real, 0, k - real);
        done += k; off += k;
    }
    return done;
}

} // namespace nxrt
