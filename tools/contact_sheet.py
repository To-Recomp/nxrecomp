#!/usr/bin/env python3
"""Contact sheet of numbered frame pictures (the --screenshot output of nx-run / nx-game): a grid of downscaled frames with their frame numbers.

  tools/contact_sheet.py OUT.png 'DIR/g%d.png' [--from N] [--to N] [--step N] [--cols 4] [--width 480]

Frames are picked by the number in the file name; the result is for reading by eye (never commit it: it holds game pictures).
"""
import argparse, glob, os, re, sys
from PIL import Image, ImageDraw


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("pattern", help="file name pattern with one %%d, e.g. 'shots/g%%d.png'")
    ap.add_argument("--from", dest="lo", type=int, default=0)
    ap.add_argument("--to", dest="hi", type=int, default=1 << 62)
    ap.add_argument("--step", type=int, default=1, help="keep every Nth picture of the selection")
    ap.add_argument("--cols", type=int, default=4)
    ap.add_argument("--width", type=int, default=480, help="width of one thumbnail")
    a = ap.parse_args()
    rx = re.compile("^" + re.escape(a.pattern).replace("%d", r"(\d+)") + "$")
    found = sorted((int(m.group(1)), f) for f in glob.glob(re.sub(r"%d", "*", a.pattern)) if (m := rx.match(f)))
    found = [(n, f) for n, f in found if a.lo <= n <= a.hi][:: a.step]
    if not found:
        sys.exit("no picture matches")
    first = Image.open(found[0][1])
    w = a.width
    h = round(first.height * w / first.width)
    rows = (len(found) + a.cols - 1) // a.cols
    sheet = Image.new("RGB", (a.cols * w, rows * h))
    d = ImageDraw.Draw(sheet)
    for i, (n, f) in enumerate(found):
        im = Image.open(f).convert("RGB").resize((w, h), Image.LANCZOS)
        x, y = (i % a.cols) * w, (i // a.cols) * h
        sheet.paste(im, (x, y))
        d.rectangle([x, y, x + 70, y + 14], fill=(0, 0, 0))
        d.text((x + 3, y + 1), str(n), fill=(255, 255, 0))
    sheet.save(a.out)
    print(f"{len(found)} pictures -> {a.out} ({sheet.width}x{sheet.height})")


main()
