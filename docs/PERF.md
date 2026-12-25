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

## Measured (route `symphonia-usa-save.args`, headless, `--no-present`, real time, 20 s windows)

Linux (Ryzen, RX 7800 XT), default (game asks for 30 fps), before the changes below:

| scene | fps | worker exec | GL fence wait | pacing sleep |
|---|---|---|---|---|
| movie | 29.9 | 0.6 ms | 2.9 ms | 29.8 ms |
| classroom | 30.0 | 2.5 | 4.9 | 25.9 |
| village | 30.0 | 1.9 | 4.9 | 26.5 |
| battle | 29.8 | 4.0 | 5.6 | 23.9 |

Frame work (exec + fence wait) is at most 10 ms of the 33 ms frame. With time scale 4 the same build reached 118 fps (movie, classroom, village) and 99-110
fps (battle), so 60 fps has about 1.7x headroom on Linux.

`--present-interval 1`, real time (`tools/routes/scale-route.py 2`), after the changes (async fences, state caches, display thread):

| scene | Linux fps (p99 frame) | Windows i7-6700K / GTX 980 fps (p99 frame) |
|---|---|---|
| movie | 59.8 (16.8 ms) | 59.5 (19.9 ms) |
| classroom | 59.9 (16.8) | 59.8 (17.9) |
| village | 59.9-60.0 (16.8) | 59.8 (17.9) |

Windows per frame at 60 fps: exec 4.7 ms (classroom), 3.9 ms (village), pacing slack 11.5-12 ms. Linux with the old fence code at 60 fps: GL fence wait
5.6-6.3 ms, slack about 9 ms; with async fences the worker no longer waits for the GPU (slack 14.6 ms).

**Not measured / open**: battle at 60 fps (the 2x route does not meet a random encounter; the ratio above is only the time-scaled capacity), the Windows
before/after table (the legacy-toggle run was cancelled), windowed presentation (`--readback` only measures the read-back), title scene on its own.
Reproduce the old behaviour with `NXRT_NVN_SYNC_FENCES=1 NXRT_NVN_NO_STATE_CACHE=1 NXRT_DEFAULT_TIMER=1`.

## What changed

* GL fences are polled, not waited for (`Gpu::fence`); a present keeps at most two frames in flight; the worker never sleeps for pacing: a display thread
  waits for the present interval (`PresentPacer`), calls the presenter and returns the window texture.
* GL state shadows: fixed-function state is applied only when its inputs changed (cleared after clears), program stages, vertex attributes and streams,
  uniform ranges, texture units and framebuffer binding are bound only when different; views and samplers use hashed binary keys.
* Windows: `raise_timer_resolution()` (1 ms timer, no power-throttling of timers).
* Tools: `--profile`, `--present-interval`, `--readback`, `--screenshot-burst`, `tools/perf/*`, `tools/routes/scale-route.py`.
* Tests: `nvn_profile_test` (percentiles, pacing math), `nvn_cache_test` (state after a clear, rewritten uniform buffer, fence waited by its own queue).
