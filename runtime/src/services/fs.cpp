// fsp-srv: content storage (RomFS image synthesised from the romfs folder), save data and
// IFileSystem/IFile/IDirectory/IStorage backed by host files.
#include "nxrt/romfs.hpp"
#include "nxrt/service_list.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <cinttypes>

namespace fs = std::filesystem;

namespace nxrt {

namespace {

constexpr Result kPathNotFound = 0x202, kPathAlreadyExists = 0x402, kDirNotEmpty = 0x1002;
constexpr Result kOutOfRange = 0x177A02;      // nn::fs::ResultOutOfRange (3005)

// ---- storage ----------------------------------------------------------------------------------------------
class IStorage : public Interface {
public:
    IStorage(Process& p, std::shared_ptr<RomFsImage> img) : Interface(p, "nn::fssrv::sf::IStorage"), img_(std::move(img)) {
        cmd(0, "Read", &IStorage::Read);
        cmd(2, "Flush", &IStorage::Nop);
        cmd(4, "GetSize", &IStorage::GetSize);
    }
    Result Read(IpcCall& c) {
        uint64_t off = c.pop<uint64_t>(), len = c.pop<uint64_t>();
        BufRef o = c.out_buf(0);
        if (!o && len) return kOutOfRange;
        if (len > o.size) len = o.size;
        if (off + len > img_->size()) return kOutOfRange;
        size_t got = img_->read(off, o.p, size_t(len));
        if (proc.cfg.log_services) proc.log("fs", "storage read off=0x%llx len=0x%llx -> %zu into guest 0x%llx (%s)", (unsigned long long)off, (unsigned long long)len, got, (unsigned long long)(o.p - proc.mem.base()), img_->describe(off).c_str());
        if (got < len) std::memset(o.p + got, 0, size_t(len) - got);
        if (proc.cfg.verify_romfs_reads > 0) {
            // check a deterministic pseudo-random subset of reads (every 7th..13th) until the budget is used up
            static std::atomic<int> left{0}, seq{0}; static std::once_flag once;
            std::call_once(once, [&] { left = proc.cfg.verify_romfs_reads; });
            if (left > 0 && (++seq % 7) == 0 && left-- > 0) {
                std::string bad = img_->verify(off, o.p, size_t(len));
                if (!bad.empty()) proc.fatal("romfs read self-check FAILED at off=0x%llx len=0x%llx: %s", (unsigned long long)off, (unsigned long long)len, bad.c_str());
                proc.log("fs", "verified read off=0x%llx len=0x%llx against the host files (%d left)", (unsigned long long)off, (unsigned long long)len, left.load());
            }
        }
        return 0;
    }
    Result Nop(IpcCall&) { return 0; }
    Result GetSize(IpcCall& c) { c.push<uint64_t>(img_->size()); return 0; }
private:
    std::shared_ptr<RomFsImage> img_;
};

// ---- host file system ---------------------------------------------------------------------------------------
std::string path_from_buf(IpcCall& c, size_t i = 0) {
    BufRef b = c.in_buf(i);
    if (!b) c.proc.fatal("fs command %u: missing path buffer", c.cmd_id);
    size_t n = 0; while (n < b.size && b.p[n]) n++;
    std::string path(reinterpret_cast<const char*>(b.p), n);
    if (c.proc.cfg.log_services) c.proc.log("fs", "  path[%zu] = '%s'", i, path.c_str());
    return path;
}

struct HostFs {
    fs::path root;
    bool read_only = false;
    // "/a/b" -> root/a/b ; ".." never leaves the root
    bool resolve(const std::string& p, fs::path& out) const {
        fs::path rel;
        size_t i = 0;
        while (i < p.size()) {
            size_t j = p.find_first_of("/\\", i);
            if (j == std::string::npos) j = p.size();
            std::string part = p.substr(i, j - i);
            if (part == "..") return false;
            if (!part.empty() && part != ".") rel /= fs::path(std::u8string(part.begin(), part.end()));
            i = j + 1;
        }
        out = root / rel;
        return true;
    }
};

class IFile : public Interface {
public:
    IFile(Process& p, std::FILE* f, bool writable, fs::path path) : Interface(p, "nn::fssrv::sf::IFile"), f_(f), writable_(writable), path_(std::move(path)) {
        cmd(0, "Read", &IFile::Read);
        cmd(1, "Write", &IFile::Write);
        cmd(2, "Flush", &IFile::Flush);
        cmd(3, "SetSize", &IFile::SetSize);
        cmd(4, "GetSize", &IFile::GetSize);
    }
    ~IFile() override { if (f_) std::fclose(f_); }
    Result Read(IpcCall& c) {
        c.pop<uint32_t>();
        uint64_t off = c.pop<uint64_t>(), len = c.pop<uint64_t>();
        BufRef o = c.out_buf(0);
        if (o && len > o.size) len = o.size;
        std::lock_guard<std::mutex> lk(m_);
        if (seek(off)) { c.push<uint64_t>(0); return 0; }
        size_t got = len ? std::fread(o.p, 1, size_t(len), f_) : 0;
        c.push<uint64_t>(got);
        return 0;
    }
    Result Write(IpcCall& c) {
        c.pop<uint32_t>();
        uint64_t off = c.pop<uint64_t>(), len = c.pop<uint64_t>();
        BufRef in = c.in_buf(0);
        if (!writable_) return 0x1B02 /* ResultWriteNotPermitted */;
        if (in && len > in.size) len = in.size;
        std::lock_guard<std::mutex> lk(m_);
        // writing past the end zero-fills the gap, like the real file system
        std::fseek(f_, 0, SEEK_END);
        uint64_t end = tell();
        while (end < off) { char z[4096] = {}; size_t k = size_t(std::min<uint64_t>(sizeof z, off - end)); std::fwrite(z, 1, k, f_); end += k; }
        if (seek(off)) return 0x1B02;
        if (len && std::fwrite(in.p, 1, size_t(len), f_) != len) return 0x1B02;
        return 0;
    }
    Result Flush(IpcCall&) { std::lock_guard<std::mutex> lk(m_); std::fflush(f_); return 0; }
    Result SetSize(IpcCall& c) {
        uint64_t size = c.pop<uint64_t>();
        if (!writable_) return 0x1B02;
        std::lock_guard<std::mutex> lk(m_);
        std::fflush(f_);
        std::fseek(f_, 0, SEEK_END);
        uint64_t end = tell();
        while (end < size) { char z[4096] = {}; size_t k = size_t(std::min<uint64_t>(sizeof z, size - end)); std::fwrite(z, 1, k, f_); end += k; }
        if (end > size) { std::fflush(f_); resize(size); }
        return 0;
    }
    Result GetSize(IpcCall& c) {
        std::lock_guard<std::mutex> lk(m_);
        std::fseek(f_, 0, SEEK_END);
        c.push<uint64_t>(tell());
        return 0;
    }
private:
    int seek(uint64_t off) {
#if defined(_WIN32)
        return _fseeki64(f_, static_cast<long long>(off), SEEK_SET);
#else
        return fseeko(f_, off_t(off), SEEK_SET);
#endif
    }
    uint64_t tell() {
#if defined(_WIN32)
        return uint64_t(_ftelli64(f_));
#else
        return uint64_t(ftello(f_));
#endif
    }
    void resize(uint64_t size) {      // truncate through the file system, then reopen the stream
        std::fclose(f_);
        std::error_code ec;
        fs::resize_file(path_, size, ec);
        f_ = std::fopen(path_.string().c_str(), "r+b");
        if (!f_) proc.fatal("cannot reopen %s after truncation", path_.string().c_str());
    }
    std::FILE* f_; bool writable_; fs::path path_;
    std::mutex m_;
};

class IDirectory : public Interface {
public:
    struct Ent { std::string name; bool dir; uint64_t size; };
    IDirectory(Process& p, std::vector<Ent> e) : Interface(p, "nn::fssrv::sf::IDirectory"), ents_(std::move(e)) {
        cmd(0, "Read", &IDirectory::Read);
        cmd(1, "GetEntryCount", &IDirectory::GetEntryCount);
    }
    Result Read(IpcCall& c) {
        BufRef o = c.out_buf(0);
        size_t cap = o ? size_t(o.size / 0x310) : 0, n = 0;
        while (n < cap && pos_ < ents_.size()) {
            const Ent& e = ents_[pos_++];
            uint8_t* d = o.p + n * 0x310;
            std::memset(d, 0, 0x310);
            std::memcpy(d, e.name.data(), std::min<size_t>(e.name.size(), 0x300));
            d[0x304] = e.dir ? 0 : 1;
            std::memcpy(d + 0x308, &e.size, 8);
            n++;
        }
        c.push<uint64_t>(n);
        return 0;
    }
    Result GetEntryCount(IpcCall& c) { c.push<uint64_t>(ents_.size()); return 0; }
private:
    std::vector<Ent> ents_; size_t pos_ = 0;
};

class IFileSystem : public Interface {
public:
    IFileSystem(Process& p, fs::path root, bool ro) : Interface(p, "nn::fssrv::sf::IFileSystem") {
        host_.root = std::move(root); host_.read_only = ro;
        std::error_code ec; fs::create_directories(host_.root, ec);
        cmd(0, "CreateFile", &IFileSystem::CreateFile);
        cmd(1, "DeleteFile", &IFileSystem::DeleteFile);
        cmd(2, "CreateDirectory", &IFileSystem::CreateDirectory);
        cmd(3, "DeleteDirectory", &IFileSystem::DeleteDirectory);
        cmd(4, "DeleteDirectoryRecursively", &IFileSystem::DeleteDirectoryRecursively);
        cmd(5, "RenameFile", &IFileSystem::Rename);
        cmd(6, "RenameDirectory", &IFileSystem::Rename);
        cmd(7, "GetEntryType", &IFileSystem::GetEntryType);
        cmd(8, "OpenFile", &IFileSystem::OpenFile);
        cmd(9, "OpenDirectory", &IFileSystem::OpenDirectory);
        cmd(10, "Commit", &IFileSystem::Commit);
        cmd(11, "GetFreeSpaceSize", &IFileSystem::GetFree);
        cmd(12, "GetTotalSpaceSize", &IFileSystem::GetTotal);
        cmd(13, "CleanDirectoryRecursively", &IFileSystem::CleanDirectory);
    }
    HostFs host_;
    bool res(IpcCall& c, fs::path& out, size_t buf = 0) { return host_.resolve(path_from_buf(c, buf), out); }
    Result CreateFile(IpcCall& c) {
        c.pop<uint32_t>(); uint64_t size = c.pop<uint64_t>();
        fs::path p; if (!res(c, p)) return kPathNotFound;
        if (host_.read_only) return 0x1B02;
        std::error_code ec;
        if (fs::exists(p, ec)) return kPathAlreadyExists;
        if (!fs::is_directory(p.parent_path(), ec)) return kPathNotFound;
        std::FILE* f = std::fopen(p.string().c_str(), "wb");
        if (!f) return kPathNotFound;
        char z[4096] = {};
        for (uint64_t left = size; left;) { size_t k = size_t(std::min<uint64_t>(sizeof z, left)); std::fwrite(z, 1, k, f); left -= k; }
        std::fclose(f);
        return 0;
    }
    Result DeleteFile(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        if (host_.read_only) return 0x1B02;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) return kPathNotFound;
        fs::remove(p, ec);
        return 0;
    }
    Result CreateDirectory(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        if (host_.read_only) return 0x1B02;
        std::error_code ec;
        if (fs::exists(p, ec)) return kPathAlreadyExists;
        if (!fs::is_directory(p.parent_path(), ec)) return kPathNotFound;
        fs::create_directory(p, ec);
        return 0;
    }
    Result DeleteDirectory(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return kPathNotFound;
        if (!fs::is_empty(p, ec)) return kDirNotEmpty;
        fs::remove(p, ec); return 0;
    }
    Result DeleteDirectoryRecursively(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return kPathNotFound;
        fs::remove_all(p, ec); return 0;
    }
    Result CleanDirectory(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return kPathNotFound;
        for (auto& e : fs::directory_iterator(p, ec)) fs::remove_all(e.path(), ec);
        return 0;
    }
    Result Rename(IpcCall& c) {
        fs::path a, b; if (!res(c, a, 0) || !host_.resolve(path_from_buf(c, 1), b)) return kPathNotFound;
        std::error_code ec;
        if (!fs::exists(a, ec)) return kPathNotFound;
        if (fs::exists(b, ec)) return kPathAlreadyExists;
        fs::rename(a, b, ec);
        return ec ? kPathNotFound : 0;
    }
    Result GetEntryType(IpcCall& c) {
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (fs::is_directory(p, ec)) { c.push<uint32_t>(0); return 0; }
        if (fs::is_regular_file(p, ec)) { c.push<uint32_t>(1); return 0; }
        return kPathNotFound;
    }
    Result OpenFile(IpcCall& c) {
        uint32_t mode = c.pop<uint32_t>();
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) return kPathNotFound;
        bool w = (mode & 2) != 0;
        if (w && host_.read_only) return 0x1B02;
        std::FILE* f = std::fopen(p.string().c_str(), w ? "r+b" : "rb");
        if (!f) return kPathNotFound;
        c.out_object(std::make_shared<IFile>(proc, f, w, p));
        return 0;
    }
    Result OpenDirectory(IpcCall& c) {
        uint32_t mode = c.pop<uint32_t>();
        fs::path p; if (!res(c, p)) return kPathNotFound;
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return kPathNotFound;
        std::vector<IDirectory::Ent> ents;
        for (auto& e : fs::directory_iterator(p, ec)) {
            bool d = e.is_directory(ec);
            if (d ? !(mode & 1) : !(mode & 2)) continue;
            auto u = e.path().filename().u8string();
            ents.push_back({std::string(u.begin(), u.end()), d, d ? 0 : uint64_t(e.file_size(ec))});
        }
        std::sort(ents.begin(), ents.end(), [](auto& a, auto& b) { return a.name < b.name; });
        c.out_object(std::make_shared<IDirectory>(proc, std::move(ents)));
        return 0;
    }
    Result Commit(IpcCall&) { return 0; }
    Result GetFree(IpcCall& c) { c.push<uint64_t>(4ull << 30); return 0; }
    Result GetTotal(IpcCall& c) { c.push<uint64_t>(8ull << 30); return 0; }
};

