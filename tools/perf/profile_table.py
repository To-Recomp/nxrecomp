#!/usr/bin/env python3
"""Summarise the `--profile` windows of one or more nx-game/nx-run logs per scene as a Markdown table.

  tools/perf/profile_table.py LOG [LOG...] --scene title=0-4600 --scene classroom=9000-12000 ...

A window of the log (`[prof] frames A..B: ...`) belongs to a scene when it lies completely inside the scene's frame range (frame numbers are the
presented frames of the run, the same numbers `--pad-clock frames` uses). Per scene the table gives the frame-weighted fps, the frame-weighted mean of the
window means of every phase, the worst p99 of the present-to-present time, and the present intervals the game asked for (refreshes of 16.7 ms: 2 = 30 fps).
"""
import argparse, re, sys

HEAD = re.compile(r"\[prof\] frames (\d+)\.\.(\d+): (\d+) presented in ([\d.]+) s = ([\d.]+) fps; guest present interval histogram \(refreshes: count\) (.*)")
ROW = re.compile(r"\[prof\]\s+(.+?)\s+mean\s+([\d.]+)\s+p50\s+([\d.]+)\s+p90\s+([\d.]+)\s+p99\s+([\d.]+)\s+max\s+([\d.]+) ms")

def parse(path):
    wins, cur = [], None
    for line in open(path, errors="replace"):
        m = HEAD.search(line)
        if m:
            cur = {"lo": int(m[1]), "hi": int(m[2]), "n": int(m[3]), "secs": float(m[4]), "fps": float(m[5]), "hist": m[6].strip(), "rows": {}}
            wins.append(cur); continue
        m = ROW.search(line)
        if m and cur is not None:
            cur["rows"][m[1].strip()] = tuple(float(x) for x in m.groups()[1:])
    return wins

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--scene", action="append", default=[], metavar="NAME=LO-HI")
    ap.add_argument("--phases", default="present-to-present,guest frame interval,guest blocked in NVN,gpu thread idle (no work),exec (all lists),prepare draw state,draw calls,fence waits (GL fences),present wait (frame fences),readback,pacing sleep (display thread)")
    a = ap.parse_args()
    scenes = []
    for s in a.scene:
        name, rng = s.split("="); lo, hi = rng.split("-"); scenes.append((name, int(lo), int(hi)))
    wins = [w for p in a.logs for w in parse(p)]
    phases = [p.strip() for p in a.phases.split(",")]
    print("| scene | windows | frames | fps | " + " | ".join(phases) + " | worst p99 frame ms | present intervals asked |")
    print("|---|---|---|---|" + "---|" * len(phases) + "---|---|")
    for name, lo, hi in scenes:
        ws = [w for w in wins if w["lo"] >= lo and w["hi"] <= hi]
        if not ws:
            print(f"| {name} | 0 | 0 | - |" + " - |" * (len(phases) + 2)); continue
        n = sum(w["n"] for w in ws); secs = sum(w["secs"] for w in ws)
        def avg(key):
            vals = [(w["n"], w["rows"][key][0]) for w in ws if key in w["rows"]]
            return sum(c * v for c, v in vals) / sum(c for c, _ in vals) if vals else None
        cells = [("-" if avg(p) is None else f"{avg(p):.1f}") for p in phases]
        p99 = max((w["rows"]["present-to-present"][3] for w in ws if "present-to-present" in w["rows"]), default=0)
        hist = {}
        for w in ws:
            for k, v in re.findall(r"(>=?\d+|\d+): (\d+)", w["hist"]): hist[k] = hist.get(k, 0) + int(v)
        hs = ", ".join(f"{k}x{v}" for k, v in sorted(hist.items(), key=lambda kv: -kv[1]))
        print(f"| {name} | {len(ws)} | {n} | {n / secs:.1f} | " + " | ".join(cells) + f" | {p99:.1f} | {hs} |")

if __name__ == "__main__":
    main()
