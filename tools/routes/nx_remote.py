#!/usr/bin/env python3
"""Stand-in for nx-game that runs nx-game.exe on a Windows machine (ssh alias, tools/windows) so that nx_route.py can drive it closed-loop:

  NXR_DEST=nxwin-jp NXR_SAVE=save-jpn nx_route.py run --game tools/routes/nx_remote.py --margin 150 --exefs x --romfs x --save x --out DIR ...

It starts the game on the host with the arguments of the driver (the paths of --exefs/--romfs/--save/--screenshot/--control are replaced by
<dest>/game/exefs, <dest>/game/romfs, <dest>/$NXR_SAVE, <dest>/rshots and <dest>/rcontrol.txt), then every second pushes the control file and pulls (and
removes on the host) the screenshots into the directory the driver reads. It lives as long as the game; terminating it stops the game on the host."""
import os, signal, subprocess, sys, threading, time

host = os.environ.get("NXR_HOST", "win"); dest = os.environ["NXR_DEST"]; save = os.environ.get("NXR_SAVE", "save-remote")
a = sys.argv[1:]; out = []; local_shots = local_ctl = None; i = 0
paths = {"--romfs": dest + "/game/romfs", "--save": dest + "/" + save}
while i < len(a):
    w = a[i]
    if i == 0: out.append(dest + "/game/exefs")
    elif w in paths: out += [w, paths[w]]; i += 1
    elif w == "--screenshot": local_shots = os.path.dirname(a[i + 2]); out += [w, a[i + 1], dest + "/rshots/g%d.png"]; i += 2
    elif w == "--control": local_ctl = a[i + 1]; out += [w, dest + "/rcontrol.txt"]; i += 1
    else: out.append(w)
    i += 1
def ps(cmd): return subprocess.run(["ssh", host, cmd], capture_output=True, text=True)
ps("Stop-Process -Name nx-game -ErrorAction SilentlyContinue; Remove-Item -Recurse -Force ~/%s/rshots,~/%s/rcontrol.txt -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force ~/%s/rshots | Out-Null; New-Item -ItemType File ~/%s/rcontrol.txt | Out-Null" % ((dest,) * 4))
exe = dest + "/nx-game.exe"
cmdline = "cd ~/%s; & ./nx-game.exe %s" % (dest, " ".join("'%s'" % x.replace(dest + "/", "") if x.startswith(dest + "/") else x for x in out))
game = subprocess.Popen(["ssh", host, cmdline.replace("~/%s; &" % dest, "~/%s; &" % dest)], stdout=sys.stdout, stderr=subprocess.STDOUT)
stop = False
def sync():
    while not stop:
        if local_ctl: subprocess.run(["rsync", "-a", local_ctl, "%s:%s/rcontrol.txt" % (host, dest)], capture_output=True)
        if local_shots: subprocess.run(["rsync", "-a", "--remove-source-files", "%s:%s/rshots/" % (host, dest), local_shots + "/"], capture_output=True)
        time.sleep(0.7)
t = threading.Thread(target=sync, daemon=True); t.start()
def end(*_):
    global stop
    stop = True; ps("Stop-Process -Name nx-game -ErrorAction SilentlyContinue"); game.terminate(); sys.exit(0)
signal.signal(signal.SIGTERM, end)
rc = game.wait(); stop = True; sys.exit(rc)
