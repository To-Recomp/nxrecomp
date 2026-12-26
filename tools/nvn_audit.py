#!/usr/bin/env python3
"""Check the sizes the host writes into guest-resident NVN objects against what the guest reserved.

Run the game once with NXRT_OBJ_AUDIT=<log> (see Process::audit_object), then:  nvn_audit.py <log> [guest_layout.hpp]

The title keeps NVN objects (builders, state objects, ...) in locals of its own functions. Two locals of one frame at different offsets are different variables (the
compiler shares a slot between variables only at the same offset), so the distance from an object to the next one of its frame bounds the size the guest reserved
for it. A frame is the pair (x29, return address of the function that owns it), so a stack slot reused by another function is not compared.

What the host writes into an object is `sizeof(<Type>Data)` of runtime/nvn/guest_layout.hpp, or the 8-byte handle for the types that keep their state on the host.
A type whose bound is below that is reported and the exit code is 1; a type with no neighbour in any frame has no bound ("-"): nothing proves its size either way.
"""
import collections
import re
import sys

FIELD = {"uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2, "uint32_t": 4, "int32_t": 4, "float": 4, "uint64_t": 8, "int64_t": 8}
HANDLE = 8                                   # struct Handle { id, tag }: what every host-state object keeps in the guest
ALIAS = {"ChannelMaskState": "ChannelMaskData", "DepthStencilState": "DepthStencilData", "PolygonState": "PolygonData", "MultisampleState": "MultisampleData",
         "VertexAttribState": "VertexAttribData", "VertexStreamState": "VertexStreamData"}


def struct_size(text, name):
    m = re.search(r"struct %s\s*\{(.*?)\};" % name, text, re.S)
    if not m:
        return None
    body = re.sub(r"//[^\n]*", "", m.group(1))
    off, align = 0, 1
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl:
            continue
        t, rest = decl.split(None, 1)
        sz = FIELD[t]
        for v in rest.split(","):
            n = re.search(r"\[(\d+)\]", v)
            cnt = int(n.group(1)) if n else 1
            off = (off + sz - 1) // sz * sz + sz * cnt
            align = max(align, sz)
    return (off + align - 1) // align * align


def written(text, t):
    for name in (ALIAS.get(t), t + "Data"):
        if name:
            s = struct_size(text, name)
            if s is not None:
                return s
    return HANDLE


def type_of(fn):
    m = re.match(r"nvn(\w+?)(SetDefaults|Initialize|Set\w+|Get\w+)$", fn)
    return m.group(1) if m else None


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    text = open(argv[2] if len(argv) > 2 else "runtime/nvn/guest_layout.hpp").read()
    frames = collections.defaultdict(set)    # (x29, ret) -> {(addr, type)}
    for line in open(argv[1]):
        m = re.match(r"(\w+) x0=([0-9a-f]+) x29=([0-9a-f]+) ret=([0-9a-f]+)", line)
        if not m:
            continue
        t = type_of(m.group(1))
        if t:
            frames[(m.group(3), m.group(4))].add((int(m.group(2), 16), t))
    bound, witness = {}, {}
    for key, objs in frames.items():
        s = sorted(objs)
        for (a, t), (b, u) in zip(s, s[1:]):
            if b != a and b - a < bound.get(t, 1 << 60):
                bound[t] = b - a
                witness[t] = "%s -> %s at ret %s" % (hex(a), u, key[1])
    bad = 0
    print("%-22s %10s %8s  %s" % ("object", "host writes", "bound", "tightest neighbour"))
    for t in sorted(bound):
        w, b = written(text, t), bound[t]
        flag = "  OVERRUN" if b < w else ""
        bad += bool(flag)
        print("%-22s %10s %8s  %s%s" % (t, hex(w), hex(b), witness[t], flag))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
