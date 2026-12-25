#!/usr/bin/env python3
"""Compare two folders of numbered screenshots (`--screenshot N DIR/g%d.png` of nx-run / nx-game): for every frame number present in both,
the share of pixels that differ by more than THRESH (per channel) and the mean absolute difference. Exit status 1 when a frame exceeds --max-share.

  tools/perf/compare_shots.py BEFORE_DIR AFTER_DIR [--thresh 8] [--max-share 0.001] [--pattern 'g%d.png']

Never commit the pictures (they are game frames).
"""
import argparse, os, re, sys
from PIL import Image, ImageChops

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("before"); ap.add_argument("after")
    ap.add_argument("--thresh", type=int, default=8)
    ap.add_argument("--max-share", type=float, default=0.001)
    ap.add_argument("--pattern", default="g%d.png")
    a = ap.parse_args()
    rx = re.compile("^" + re.escape(a.pattern).replace("%d", r"(\d+)") + "$")
    def frames(d):
        out = {}
        for f in os.listdir(d):
            m = rx.match(f)
            if m: out[int(m[1])] = os.path.join(d, f)
        return out
    fa, fb = frames(a.before), frames(a.after)
    common = sorted(set(fa) & set(fb))
    if not common:
        print("no frame numbers in common", file=sys.stderr); return 2
    worst = 0.0; bad = 0
    for n in common:
        ia, ib = Image.open(fa[n]).convert("RGB"), Image.open(fb[n]).convert("RGB")
        if ia.size != ib.size:
            print(f"frame {n}: sizes differ {ia.size} {ib.size}"); bad += 1; continue
        diff = ImageChops.difference(ia, ib)
        px = list(diff.getdata())
        over = sum(1 for p in px if max(p) > a.thresh) / len(px)
        mean = sum(sum(p) for p in px) / (3.0 * len(px))
        worst = max(worst, over)
        flag = "  <-- differs" if over > a.max_share else ""
        if over > a.max_share: bad += 1
        print(f"frame {n:6d}: {over * 100:7.3f}% of pixels differ by more than {a.thresh}, mean abs diff {mean:6.3f}{flag}")
    print(f"{len(common)} frames compared, {bad} above {a.max_share * 100:.3f}%, worst {worst * 100:.3f}%")
    return 1 if bad else 0

if __name__ == "__main__":
    sys.exit(main())
