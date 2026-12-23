// nx-shader [--sass] [--validate] [-o <outdir>] <hash.data | dir>...: runs the Maxwell -> GLSL translator on shader dumps collected with
// NXRT_NVN_SHADER_DUMP=<dir> (<hash>.data = GPU code blob, <hash>.ctl = GLSLC control section) and prints the GLSL, or the error.
// --validate pipes every result through glslangValidator (must be in PATH); --sass lists the decoded instruction forms instead.
#include "../runtime/nvn/shader/translate.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace nxrt::nvn;

static bool slurp(const fs::path& p, std::vector<uint8_t>& v) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    v.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

int main(int argc, char** argv) {
    bool sass = false, validate = false, quiet = false;
    fs::path outdir;
    std::vector<fs::path> inputs;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--sass") sass = true;
        else if (a == "--validate") validate = true;
        else if (a == "-q") quiet = true;
        else if (a == "-o" && i + 1 < argc) outdir = argv[++i];
        else inputs.push_back(a);
    }
    if (inputs.empty()) { std::fprintf(stderr, "usage: nx-shader [--sass] [--validate] [-q] [-o outdir] <hash.data | dir>...\n"); return 2; }
    std::vector<fs::path> files;
    for (const fs::path& in : inputs) {
        if (fs::is_directory(in)) { for (auto& e : fs::directory_iterator(in)) if (e.path().extension() == ".data") files.push_back(e.path()); }
        else files.push_back(in);
    }
    std::sort(files.begin(), files.end());
    int ok = 0, bad = 0, invalid = 0;
    for (const fs::path& data : files) {
        fs::path ctl = data; ctl.replace_extension(".ctl");
        std::vector<uint8_t> d, c;
        if (!slurp(data, d) || !slurp(ctl, c)) { std::fprintf(stderr, "%s: cannot read the .data/.ctl pair\n", data.string().c_str()); bad++; continue; }
        // The translator addresses "guest memory": lay both blobs out in one flat buffer (zero padding: the code scan may read past the dump).
        constexpr size_t kPad = 0x40000, kDataAt = 0x1000;
        size_t ctl_at = (kDataAt + d.size() + kPad + 0xFFF) & ~size_t(0xFFF);
        std::vector<uint8_t> mem(ctl_at + std::max<size_t>(c.size(), 0x878) + kPad, 0);
        std::memcpy(mem.data() + kDataAt, d.data(), d.size());
        std::memcpy(mem.data() + ctl_at, c.data(), c.size());
        ShaderSource src; src.data = kDataAt; src.control = ctl_at;
        std::string name = data.stem().string(), text, err;
        if (sass) {
            if (!disassemble_maxwell(mem.data(), src, text, err)) { std::printf("%s: %s\n", name.c_str(), err.c_str()); bad++; continue; }
            std::printf("== %s\n%s", name.c_str(), text.c_str()); ok++; continue;
        }
        StageGlsl g;
        if (!translate_maxwell(mem.data(), src, g, err)) { std::printf("FAIL %s: %s\n", name.c_str(), err.c_str()); bad++; continue; }
        const char* ext = g.stage == 1 ? "frag" : g.stage == 5 ? "comp" : "vert";   // NVNshaderStage: vertex 0, fragment 1, compute 5
        if (!outdir.empty()) {
            fs::create_directories(outdir);
            std::ofstream((outdir / (name + "." + ext)), std::ios::binary) << g.source;
        } else if (!quiet) std::printf("== %s (%s)\n%s", name.c_str(), ext, g.source.c_str());
        if (validate) {
            fs::path tmp = (outdir.empty() ? fs::temp_directory_path() : outdir) / (name + "." + ext);
            if (outdir.empty()) std::ofstream(tmp, std::ios::binary) << g.source;
            std::string cmd = "glslangValidator \"" + tmp.string() + "\" > \"" + tmp.string() + ".log\" 2>&1";
            int rc = std::system(cmd.c_str());
            if (rc != 0) {
                std::printf("INVALID %s\n", name.c_str()); invalid++;
                std::ifstream l(tmp.string() + ".log"); std::string ln; while (std::getline(l, ln)) std::printf("  %s\n", ln.c_str());
            } else { std::printf("OK %s (%s)\n", name.c_str(), ext); ok++; }
            if (outdir.empty()) { std::error_code ec; fs::remove(tmp, ec); fs::remove(tmp.string() + ".log", ec); }
        } else ok++;
    }
    if (!sass) std::printf("%zu shaders: %d translated%s, %d failed to translate, %d rejected by glslangValidator\n", files.size(), ok, validate ? " and validated" : "", bad, invalid);
    return bad || invalid ? 1 : 0;
}
