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

## Memory: the leak that froze long sessions (fixed)

Idle in a menu the host memory used to grow by about 0.4 MB per frame on both OSes (guest memory constant): 41 GB after 130 000 frames on Linux, 12 GB after 24 minutes on Windows, which is the "freeze after 7-8 minutes". It was not the C heap's fragmentation and not the GL driver: the NVN object registry (`Nvn::objs`) kept every `nvnBuffer` the game initialised. The game makes several thousand buffers per frame (about 2 700 on average over the first 6 000 frames) and does not finalize them (an NVN buffer is a plain struct in the title's memory), so the registry held 28 million buffers, with their pool references, after 17 000 frames. A buffer is now only the guest struct (pool, offset, size, address); it has no host object. `NXRT_NVN_STATS=1` prints the registry by type (`host objects`) after the resident memory line, which is how this was found; `tests/nvn_gl_test.cpp` initialises 1 000 buffers and fails if the registry grows.

Measured after the fix (Symphonia Remastered USA, the save route of `tools/routes/symphonia-usa-save.args`, then left idle):

| | idle in | length | resident memory |
|---|---|---|---|
| Linux (Ryzen, RX 7800 XT, `--time-scale 4 --no-present`) | save menu | 121 000 frames after the route, 25 min, 51 samples of 30 s | 2 804 - 2 807 MiB; registry 961 objects throughout |
| Windows (i7-6700K, GTX 980, real time, `--no-present`) | save menu ("Overwrite game data in Slot 1?") | 37 500 frames, 21 min (`samples.csv`, every 10 s, from 310 s to 1 562 s) | working set 1 972 - 1 987 MB, private bytes 5 889 - 5 910 MB (the guest's reserved memory) |
| Windows, longer route that saves and returns to the field | the field after saving | 17.5 min | working set 1 091 MB, private 4 065 - 4 068 MB, constant |

Before the fix the same route reached 5 GB by frame 17 000.

Real time: the game paces its logic to 30 fps. Headless with `--no-present` the Windows machine holds 29.6 fps on average over the idle runs (30.0 on most 30 s lines), so a frame-numbered route takes frames / 30 seconds there (the save route reaches the save menu after 4.5 minutes, the whole save route after 16). `--time-scale 4` is for Linux only (Windows is CPU-bound above about 1.5x).

## Classroom frame: the dark cross on the left wall

The dark, cross-shaped patch on the left wall of the Iselia classroom (next to the blue-haired girl's head) is the game's own silhouette (a hole in the wall with two crossed boards in front of it, as on the PS2); it is not a rendering defect. The frame was rendered again with the fixed build and checked at full resolution (route `symphonia-usa-save.args` from a save folder that only holds the EULA acceptance, Linux `--time-scale 4`, frame 12000): the hair of Lloyd, Colette, Genis, the girls and the boys, and their transparent edges, show no black patch, halo or missing texture.

## EULA screen

The End User License Agreement (fresh save folder, `--press A 5000 20`, frame 6500 in real time) renders with its "Accept" / "Decline" labels on Windows as on Linux: small block-linear BC3 textures (a label is 116 x 40 texels or so) use block height 1, 2, 4... according to their rows, and `nvn_gl_test` checks eight sizes (hand-checked against the game's own textures). Verified on the Windows machine with a screenshot of frame 6500.
