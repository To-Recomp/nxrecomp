#!/usr/bin/env python3
"""Closed-loop route driver for nx-game (game-agnostic).

It starts nx-game with a periodic screenshot and a control file (`--control`), reads the pictures the game presents, and presses the
pad according to a region config (JSON): what the screen shows decides the next input, not a frame number counted by hand. Every input is
scheduled for an absolute frame (`press BTN HOLD AT`), so the driver also writes `replay.args` (the same inputs as plain
`--press/--stick` arguments): a machine that cannot be driven live (a Windows host over SSH) replays the route frame for frame.

  nx_route.py run --config CONFIG --game NX_GAME --exefs DIR --romfs DIR --save DIR --out DIR [--time-scale N] [-- extra nx-game args]
  nx_route.py sig IMAGE X0 Y0 X1 Y1     print the signature of a picture region (box as fractions of the width/height, 0..1)
  nx_route.py replay --out DIR          print the replay arguments of an earlier run

Config (JSON):
  "game_args"   extra nx-game arguments of this region (for example ["--language", "ja"])
  "poll_frames" distance between screenshots (default 15)
  "margin"      frames between an observation and the input it causes (default 45; at --time-scale 4 the game runs ~120 frames/s)
  "signatures"  {"name": {"box": [x0,y0,x1,y1], "hash": "16 hex digits", "max_distance": 6}}: a perceptual hash (dHash 8x8) of a region
  "include"     another config (path relative to this one) whose "steps" and "signatures" come first/underneath; a string value "$name" in
                a step is replaced by the number "vars"."name" of the including config, so one route serves several regions
  "vars"        numbers a region supplies to the steps (page counts of the texts, ...)
  "steps"       list of steps, run in order; every step may carry "shot": "label" (a picture of the screen when the step ends is kept as
                OUT/steps/NN-label.png) and "timeout" (frames; the route fails when a wait exceeds it)
    {"do": "wait", "frames": N}
    {"do": "settle", "frames": N}                        the screen did not change for N frames
    {"do": "until", "signature": S, "changed_first": true}   the signature S is on screen (changed_first: after the picture changed since the last input; it may have changed already)
    {"do": "press", "button": B, "hold": H}
    {"do": "stick", "x": X, "y": Y, "hold": H}
    {"do": "moves", "moves": [{"at": F, "button": B | "stick": [X, Y], "hold": H}, ...], "span": N}   inputs F frames after the step
                                                         starts; the step lasts N frames (default: until the last input ended)
    {"do": "mash", "button": B, "period": P, "hold": H, "until": S}   press every P frames until the signature S shows (or "settle": N)
    {"do": "pages", "button": B, "hold": H, "count": N}  page driven text: press B, wait until the screen changed and settled, N pages in
                                                         all; the route fails unless exactly N-1 presses turned a page and one more press does not
"""
import argparse, json, os, re, shutil, subprocess, sys, time
import numpy as np
from PIL import Image

STEP_SHOT_DIR = "steps"


def thumb(img, box=None, size=(64, 36)):
    w, h = img.size
    if box:
        img = img.crop((int(box[0] * w), int(box[1] * h), int(box[2] * w), int(box[3] * h)))
    return np.asarray(img.convert("L").resize(size, Image.BILINEAR), dtype=np.float32)


def dhash(img, box=None):
    w, h = img.size
    if box:
        img = img.crop((int(box[0] * w), int(box[1] * h), int(box[2] * w), int(box[3] * h)))
    a = np.asarray(img.convert("L").resize((9, 8), Image.BOX), dtype=np.int16)
    bits = (a[:, 1:] > a[:, :-1]).flatten()
    v = 0
    for b in bits:
        v = (v << 1) | int(b)
    return "%016x" % v


def distance(a, b):
    return bin(int(a, 16) ^ int(b, 16)).count("1")


class Fail(Exception):
    pass


