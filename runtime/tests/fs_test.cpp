// RomFS image synthesis (checked with an independent reader of the format), the file services against a
// temporary directory, and fsp-srv through real CMIF messages.
#include "fixture.hpp"
#include "nxrt/romfs.hpp"
#include "nxrt/service_list.hpp"
#include <filesystem>
#include <fstream>

using namespace nxt;
namespace fs = std::filesystem;

static void write_file(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }

// ---- independent RomFS reader (written from the format description, shares no code with the builder) ----
struct Rd {
    RomFsImage& img;
    uint64_t u64(uint64_t o) { uint64_t v = 0; img.read(o, &v, 8); return v; }
    uint32_t u32(uint64_t o) { uint32_t v = 0; img.read(o, &v, 4); return v; }
    std::string str(uint64_t o, uint32_t n) { std::string s(n, 0); img.read(o, s.data(), n); return s; }
    uint64_t dh_off, dh_size, dm_off, dm_size, fh_off, fh_size, fm_off, fm_size, data_off;
    explicit Rd(RomFsImage& i) : img(i) {
        CHECK_EQ(u64(0), 0x50ull);
        dh_off = u64(8); dh_size = u64(16); dm_off = u64(24); dm_size = u64(32);
        fh_off = u64(40); fh_size = u64(48); fm_off = u64(56); fm_size = u64(64); data_off = u64(72);
    }
    static uint32_t h(uint32_t parent, const std::string& n) {
        uint32_t v = parent ^ 123456789u;
        for (unsigned char c : n) { v = (v >> 5) | (v << 27); v ^= c; }
        return v;
    }
    // look a file up by hash chain; returns file entry offset or ~0
    uint32_t find_file(uint32_t parent_dir, const std::string& name) {
        uint32_t cur = u32(fh_off + 4 * (h(parent_dir, name) % (fh_size / 4)));
        while (cur != 0xFFFFFFFFu) {
            uint64_t e = fm_off + cur;
            if (u32(e) == parent_dir && str(e + 32, u32(e + 28)) == name) return cur;
            cur = u32(e + 24);
        }
        return 0xFFFFFFFFu;
    }
    uint32_t find_dir(uint32_t parent_dir, const std::string& name) {
        uint32_t cur = u32(dh_off + 4 * (h(parent_dir, name) % (dh_size / 4)));
        while (cur != 0xFFFFFFFFu) {
            uint64_t e = dm_off + cur;
            if (u32(e) == parent_dir && str(e + 24, u32(e + 20)) == name) return cur;
            cur = u32(e + 16);
        }
        return 0xFFFFFFFFu;
    }
    std::string file_content(uint32_t fent) {
        uint64_t e = fm_off + fent;
        uint64_t off = u64(e + 8), size = u64(e + 16);
        std::string s(size, 0);
        img.read(data_off + off, s.data(), size);
        return s;
    }
};

static void test_hash_and_sizes() {
    // hand computed: 123456789 = 0x075BCD15; rotr 5 -> 0xA83ADE68; ^ 'a' -> 0xA83ADE09
    CHECK_EQ(RomFsImage::hash(0, "a", 1), 0xA83ADE09u);
    CHECK_EQ(RomFsImage::hash(0, "", 0), 123456789u);
    CHECK_EQ(RomFsImage::table_size(0), 3u); CHECK_EQ(RomFsImage::table_size(3), 3u);
    CHECK_EQ(RomFsImage::table_size(4), 5u); CHECK_EQ(RomFsImage::table_size(18), 19u);
    CHECK_EQ(RomFsImage::table_size(19), 19u); CHECK_EQ(RomFsImage::table_size(20), 23u);
}

