# Windows

nxrecomp builds for Windows (x86_64) on Linux with Zig and runs there with SDL2 and the system's OpenGL 4.5 driver. Nothing runs from the repository alone: the player's own `exefs`/`romfs` (docs/INPUT.md) and the C++ that `nx-gen` wrote from them are compiled on the player's machine.

## Build

```
tools/windows/build.sh --gen <nx-gen output> [--work /var/tmp/nxrt-win] [--jobs 4]
```

Downloads the pinned Zig and the SDL2 MinGW package (`tools/windows/pins.txt`, SHA-256 checked), configures the root CMake project with `tools/windows/zig-toolchain.cmake` and `-DNXRT_GENERATED_DIR`, builds `nx-game` (the generated program linked with the run-time, `tools/nx_game.cpp`) and writes `nx-game.exe` + `SDL2.dll`. About 8 minutes on 4 jobs for Symphonia Remastered (111 generated files).

## Run on a Windows machine over SSH

```
tools/windows/deploy.sh --pack <pack> --game <folder with exefs/ and romfs/> --host win --dest nxwin
tools/windows/run.sh --label route --minutes 25 --env NXRT_NVN_STATS=1 --args-file route.args
```

`run.sh` starts `run.ps1` as a scheduled task (it survives the SSH connection; `--desktop` shows a window in the logged-in user's session), waits, and fetches `logs\<run>\` (game logs, `machine.txt`, `samples.csv` = memory/threads every 10 s, pictures). `--headless` runs need no desktop: the hidden WGL window works in a non-interactive session (verified on a GTX 980, driver 32.0.15.8278). `tools/contact_sheet.py` makes a picture sheet of numbered frames; `tools/routes/` holds the scripted button routes (`symphonia-usa-save.args`: title, New Game, first battle, save at the Memory Circle; `symphonia-usa-load.args` is the Linux 4x load route).

Routes are frame-numbered (`--pad-clock frames`). The opening movie decodes faster than real time on a fast machine, so with `--time-scale 4` the frame at which the title appears depends on the machine: on the Windows test machine (i7-6700K) use real time (no `--time-scale`), where the frame numbers match Linux.

## State (Symphonia Remastered USA, Windows 11, i7-6700K, GTX 980)

Verified by screenshots: title, New Game, classroom, village, first battle, save written (`TOSSaveData0.dat`, 10240 bytes), relaunch, Load Game screen with the saved party (Lloyd Lv 3, Colette Lv 1, Genis Lv 2, Gald 532), field resumed on the Memory Circle.
Speed (headless, no present): 29 fps at real time (the game's 30 fps cap) everywhere, movie, classroom, battle. At `--time-scale 4` Windows reaches 35-53 fps (Linux, Ryzen + RX 7800 XT: 100-115 fps), so Windows is CPU-bound above 1.5x.
Limits: no audio device listened to; no window run longer than a few seconds; one region.

## Known issue: memory grows while a menu is open

Idle in the save menu the host memory grows by roughly 0.4 MB per frame on both OSes (guest memory constant): about 41 GB after 130 000 frames on Linux, 12 GB after 24 minutes on Windows. This is the likely cause of the "freeze after 7-8 minutes". The growth is in the process heap (`malloc_stats`), not in guest memory; not fixed yet.
