#!/usr/bin/env python3
"""Check the NVN builder sizes of runtime/nvn/guest_layout.hpp against what the guest reserved.

Run the game once with NXRT_OBJ_AUDIT=<log> (see Process::audit_object), then:  nvn_audit.py <log> [guest_layout.hpp]

The title keeps builders in locals of its own functions. A builder is alive from its `...SetDefaults` call to the last call that names it (a setter on it, or the
`...Initialize` that consumes it as its second argument); two builders of one stack frame that are alive at the same time cannot overlap, so the distance between
them bounds the size the guest reserved for the lower one. A type whose bound is below the bytes we write (sizeof of its *Data struct, or the kSize constant for
types without one) would be overrun by the host function; it is reported and the exit code is 1.
"""
import collections
import re
import sys


def table(header):
    """kSize constants and sizeof() of the *BuilderData structs (computed for the layouts in the header: 8-byte alignment, fields in order)."""
    text = open(header).read()
    ks = {m.group(1): int(m.group(2), 0) for m in re.finditer(r"kSize(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)", text)}
    return ks, text


FIELD = {"uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2, "uint32_t": 4, "int32_t": 4, "float": 4, "uint64_t": 8, "int64_t": 8}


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


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    header = argv[2] if len(argv) > 2 else "runtime/nvn/guest_layout.hpp"
    ks, text = table(header)
    events = collections.defaultdict(list)       # frame -> [(seq, fn, x0, x1)]
    for line in open(argv[1]):
        m = re.match(r"(\d+) (\w+) x0=([0-9a-f]+) x1=([0-9a-f]+) x29=([0-9a-f]+) sp=([0-9a-f]+)", line)
        if m:
            events[int(m.group(5), 16)].append((int(m.group(1)), m.group(2), int(m.group(3), 16), int(m.group(4), 16)))
    bound = {}
    witness = {}
    for fp, ev in events.items():
        ev.sort()
        lives = []                                # [type, addr, start, end]
        open_ = {}
        for seq, fn, x0, x1 in ev:
            builder = re.match(r"nvn(\w+Builder)(\w+)$", fn)
            if builder and builder.group(2) == "SetDefaults":
                open_[x0] = [builder.group(1), x0, seq, seq]
                lives.append(open_[x0])
            elif builder and x0 in open_:
                open_[x0][3] = seq
            elif fn.endswith("Initialize") and x1 in open_:
                open_[x1][3] = seq
        for a in lives:
            for b in lives:
                if a is b or not (a[1] < b[1]) or a[3] < b[2] or b[3] < a[2]:
                    continue
                d = b[1] - a[1]
                if d < bound.get(a[0], 1 << 60):
                    bound[a[0]] = d; witness[a[0]] = (hex(fp), hex(a[1]), b[0])
    bad = 0
    print("%-22s %8s %8s %s" % ("builder", "we write", "bound", "witness"))
    for t in sorted(set(bound) | {k for k in ks if k.endswith("Builder")}):
        ours = struct_size(text, t + "Data")
        if ours is None:
            ours = ks.get(t)
        b = bound.get(t)
        flag = "  OVERRUN" if ours is not None and b is not None and b < ours else ""
        bad += bool(flag)
        print("%-22s %8s %8s %s%s" % (t, "-" if ours is None else hex(ours), "-" if b is None else hex(b), witness.get(t, ""), flag))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