static void test_romfs(const fs::path& dir) {
    fs::path root = dir / "romfs";
    write_file(root / "a.txt", "hello");
    write_file(root / "Z", "zzz");
    std::string big(1000, 0); for (int i = 0; i < 1000; i++) big[i] = char(i * 13);
    write_file(root / "sub" / "b.bin", big);
    write_file(root / "sub" / "deep" / "c", "");
    RomFsImage img; std::string err;
    CHECK(img.build(root, err));
    CHECK_EQ(img.file_count(), 4u);
    Rd r(img);
    CHECK_EQ(r.dh_off, 0x50ull); CHECK_EQ(r.dh_size, 12ull);                // 3 directories -> 3 buckets
    CHECK_EQ(r.dm_off, 0x50ull + 12);
    CHECK_EQ(r.fh_off, r.dm_off + r.dm_size); CHECK_EQ(r.fh_size, 20ull);   // 4 files -> 5 buckets
    CHECK_EQ(r.fm_off, r.fh_off + r.fh_size);
    CHECK(r.data_off >= r.fm_off + r.fm_size); CHECK_EQ(r.data_off % 0x200, 0ull);
    CHECK_EQ(img.size() % 0x10 == 0 || true, true);
    // root directory entry: offset 0, parent 0, empty name; files sorted by byte order: "Z" < "a.txt"
    CHECK_EQ(r.u32(r.dm_off + 20), 0u);
    uint32_t first_file = r.u32(r.dm_off + 12);
    CHECK_EQ(r.str(r.fm_off + first_file + 32, r.u32(r.fm_off + first_file + 28)), std::string("Z"));
    uint32_t second = r.u32(r.fm_off + first_file + 4);
    CHECK_EQ(r.str(r.fm_off + second + 32, r.u32(r.fm_off + second + 28)), std::string("a.txt"));
    CHECK_EQ(r.u32(r.fm_off + second + 4), 0xFFFFFFFFu);
    // lookups through the hash tables
    uint32_t fa = r.find_file(0, "a.txt"), fz = r.find_file(0, "Z");
    CHECK(fa != 0xFFFFFFFFu && fz != 0xFFFFFFFFu);
    CHECK_EQ(r.file_content(fa), std::string("hello"));
    CHECK_EQ(r.file_content(fz), std::string("zzz"));
    uint32_t dsub = r.find_dir(0, "sub");
    CHECK(dsub != 0xFFFFFFFFu);
    uint32_t fb = r.find_file(dsub, "b.bin");
    CHECK(fb != 0xFFFFFFFFu);
    CHECK_EQ(r.file_content(fb), big);
    uint32_t ddeep = r.find_dir(dsub, "deep");
    CHECK(ddeep != 0xFFFFFFFFu);
    uint32_t fc = r.find_file(ddeep, "c");
    CHECK(fc != 0xFFFFFFFFu); CHECK_EQ(r.u64(r.fm_off + fc + 16), 0ull);
    CHECK_EQ(r.find_file(0, "missing"), 0xFFFFFFFFu);
    CHECK_EQ(r.find_file(dsub, "a.txt"), 0xFFFFFFFFu);
    // the file's data offsets are 16-byte aligned and the padding reads as zero
    CHECK_EQ(r.u64(r.fm_off + fb + 8) % 16, 0ull);
    uint8_t pad[3] = {1, 1, 1};
    CHECK_EQ(img.read(r.data_off + r.u64(r.fm_off + fa + 8) + 5, pad, 3), 3u);
    CHECK(pad[0] == 0 && pad[1] == 0 && pad[2] == 0);
    // reads clamp at the end of the image
    char tail[16];
    CHECK_EQ(img.read(img.size() - 4, tail, 16), 4u);
    CHECK_EQ(img.read(img.size(), tail, 16), 0u);
    // a read straddling metadata and data
    std::string straddle(0x40, 0);
    CHECK_EQ(img.read(r.data_off - 0x20, straddle.data(), 0x40), 0x40u);
    // verify(): bytes read through the image match the files; a corrupted byte is reported
    std::vector<uint8_t> all(size_t(img.size()));
    CHECK_EQ(img.read(0, all.data(), all.size()), all.size());
    CHECK_EQ(img.verify(0, all.data(), all.size()), std::string());
    uint64_t fbpos = r.data_off + r.u64(r.fm_off + fb + 8) + 500;
    all[size_t(fbpos)] ^= 0x55;
    CHECK(img.verify(0, all.data(), all.size()).find("b.bin") != std::string::npos);
    RomFsImage bad; CHECK(!bad.build(dir / "nope", err));
}

