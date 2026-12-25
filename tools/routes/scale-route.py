#!/usr/bin/env python3
"""Scale the frame numbers of a scripted route (--press BTN FRAME HOLD, --stick LX LY FRAME HOLD, --poke ADDR VALUE FRAME) by a factor.

  tools/routes/scale-route.py FACTOR route.args > scaled.args

The routes are numbered in presented frames (--pad-clock frames). The game's own logic follows the clock, not the frame count, so a run that presents
twice as many frames per second (--present-interval 1: 60 instead of 30) needs the same route with FACTOR 2 to press the same buttons at the same game time.
"""
import sys

def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr); return 2
    k = float(sys.argv[1]); w = open(sys.argv[2]).read().split(); out = []; i = 0
    sc = lambda v: str(max(int(round(float(v) * k)), 1))
    while i < len(w):
        if w[i] == "--press": out += [w[i], w[i + 1], sc(w[i + 2]), sc(w[i + 3])]; i += 4
        elif w[i] == "--stick": out += [w[i], w[i + 1], w[i + 2], sc(w[i + 3]), sc(w[i + 4])]; i += 5
        elif w[i] == "--poke": out += [w[i], w[i + 1], w[i + 2], sc(w[i + 3])]; i += 4
        else: out.append(w[i]); i += 1
    print(" ".join(out))
    return 0

if __name__ == "__main__":
    sys.exit(main())