class Route:
    def __init__(self, cfg, out, proc, shots):
        self.cfg, self.out, self.proc, self.shots = cfg, out, proc, shots
        self.poll = cfg.get("poll_frames", 15)
        self.margin = cfg.get("margin", 45)
        self.sigs = cfg.get("signatures", {})
        self.frame, self.img, self.small = 0, None, None
        self.hist = []          # (frame, thumbnail) of the last pictures
        self.sched = []         # (at, text) already issued
        self.replay = []
        self.control = os.path.join(out, "control.txt")
        self.log = open(os.path.join(out, "route.log"), "a", buffering=1)
        self.stepno = 0
        self.last_change = 0
        self.last_input_at = 0
        self.last_name = None

    def say(self, msg):
        line = "[route f%d] %s" % (self.frame, msg)
        print(line, flush=True)
        self.log.write(line + "\n")

    # ---- screen
    def newest(self):
        best = None
        for n in os.listdir(self.shots):
            m = re.fullmatch(r"g(\d+)\.png", n)
            if m and (best is None or int(m.group(1)) > best[0]):
                best = (int(m.group(1)), n)
        return best

    def refresh(self):
        """Wait for a picture newer than the current one; returns False when the game ended."""
        while True:
            nb = self.newest()
            if nb and nb[0] > self.frame:
                path = os.path.join(self.shots, nb[1])
                try:
                    im = Image.open(path); im.load(); im = im.convert("RGB")
                except Exception:
                    time.sleep(0.05); continue          # still being written
                self.frame, self.img = nb[0], im
                small = thumb(im)
                if self.small is not None and float(np.abs(small - self.small).mean()) > 1.5:
                    self.last_change = self.frame
                self.small = small
                self.last_name = path
                self.prune(path)
                return True
            if self.proc.poll() is not None:
                return False
            time.sleep(0.04)

    def prune(self, keep):
        names = sorted((int(n[1:-4]), n) for n in os.listdir(self.shots) if re.fullmatch(r"g\d+\.png", n))
        for f, n in names[:-3]:
            if os.path.join(self.shots, n) != keep:
                try: os.remove(os.path.join(self.shots, n))
                except OSError: pass

    def sig_match(self, name):
        s = self.sigs[name]
        return distance(dhash(self.img, s["box"]), s["hash"]) <= s.get("max_distance", 6)

    def keep_shot(self, label):
        d = os.path.join(self.out, STEP_SHOT_DIR); os.makedirs(d, exist_ok=True)
        dst = os.path.join(d, "%02d-%s.png" % (self.stepno, label))
        self.img.save(dst)
        self.say("picture %s (frame %d)" % (dst, self.frame))

    # ---- input
    def emit(self, at, kind, args, hold):
        """Schedule an input for absolute frame `at`."""
        self.last_input_at = max(self.last_input_at, at)
        if kind == "press":
            line = "press %s %d %d" % (args[0], hold, at)
            self.replay += ["--press", args[0], str(at), str(hold)]
        else:
            line = "stick %g %g %d %d" % (args[0], args[1], hold, at)
            self.replay += ["--stick", "%g" % args[0], "%g" % args[1], str(at), str(hold)]
        with open(self.control, "a") as f:
            f.write(line + "\n")
        self.say("input " + line)

    def now_at(self):
        return self.frame + self.margin

    # ---- waiting primitives
    def wait_frames(self, n):
        end = self.frame + n
        while self.frame < end:
            if not self.refresh(): raise Fail("the game ended while waiting")

    def wait_cond(self, cond, timeout, what):
        end = self.frame + timeout
        while True:
            if cond(): return
            if self.frame > end: raise Fail("timeout (%d frames) waiting for %s" % (timeout, what))
            if not self.refresh(): raise Fail("the game ended while waiting for %s" % what)

    def settled(self, n):
        return self.frame - self.last_change >= n

    # ---- steps
    def run(self):
        for i, st in enumerate(self.cfg["steps"]):
            self.stepno = i
            kind = st["do"]
            self.say("step %d: %s %s" % (i, kind, json.dumps({k: v for k, v in st.items() if k != "do"})))
            if self.img is None and not self.refresh(): raise Fail("the game ended before the first picture")
            getattr(self, "do_" + kind)(st)
            if "shot" in st:
                self.keep_shot(st["shot"])
        self.say("route complete")

    def do_wait(self, st): self.wait_frames(st["frames"])

    def do_settle(self, st):
        self.last_change = self.frame
        self.wait_cond(lambda: self.settled(st["frames"]), st.get("timeout", 20000), "a settled screen")

    def do_until(self, st):
        if st.get("changed_first"):      # the signature already on screen is the previous page: the picture must have changed since the last input took effect
            self.wait_cond(lambda: self.last_change >= self.last_input_at, st.get("timeout", 40000), "the screen to change")
        self.wait_cond(lambda: self.sig_match(st["signature"]), st.get("timeout", 40000), "signature " + st["signature"])

    def do_press(self, st):
        self.emit(self.now_at(), "press", [st["button"]], st["hold"])
        self.wait_frames(self.margin + st["hold"])

    def do_stick(self, st):
        self.emit(self.now_at(), "stick", [st["x"], st["y"]], st["hold"])
        self.wait_frames(self.margin + st["hold"])

    def do_moves(self, st):
        base = self.now_at()
        end = 0
        for m in st["moves"]:
            if "button" in m: self.emit(base + m["at"], "press", [m["button"]], m["hold"])
            else: self.emit(base + m["at"], "stick", m["stick"], m["hold"])
            end = max(end, m["at"] + m["hold"])
        self.wait_frames(self.margin + st.get("span", end))

    def do_mash(self, st):
        if "until" in st:
            done = lambda: self.sig_match(st["until"])
        else:
            n = st["settle"]; done = lambda: self.settled(n)
        self.last_change = self.frame
        end = self.frame + st.get("timeout", 60000)
        nxt = self.frame
        while not done():
            if self.frame > end: raise Fail("timeout in mash")
            if self.frame >= nxt:
                self.emit(self.now_at(), "press", [st["button"]], st["hold"])
                nxt = self.frame + st["period"]
            if not self.refresh(): raise Fail("the game ended during mash")

    def do_pages(self, st):
        turned = 0
        settle = st.get("settle", 2 * self.poll)
        while True:
            before = self.small.copy()
            at = self.now_at()
            self.emit(at, "press", [st["button"]], st["hold"])
            self.wait_frames(self.margin + st["hold"] + settle)
            self.last_change = 0
            # the page may still be drawing: wait for a still picture
            ref = self.small.copy(); still = 0
            for _ in range(40):
                if not self.refresh(): raise Fail("the game ended in pages")
                if float(np.abs(self.small - ref).mean()) < 0.3: still += 1
                else: still = 0
                ref = self.small.copy()
                if still >= 2: break
            if float(np.abs(self.small - before).mean()) > 1.0:
                turned += 1
                self.say("page %d of %d" % (turned + 1, st["count"]))
            else:
                break
            if turned > st["count"]: raise Fail("more pages than the %d expected" % st["count"])
        if turned != st["count"] - 1:
            raise Fail("the text ended after %d pages, the region config says %d" % (turned + 1, st["count"]))