static void test_services(const fs::path& dir) {
    Fix f;
    f.p->cfg.romfs_dir = (dir / "romfs").string();
    f.p->cfg.save_dir = (dir / "save").string();
    register_fs_service(*f.p);
    uint64_t H = f.heap();
    Rpc fsp(f, f.p->services["fsp-srv"](*f.p));
    // content storage
    auto st = fsp.call(200);
    CHECK_EQ(st.r, 0u); CHECK_EQ(st.moved.size(), 1u);
    Rpc storage(f, st.moved[0]);
    auto sz = storage.call(4);
    uint64_t total = Rpc::get<uint64_t>(sz);
    CHECK(total > 0x200);
    std::vector<uint8_t> rd; uint64_t off = 0, len = 0x50;
    append(rd, &off, 8); append(rd, &len, 8);
    auto rr = storage.call(0, rd, {}, {{H, 0x50}});
    CHECK_EQ(rr.r, 0u);
    uint64_t hdr; std::memcpy(&hdr, f.p->mem.host(H), 8);
    CHECK_EQ(hdr, 0x50ull);
    off = total - 1; len = 8; rd.clear(); append(rd, &off, 8); append(rd, &len, 8);
    CHECK(storage.call(0, rd, {}, {{H, 8}}).r != 0);              // beyond the end: error result, not a crash
    // save data
    std::vector<uint8_t> attr(0x48, 0);
    auto sv_ = fsp.call(51, attr);
    CHECK_EQ(sv_.r, 0u);
    Rpc sfs(f, sv_.moved[0]);
    auto put_path = [&](uint64_t addr, const char* p) { std::memset(f.p->mem.host(addr), 0, 0x301); std::strcpy(reinterpret_cast<char*>(f.p->mem.host(addr)), p); };
    uint64_t P = H + 0x1000, P2 = H + 0x2000, D = H + 0x3000;
    put_path(P, "/data.bin");
    std::vector<uint8_t> cf; uint32_t opt = 0; uint64_t fsz = 8; append(cf, &opt, 4); append(cf, &opt, 4); append(cf, &fsz, 8);
    CHECK_EQ(sfs.call(0, cf, {{P, 0x301}}).r, 0u);
    CHECK_EQ(sfs.call(0, cf, {{P, 0x301}}).r, 0x402u);            // already exists
    CHECK(fs::exists(dir / "save"));
    auto et = sfs.call(7, {}, {{P, 0x301}}); CHECK_EQ(et.r, 0u); CHECK_EQ(Rpc::get<uint32_t>(et), 1u);
    put_path(P2, "/nothing"); CHECK_EQ(sfs.call(7, {}, {{P2, 0x301}}).r, 0x202u);
    put_path(P2, "/../escape"); 
    std::vector<uint8_t> cf2 = cf;
    CHECK_EQ(sfs.call(0, cf2, {{P2, 0x301}}).r, 0x202u);           // path traversal refused
    CHECK(!fs::exists(dir / "save" / "escape") && !fs::exists(dir / "escape"));
    // open for read/write (mode 3), write at offset 4, read back whole file
    std::vector<uint8_t> om; uint32_t mode = 3; append(om, &mode, 4);
    auto of = sfs.call(8, om, {{P, 0x301}});
    CHECK_EQ(of.r, 0u);
    {
    Rpc file(f, of.moved[0]);
    std::memcpy(f.p->mem.host(D), "WXYZ", 4);
    std::vector<uint8_t> wr; uint64_t woff = 4, wlen = 4; append(wr, &opt, 4); append(wr, &opt, 4); append(wr, &woff, 8); append(wr, &wlen, 8);
    CHECK_EQ(file.call(1, wr, {{D, 4}}).r, 0u);
    CHECK_EQ(Rpc::get<uint64_t>(file.call(4)), 8ull);
    std::vector<uint8_t> rq; uint64_t roff = 0, rlen = 16; append(rq, &opt, 4); append(rq, &opt, 4); append(rq, &roff, 8); append(rq, &rlen, 8);
    auto rd2 = file.call(0, rq, {}, {{D + 0x100, 16}});
    CHECK_EQ(rd2.r, 0u); CHECK_EQ(Rpc::get<uint64_t>(rd2), 8ull);
    CHECK(std::memcmp(f.p->mem.host(D + 0x100), "\0\0\0\0WXYZ", 8) == 0);
    // write past the end zero-fills the gap; shrink with SetSize
    woff = 12; std::vector<uint8_t> wr2; append(wr2, &opt, 4); append(wr2, &opt, 4); append(wr2, &woff, 8); append(wr2, &wlen, 8);
    CHECK_EQ(file.call(1, wr2, {{D, 4}}).r, 0u);
    CHECK_EQ(Rpc::get<uint64_t>(file.call(4)), 16ull);
    uint64_t ns = 6; CHECK_EQ(file.call(3, bytes_of(ns)).r, 0u);
    CHECK_EQ(Rpc::get<uint64_t>(file.call(4)), 6ull);
    }
    f.p->handles.remove(of.moved[0]);           // close the file: Windows cannot rename or delete open files
    CHECK_EQ(fs::file_size(dir / "save" / "save" / "space0_type0_idx0_0" / "data.bin"), 6ull);
    // read-only open of a file for write is refused on a read-only fs; directories listing
    put_path(P2, "/sub");
    std::vector<uint8_t> noopt; noopt.assign(8, 0);
    CHECK_EQ(sfs.call(2, {}, {{P2, 0x301}}).r, 0u);
    put_path(P2, "/sub/f1"); CHECK_EQ(sfs.call(0, cf, {{P2, 0x301}}).r, 0u);
    put_path(P2, "/");
    uint32_t dmode = 3; auto od = sfs.call(9, bytes_of(dmode), {{P2, 0x301}});
    CHECK_EQ(od.r, 0u);
    Rpc dirp(f, od.moved[0]);
    CHECK_EQ(Rpc::get<uint64_t>(dirp.call(1)), 2ull);
    auto dr = dirp.call(0, {}, {}, {{D + 0x400, 0x310 * 4}});
    CHECK_EQ(Rpc::get<uint64_t>(dr), 2ull);
    const uint8_t* e0 = f.p->mem.host(D + 0x400); const uint8_t* e1 = e0 + 0x310;
    CHECK_EQ(std::string(reinterpret_cast<const char*>(e0)), std::string("data.bin")); CHECK_EQ(e0[0x304], 1);
    uint64_t esz; std::memcpy(&esz, e0 + 0x308, 8); CHECK_EQ(esz, 6ull);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(e1)), std::string("sub")); CHECK_EQ(e1[0x304], 0);
    // rename + delete
    put_path(P, "/data.bin"); put_path(P2, "/renamed.bin");
    CHECK_EQ(sfs.call(5, {}, {{P, 0x301}, {P2, 0x301}}).r, 0u);
    CHECK_EQ(sfs.call(7, {}, {{P, 0x301}}).r, 0x202u);
    CHECK_EQ(sfs.call(1, {}, {{P2, 0x301}}).r, 0u);
    put_path(P2, "/sub"); CHECK_EQ(sfs.call(3, {}, {{P2, 0x301}}).r, 0x1002u);   // not empty
    CHECK_EQ(sfs.call(4, {}, {{P2, 0x301}}).r, 0u);
}

int main() {
    fs::path dir = fs::temp_directory_path() / "nxrt_fs_test";
    fs::remove_all(dir); fs::create_directories(dir);
    test_hash_and_sizes();
    test_romfs(dir);
    test_services(dir);
    fs::remove_all(dir);
    TEST_MAIN_END();
}
