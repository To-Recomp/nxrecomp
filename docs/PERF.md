# Performance and frame rate

## What the game asks for

`--profile <sec>` prints, every `<sec>` seconds, the frame time split by phase (guest blocked in NVN, worker idle, command execution, state preparation, uploads,
texture sync, GL fence waits, readback, pacing) and a histogram of the present intervals the game asks for (`nvnWindowSetPresentInterval`, in refreshes of
16.7 ms). `tools/perf/profile_table.py LOG --scene name=LO-HI ...` summarises the windows per scene; `tools/perf/compare_shots.py` compares screenshot folders.

Tales of Symphonia Remastered (USA, Switch) presents with **interval 2 in every window of the whole save route** (opening movie, title, classroom, village,
field battle, save menu; 100 % of ~35 000 presented frames, real time, Linux): the real game runs at 30 fps and the port reproduces it (29.9-30.0 fps).
Nothing in the route asks for 60. The game's logic follows the clock, not the frame count (at interval 1 the movie and the title take twice as many frames).

`--present-interval 1` presents every refresh instead: the game then renders 60 frames per second. This is an enhancement, not what the real game does; it is
off by default. A frame-numbered route needs `tools/routes/scale-route.py 2 route.args` in that mode.

## Native rate: 30 fps in every scene, including battle and field

The histogram of `--profile` over the whole save route (Linux, real time, final build) is `2: N` in every window: movie 4194 frames, classroom 9600, village
1800, first battle 1800 (windows of 20 s, all asked for interval 2). The port runs them at 30.0 fps. `--present-interval 1` is an **opt-in high-refresh mode**
(60 fps), not what the real game does. Caveat: the game's logic follows the clock (movie, title and text timing double their frame counts), so a
frame-numbered route must be scaled (`tools/routes/scale-route.py 2`), and a scripted story event can desynchronise: with the scaled route the first
battle was never reached on Linux or Windows (also not by 15 000 frames of walking in `route3`, i.e. no encounter), so **battle at 60 fps is not measured**.

## Measured (route `symphonia-usa-save.args`, headless, `--no-present`, real time, 20 s windows)

Linux (Ryzen, RX 7800 XT), native 30 fps, final build (ms per frame; the GPU thread does exec, then waits for the GL fence):

| scene | fps | p99 frame | exec | GL fence wait (GPU) |
|---|---|---|---|---|
| movie | 30.0 | 33.4 ms | 0.5 | 3.1 |
| classroom | 30.0 | 33.4 | 1.8 | 5.9 |
| village | 30.0 | 33.4 | 1.9 | 6.9 |
| battle | 30.0 | 33.5 | 4.4 | 6.4 |

Before the changes (same machine): 29.9 / 30.0 / 30.0 / 29.8 fps; battle exec 4.0 ms + fence wait 5.6 ms. With `--time-scale 4` (capacity test, not real time)
the old build reached 118 fps (movie, classroom, village) and 99-110 fps (battle), i.e. about 1.7x headroom over 60 in battle.

`--present-interval 1`, real time, route scaled by 2, final build (battle excluded, see above):

| scene | Linux fps (p99 frame) | Windows i7-6700K / GTX 980 fps (p99 frame) | Windows exec per frame |
|---|---|---|---|
| movie | 59.9 (16.7 ms) | 59.5 (17.0) | 2.5 ms |
| classroom | 60.0 (16.8) | 59.9 (17.9) | 4.7 |
| field/village | 60.0 (16.7) | 59.9 (17.0) | 3.3 |

Windows before/after at `--present-interval 1` (same exe; before = `NXRT_NVN_SYNC_FENCES=1 NXRT_NVN_NO_STATE_CACHE=1 NXRT_DEFAULT_TIMER=1`):

| scene | before fps (frame ms) | after fps (frame ms) |
|---|---|---|
| movie | 58.7 (17.0) | 59.5 (16.7) |
| classroom | 44.1 (22.7) | 59.9 (16.7) |
| field | 47.6 (21.0) | 59.9 (16.7) |

At the game's native 30 fps both are 30 (the game paces itself); the gain shows only in the high-refresh mode. Windows at native 30 fps, final build:

| scene | fps | exec per frame | GL fence wait |
|---|---|---|---|
| movie | 29.8 | 3.0 ms | 1.5 |
| classroom | 29.9 | 5.7 | 1.1 |
| village | 30.0 | 5.1 | 1.2 |
| battle | 29.1 | 9.0 (state preparation 8.1) | 1.3 |

Battle is the heaviest scene on Windows (about 1200 draws per frame): 10.3 ms of work per frame leaves little more than 6 ms before 60 fps, and the 29.1 fps
shows a few frames above 34 ms. 60 fps in battle on Windows is therefore **not established**; the limiting phase is state preparation on the GPU thread
(per-draw GL state, bindings and vertex setup), not the GPU.

Not measured: battle at 60 fps, windowed presentation (`--readback` only measures the read-back; the Windows host has no logged-in desktop), the title
screen alone. Reproduce the old behaviour with `NXRT_NVN_SYNC_FENCES=1 NXRT_NVN_NO_STATE_CACHE=1 NXRT_DEFAULT_TIMER=1`.

Verification of the tests: `nvn_cache_test` fails when the invalidation of cached state after clears is removed (the draw after a red-only clear keeps the
red-only mask) and when the display thread does not wait for the present interval; the whole ctest (19 tests) passes.

## What changed

* GL fences are polled, not waited for (`Gpu::fence`); a present keeps at most two frames in flight; the worker never sleeps for pacing: a display thread
  waits for the present interval (`PresentPacer`), calls the presenter and returns the window texture.
* GL state shadows: fixed-function state is applied only when its inputs changed (cleared after clears), program stages, vertex attributes and streams,
  uniform ranges, texture units and framebuffer binding are bound only when different; views and samplers use hashed binary keys.
* Windows: `raise_timer_resolution()` (1 ms timer, no power-throttling of timers).
* Tools: `--profile`, `--present-interval`, `--readback`, `--screenshot-burst`, `tools/perf/*`, `tools/routes/scale-route.py`.
* Tests: `nvn_profile_test` (percentiles, pacing math), `nvn_cache_test` (state after a clear, rewritten uniform buffer, fence waited by its own queue).