def args_from_cfg(a, cfg, extra):
    cmd = [a.game, a.exefs, "--romfs", a.romfs, "--save", a.save, "--headless", "--no-present", "--pad-clock", "frames",
           "--time-scale", str(a.time_scale), "--screenshot", str(cfg.get("poll_frames", 15)), os.path.join(a.out, "shots", "g%d.png"),
           "--control", os.path.join(a.out, "control.txt")] + cfg.get("game_args", []) + extra
    return cmd


def load_config(path):
    cfg = json.load(open(path))
    if "include" in cfg:
        base = load_config(os.path.join(os.path.dirname(path), cfg["include"]))
        vars_ = cfg.get("vars", {})
        def sub(x):
            if isinstance(x, str) and x.startswith("$"): return vars_[x[1:]]
            if isinstance(x, list): return [sub(i) for i in x]
            if isinstance(x, dict): return {k: sub(v) for k, v in x.items()}
            return x
        merged = dict(base); merged.update({k: v for k, v in cfg.items() if k not in ("include", "vars", "steps", "signatures")})
        merged["signatures"] = dict(base.get("signatures", {}), **cfg.get("signatures", {}))
        merged["steps"] = sub(base["steps"]) if "steps" not in cfg else sub(base["steps"]) + cfg["steps"]
        return merged
    return cfg


def cmd_run(a, extra):
    cfg = load_config(a.config)
    if a.margin: cfg["margin"] = a.margin
    os.makedirs(os.path.join(a.out, "shots"), exist_ok=True)
    open(os.path.join(a.out, "control.txt"), "w").close()
    log = open(os.path.join(a.out, "game.log"), "w")
    proc = subprocess.Popen(args_from_cfg(a, cfg, extra), stdout=log, stderr=subprocess.STDOUT)
    r = Route(cfg, a.out, proc, os.path.join(a.out, "shots"))
    code = 0
    try:
        r.run()
    except Fail as e:
        r.say("FAILED: %s" % e); code = 1
        if r.img is not None: r.img.save(os.path.join(a.out, "failed.png"))
    finally:
        open(os.path.join(a.out, "replay.args"), "w").write(" ".join(cfg.get("game_args", []) + r.replay) + "\n")
        if proc.poll() is None:
            # leave the game running for `hold` seconds when asked, so a later phase can read the save it wrote; then end it
            proc.terminate()
            try: proc.wait(20)
            except subprocess.TimeoutExpired: proc.kill()
    return code


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    for n in ("config", "game", "exefs", "romfs", "save", "out"): r.add_argument("--" + n, required=True)
    r.add_argument("--time-scale", type=float, default=4)
    r.add_argument("--margin", type=int, help="frames between an observation and its input (default: the config's; a remote host needs more)")
    s = sub.add_parser("sig"); s.add_argument("image"); s.add_argument("box", nargs=4, type=float)
    rp = sub.add_parser("replay"); rp.add_argument("--out", required=True)
    argv = sys.argv[1:]; extra = []
    if "--" in argv: i = argv.index("--"); extra = argv[i + 1:]; argv = argv[:i]
    a = ap.parse_args(argv)
    if a.cmd == "sig":
        print(json.dumps({"box": a.box, "hash": dhash(Image.open(a.image).convert("RGB"), a.box), "max_distance": 6}))
    elif a.cmd == "replay":
        print(open(os.path.join(a.out, "replay.args")).read().strip())
    else:
        sys.exit(cmd_run(a, extra))


if __name__ == "__main__":
    main()
