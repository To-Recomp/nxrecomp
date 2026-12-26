#!/usr/bin/env python3
"""tools/nvn_audit.py on synthetic NXRT_OBJ_AUDIT logs: an object whose next neighbour in the same frame is closer than what the host writes into it is reported; a layout that
fits, objects of another frame (or of another function using the same stack bytes) and slots at the same offset are not compared.

  nvn_audit_test.py <repo>/tools/nvn_audit.py"""
import subprocess, sys, tempfile, os

tool = sys.argv[1]
HDR = """constexpr uint32_t kSizeSamplerBuilder = 0x40;
struct SamplerBuilderData { uint64_t device; float lod[5]; uint32_t border[4]; uint8_t f[8]; };   // 8 + 20 + 16 + 8 = 52 -> 0x38
struct BlendStateData { uint8_t a[8]; };
"""
FP, RET = 0x4100100940, 0x81d9014


def ev(fn, x0, fp=FP, ret=RET):
    return "%s x0=%x x29=%x ret=%x\n" % (fn, x0, fp, ret)


def run(lines):
    with tempfile.TemporaryDirectory() as d:
        h, l = os.path.join(d, "h.hpp"), os.path.join(d, "log")
        open(h, "w").write(HDR)
        open(l, "w").write("".join(lines))
        r = subprocess.run([sys.executable, tool, l, h], capture_output=True, text=True)
        return r.returncode, r.stdout


A = FP - 0x200
rc, out = run([ev("nvnSamplerBuilderSetDefaults", A), ev("nvnBlendStateSetDefaults", A + 0x30)])
assert rc == 1 and "SamplerBuilder" in out and "OVERRUN" in out, out          # the host writes 0x38 bytes, the next local starts 0x30 behind

rc, out = run([ev("nvnSamplerBuilderSetDefaults", A), ev("nvnBlendStateSetDefaults", A + 0x38)])
assert rc == 0 and "OVERRUN" not in out, out                                   # exactly fits

rc, out = run([ev("nvnSamplerBuilderSetDefaults", A), ev("nvnBlendStateSetDefaults", A + 0x30, fp=FP + 0x1000)])
assert rc == 0, out                                                            # another frame

rc, out = run([ev("nvnSamplerBuilderSetDefaults", A), ev("nvnBlendStateSetDefaults", A + 0x30, ret=0x80c39a4)])
assert rc == 0, out                                                            # same stack bytes, another function

rc, out = run([ev("nvnSamplerBuilderSetDefaults", A), ev("nvnSamplerBuilderSetDevice", A), ev("nvnSamplerBuilderSetDefaults", A + 0x40)])
assert rc == 0, out                                                            # one slot seen twice is not a neighbour of itself

rc, out = run([ev("nvnBufferInitialize", A), ev("nvnBlendStateSetDefaults", A + 0x4)])
assert rc == 1 and "Buffer" in out, out                                        # a host-state object keeps an 8-byte handle: 4 bytes of room are too few
print("nvn_audit_test: ok")