// ---- fsp-srv ---------------------------------------------------------------------------------------------------------
struct FsState {
    explicit FsState(Process&) {}
    std::mutex mtx;
    std::shared_ptr<RomFsImage> romfs;
};

class IFileSystemProxy : public Interface {
public:
    explicit IFileSystemProxy(Process& p) : Interface(p, "fsp-srv") {
        cmd(1, "SetCurrentProcess", &IFileSystemProxy::SetCurrentProcess);
        cmd(22, "CreateSaveDataFileSystem", &IFileSystemProxy::Nop);
        cmd(51, "OpenSaveDataFileSystem", &IFileSystemProxy::OpenSave);
        cmd(52, "OpenSaveDataFileSystemBySystemSaveDataId", &IFileSystemProxy::OpenSave);
        cmd(53, "OpenReadOnlySaveDataFileSystem", &IFileSystemProxy::OpenSaveRO);
        cmd(200, "OpenDataStorageByCurrentProcess", &IFileSystemProxy::OpenDataStorage);
        cmd(1003, "DisableAutoSaveDataCreation", &IFileSystemProxy::Nop);
        cmd(1005, "GetGlobalAccessLogMode", &IFileSystemProxy::GetLogMode);
        cmd(1006, "OutputAccessLogToSdCard", &IFileSystemProxy::Nop);
    }
    Result SetCurrentProcess(IpcCall&) { return 0; }
    Result Nop(IpcCall&) { return 0; }
    Result GetLogMode(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result OpenDataStorage(IpcCall& c) {
        FsState& st = proc.ext<FsState>("fs");
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.romfs) {
            if (proc.cfg.romfs_dir.empty()) proc.fatal("the game opened its RomFS (OpenDataStorageByCurrentProcess) but no --romfs folder was given");
            auto img = std::make_shared<RomFsImage>();
            std::string err;
            if (!img->build(proc.cfg.romfs_dir, err)) proc.fatal("cannot build the RomFS image: %s", err.c_str());
            proc.log("fs", "romfs image: %zu files, %" PRIu64 " bytes", img->file_count(), img->size());
            st.romfs = img;
        }
        c.out_object(std::make_shared<IStorage>(proc, st.romfs));
        return 0;
    }
    // payload: u8 space id, 7 pad, SaveDataAttribute (0x40): program id @0, user id @8, system save id @0x18, type @0x20, rank @0x21, index @0x22
    Result open_save(IpcCall& c, bool ro) {
        uint8_t raw[0x48]; 
        for (size_t i = 0; i < sizeof raw; i++) raw[i] = c.pop<uint8_t>();
        uint8_t space = raw[0], type = raw[8 + 0x20];
        uint16_t index; std::memcpy(&index, raw + 8 + 0x22, 2);
        uint64_t sysid; std::memcpy(&sysid, raw + 8 + 0x18, 8);
        char name[64];
        std::snprintf(name, sizeof name, "space%u_type%u_idx%u_%" PRIx64, space, type, index, sysid);
        std::string root = proc.cfg.save_dir.empty() ? "." : proc.cfg.save_dir;
        c.out_object(std::make_shared<IFileSystem>(proc, fs::path(root) / "save" / name, ro));
        return 0;
    }
    Result OpenSave(IpcCall& c) { return open_save(c, false); }
    Result OpenSaveRO(IpcCall& c) { return open_save(c, true); }
};

} // namespace

void register_fs_service(Process& p) {
    p.services["fsp-srv"] = [](Process& pr) { return std::make_shared<IFileSystemProxy>(pr); };
}

} // namespace nxrt
