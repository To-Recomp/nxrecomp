#!/usr/bin/env python3
"""tools/routes/nx_route.py against a fake game: a text of PAGES pages turned by RIGHT (the last page does not turn), then a menu that A opens.
The driver must count the pages itself, follow a signature, and write a replay that holds the same inputs at the same frames.

  route_driver_test.py <repo>/tools/routes/nx_route.py
Skips (exit 77) without Pillow/numpy."""
import json, os, subprocess, sys, tempfile, textwrap

if sys.platform == "win32":
    sys.exit(77)
try:
    import numpy, PIL  # noqa: F401
except ImportError:
    sys.exit(77)

driver = sys.argv[1]
PAGES = 7

FAKE = textwrap.dedent('''
    import os, sys, time
    import numpy as np
    from PIL import Image
    a = sys.argv[1:]
    shots = a[a.index("--screenshot") + 2]; every = int(a[a.index("--screenshot") + 1]); ctl = a[a.index("--control") + 1]
    PAGES = int(os.environ["FAKE_PAGES"])
    page, menu, frame, off, events = 0, False, 0, 0, []
    def draw():
        rng = np.random.default_rng(1000 + (500 if menu else page))
        base = rng.integers(0, 255, (36, 64), dtype=np.uint8)
        return Image.fromarray(base).resize((640, 360), Image.NEAREST).convert("RGB")
    while True:
        frame += 1
        data = open(ctl).read()
        for line in data[off:].splitlines():
            w = line.split()
            if w and w[0] == "press": events.append((w[1], int(w[3]), int(w[2])))
        off = len(data[: data.rfind("\\n") + 1]) if "\\n" in data else off
        for ev in list(events):
            if frame >= ev[1]:
                events.remove(ev)
                if ev[0] == "RIGHT" and not menu and page < PAGES - 1: page += 1
                if ev[0] == "A" and page == PAGES - 1: menu = True
        if frame % every == 0:
            tmp = shots % frame + ".tmp"
            draw().save(tmp, format="PNG"); os.replace(tmp, shots % frame)
        time.sleep(0.001)
''')


def run(cfg, pages=PAGES):
    d = tempfile.mkdtemp()
    fake = os.path.join(d, "fake.py"); open(fake, "w").write(FAKE)
    wrapper = os.path.join(d, "game"); open(wrapper, "w").write("#!/bin/sh\nexec %s %s \"$@\"\n" % (sys.executable, fake)); os.chmod(wrapper, 0o755)
    cfgp = os.path.join(d, "cfg.json"); json.dump(cfg, open(cfgp, "w"))
    env = dict(os.environ, FAKE_PAGES=str(pages))
    p = subprocess.run([sys.executable, driver, "run", "--config", cfgp, "--game", wrapper, "--exefs", d, "--romfs", d, "--save", d, "--out", os.path.join(d, "out")],
                       env=env, capture_output=True, text=True, timeout=120)
    return p, d


# a signature of the menu screen: learn it from a real picture of the fake game
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(driver))
import nx_route
def screen(menu, page):
    rng = np.random.default_rng(1000 + (500 if menu else page))
    return Image.fromarray(rng.integers(0, 255, (36, 64), dtype=np.uint8)).resize((640, 360), Image.NEAREST).convert("RGB")
menu_sig = {"box": [0, 0, 1, 1], "hash": nx_route.dhash(screen(True, 0), [0, 0, 1, 1]), "max_distance": 4}

cfg = {"poll_frames": 10, "margin": 20, "signatures": {"menu": menu_sig},
       "steps": [{"do": "pages", "button": "RIGHT", "hold": 3, "count": PAGES},
                 {"do": "press", "button": "A", "hold": 3},
                 {"do": "until", "signature": "menu", "timeout": 2000, "shot": "menu"}]}
p, d = run(cfg)
assert p.returncode == 0, p.stdout + p.stderr
assert os.path.exists(os.path.join(d, "out", "steps", "02-menu.png"))
replay = open(os.path.join(d, "out", "replay.args")).read().split()
rights = [i for i, w in enumerate(replay) if w == "--press" and replay[i + 1] == "RIGHT"]
assert len(rights) == PAGES, replay          # PAGES-1 turns and the press that did not turn
assert replay.count("A") == 1
frames = [int(replay[i + 2]) for i in rights]
assert frames == sorted(frames) and len(set(frames)) == len(frames)

# changed_first after an input whose effect is already on screen when the step starts (a fast machine): the change must still count
early = dict(cfg, steps=[cfg["steps"][0], cfg["steps"][1], {"do": "until", "signature": "menu", "changed_first": True, "timeout": 400}])
p, d = run(early)
assert p.returncode == 0, p.stdout + p.stderr

# the region config says one page more than the text has: the route must fail, not press on
bad = dict(cfg, steps=[{"do": "pages", "button": "RIGHT", "hold": 3, "count": PAGES + 1}])
p, d = run(bad)
assert p.returncode != 0 and "says %d" % (PAGES + 1) in p.stdout, p.stdout
print("ok")
