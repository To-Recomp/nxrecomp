#!/usr/bin/env python3
"""tools/nvn_audit.py on synthetic NXRT_OBJ_AUDIT logs: two builders of one frame that are alive at the same time bound the lower one's size; a layout that
fits is accepted; builders that are never alive together (one stack slot reused), builders of different frames and a Data struct larger than the gap are judged
by the right rule.

  nvn_audit_test.py <repo>/tools/nvn_audit.py"""
import subprocess, sys, tempfile, os

tool = sys.argv[1]
HDR = """constexpr uint32_t kSizeSamplerBuilder = 0x40, kSizeBufferBuilder = 0x40, kSizeTextureBuilder = 0x80;
struct TextureBuilderData { uint64_t device; uint32_t flags, target; int32_t w[3]; uint8_t pad[12]; uint64_t pool; };   // 8+8+12+12+8 = 48 -> 0x30
"""
FP = 0x4100100940
seq = 0


def ev(fn, x0, x1=0, fp=FP):
    global seq
    seq += 1
    return "%d %s x0=%x x1=%x x29=%x sp=%x\n" % (seq, fn, x0, x1, fp, fp - 0x200)


def run(lines):
    global seq
    seq = 0
    with tempfile.TemporaryDirectory() as d:
        h, l = os.path.join(d, "h.hpp"), os.path.join(d, "log")
        open(h, "w").write(HDR)
        open(l, "w").write("".join(lines()))
        r = subprocess.run([sys.executable, tool, l, h], capture_output=True, text=True)
        return r.returncode, r.stdout


SB, BB, TB = FP - 0x200, FP - 0x200 + 0x30, FP - 0x200 + 0x100


def alive_together():       # sampler builder (0x40) with a buffer builder 0x30 above it, both used afterwards
    return [ev("nvnSamplerBuilderSetDefaults", SB), ev("nvnBufferBuilderSetDefaults", BB), ev("nvnSamplerBuilderSetLodBias", SB), ev("nvnBufferBuilderSetSize", BB)]


rc, out = run(alive_together)
assert rc == 1 and "SamplerBuilder" in out and "OVERRUN" in out, out

rc, out = run(lambda: [ev("nvnSamplerBuilderSetDefaults", SB), ev("nvnSamplerBuilderSetLodBias", SB), ev("nvnBufferBuilderSetDefaults", BB), ev("nvnBufferBuilderSetSize", BB)])
assert rc == 0, out                          # the slot is reused after the sampler builder was last used

rc, out = run(lambda: [ev("nvnSamplerBuilderSetDefaults", SB), ev("nvnBufferBuilderSetDefaults", BB, fp=FP + 0x1000), ev("nvnSamplerBuilderSetLodBias", SB), ev("nvnBufferBuilderSetSize", BB, fp=FP + 0x1000)])
assert rc == 0, out                          # another frame

rc, out = run(lambda: [ev("nvnTextureBuilderSetDefaults", TB), ev("nvnSamplerBuilderSetDefaults", TB + 0x30), ev("nvnTextureBuilderSetSize2D", TB), ev("nvnTextureInitialize", 0x20ba000000, TB)])
assert rc == 0, out                          # TextureBuilderData is 0x30 bytes: a neighbour 0x30 behind it is fine (the 0x80 kSize is not what we write)

rc, out = run(lambda: [ev("nvnTextureBuilderSetDefaults", TB), ev("nvnSamplerBuilderSetDefaults", TB + 0x20), ev("nvnSamplerBuilderSetLodBias", TB + 0x20), ev("nvnTextureInitialize", 0x20ba000000, TB)])
assert rc == 1 and "TextureBuilder" in out, out      # the texture builder is used (Initialize) while a neighbour 0x20 behind it is alive
print("nvn_audit_test: ok")
