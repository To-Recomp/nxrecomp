# nxrecomp

Nintendo Switch (AArch64, NVN) static recompilation toolkit

Front end (NSO/NRO loader, A64 decoder, analysis, C++ code generator) and run-time (HorizonOS kernel and service HLE, NVN to host GPU).

Bring your own game: nothing derived from a game is stored in this repository, and no decryption code or key is either. The player supplies an already decrypted game (see `docs/INPUT.md`).

Status: front end and run-time in development. See `CONTEXT.md` for the vocabulary and rules.

## Front end (`src/a64_*`, `src/analysis*`, `src/codegen*`, tool `nx-gen`)

`nx-gen <exefs_dir> <out_dir> [--modules rtld,main,sdk] [--files N]` translates the plain NSO modules of a title (default `rtld,main,sdk`, translated together as one program) into C++ in `<out_dir>`: `gen_NNNN.cpp` (functions `void f_<hexaddr>(nxrt::Ctx&)`, split in N files for parallel compilation), `gen_program.cpp` (`nxrt::nxrt_generated_program()`: per-module dispatch tables over the code range, exports from `.dynsym`, entry), and a `CMakeLists.txt` (library `nx_generated`, links `nxrt_ops`; strict FP flags). Nothing generated belongs in git.

Load addresses are those of `nxrt::layout_modules` (first module at `0x08000000`, each next one after the previous image incl. BSS, page aligned); for the USA Tales of Symphonia Remastered exefs: rtld `0x8000000`, main `0x8004000`, sdk `0x9e33000`. The `.rela.dyn`/`.rela.plt` relocations of every module (RELATIVE, GLOB_DAT, JUMP_SLOT, ABS64) are applied to the analysis image, so vtables and function-pointer tables hold final addresses.

Analysis (`analysis.cpp`): functions come from the entry point, `.dynsym` exports, `bl` targets, tail calls (`b` to a known entry or outside a function, or into code already owned by another function), aligned pointers into text found in rodata/data, code addresses built with `adrp+add`/`adr`, `stp ..,[sp,#-N]!`/`sub sp,sp,#N` prologues after a block end (`prologue-scan`), and the first decodable instruction of every remaining uncovered run (`gap-scan`: code only reachable through run-time computed pointers, such as lazy-binding stubs). `br` through a jump table is resolved by abstract interpretation of `adr/adrp/add/ldr/ldrsw/ldrb/ldrh` (word/half/byte offsets, `lsl`, extend) with the bound taken from the preceding `cmp #N; b.hi/b.hs/...`; the table base may be set up in an earlier block. Noreturn functions are inferred (no exit) and PLT stubs bound to `abort`, `__cxa_throw`, `nn::diag::detail::Abort*` etc. are noreturn; a `bl` followed by an inline data word (callee consumes `lr`) is a call with no fall-through. The counts per origin are printed (`NX_DEBUG=1` lists undecodable words and shared code, `NX_WHO=<hex>` lists the functions containing an address, `NX_GOT=<hex>` names a GOT slot).

Generated code semantics: guest registers live in `Ctx` (`c.x[]`, `c.v[]`, NZCV as four bytes), memory is `c.mem + address`, W writes zero-extend, flags follow the ARM pseudocode (`ops::add_flags`...). Direct calls are C++ calls; `blr`, unresolved `br`, tail calls to unknown targets go through `nxrt_dispatch`. Exclusive monitors use `Ctx::excl_*` with a host compare-and-swap of the value seen by the load-exclusive; `ldar/stlr/dmb/dsb` use seq-cst host atomics/fences; LSE (`ldadd..`, `swp`, `cas`, `casp`) use host atomics (128-bit pairs share one global lock). Scalar FP and NEON use `FPCR` rounding/flush-to-zero mirrored on the host (`ops::fpcr_write`), ARM NaN propagation and default NaN, saturation flag `QC` and `IOC/DZC/IXC` accumulation in `FPSR` (IXC/UFC/OFC are approximate). Generated code and `ops*.cpp` must be built with `-frounding-math -ffp-contract=off` (`/fp:strict`): the CMake helpers do. No scheduling polls are emitted: guest threads are host threads running in parallel (a poll at back-edges would only be needed for a cooperative scheduler, which this run-time does not use). Anything not translated aborts loudly: `nxrt_undefined` (encoding + pc) or `ops::fatal` naming the unsupported NEON form.

Instruction coverage: every word that analysis reaches in rtld/main/sdk decodes and translates. The decoder agrees with Capstone on all 2.81 M text words of the three modules (`tools/decode_check.py`: 0 words we reject that Capstone decodes, 0 we accept that it rejects). Families: all integer data processing (shifts, extends, bitfield, `extr`, `csel`/`ccmp`, multiply-add, `udiv/sdiv`, `clz/cls/rbit/rev`, `crc32*`), every load/store addressing mode, pairs, literals, exclusives, acquire/release, LSE atomics, prefetch/barriers/`dc zva`, system registers (`nzcv`, `fpcr`, `fpsr`, `tpidr_el0`, `tpidrro_el0`, `cntfrq_el0`, `ctr_el0`, `dczid_el0` inline; the rest via `nxrt_sysreg_*`), scalar FP (arithmetic, fused, compare, convert incl. half, fixed-point, `frint*`, `fmov`), Advanced SIMD (integer/FP three-same, three-different, two-register misc, across lanes, pairwise, copy, modified immediate, shift immediate, indexed, permute, `ext`, `tbl/tbx`, `ld1..ld4/st1..st4` multiple/single/replicate with post-index) and the AES/SHA1/SHA256 extensions. Not supported (fail loudly): half-precision data processing (FEAT_FP16), `FPCR.AHP`, `ldtr/sttr` privilege semantics (treated as plain `ldur/stur`), pointer authentication beyond hints (treated as `nop`), SVE.

Limits: `ret`/`br x30` return from the host function, so a callee that rewrites `x30` to return elsewhere only works when the generator sees the idiom (`bl` + inline data). Indirect `br` that is neither a recognized jump table nor a tail call aborts at run time naming the target. Guest recursion uses the host stack (run-time threads need large stacks). Unaligned atomics are not guest-faithful. Host rounding of `FPSR.IXC/UFC` for vector forms is not modelled.

### Tests

`ctest` runs `a64_test` (hand-assembled vectors for the decoder, flag/shift/bitfield/CRC/FP helpers with hand-computed expected values, analysis of a hand-built program with a bounded jump table and noreturn inference, generated switch) and `difftest_quick` (the differential test below with few encodings; skipped when Python, Unicorn or Capstone are missing).

`tools/difftest.py` is the correctness bar: for ~70 encoding families it draws random encodings, keeps those Unicorn (AArch64, Cortex-A57 model; `--cpu max` for LSE) executes, translates them with `nx-gen --test-words`, compiles one function per encoding into `tests/diff/harness.cpp`, runs random register/vector/NZCV/FPCR/memory states (special FP values, NaNs, denormals, all rounding modes, FZ, DN) and compares x/v registers, sp, NZCV, FPSR cumulative bits, FPCR, the next pc and a 12 KB memory window. Setup: `python3 -m venv /var/tmp/uc-venv && /var/tmp/uc-venv/bin/pip install unicorn capstone`, then `python3 tools/difftest.py --nxgen <build>/nx-gen --root . --work /var/tmp/nx-diff [--words 100 --states 5 --families REGEX --cpu a57|max]`. `tools/decode_check.py` cross-checks the decoder with Capstone on real modules. Known reference deviations excluded from the comparison: Unicorn zero-extends the operand of byte/half/word `ldsmax/ldsmin` (wrong; covered by hand-computed unit tests).

`cmake -DNXRT_GENERATED_DIR=<nx-gen output>` additionally builds `nx_gen_check`, the whole generated program linked against `tests/stub_runtime.cpp` (compile/link check; every hook aborts).

## Run-time (`runtime/`, library `nxrt_runtime`)

The Horizon process the recompiled code runs in: a flat 512 GiB guest address space (AS39), a kernel with real host threads, handle table, address arbiter, IPC and HLE services. `nx-run <exefs> --romfs <dir> [--save <dir>] [--headless] [--log-services] [--trace-svc] [--language <code>] --program <generated library>` starts a program; a generated project can also link `nxrt_runtime` and call `nxrt::runner_main(argc, argv, &nxrt::nxrt_generated_program())`. A shared library program exports `extern "C" const nxrt::GeneratedProgram* nxrt_program_entry()`.

Guest address space (deterministic, `runtime/include/nxrt/kernel.hpp`, namespace `layout`):

| range | use |
|---|---|
| `0x04000000` | trampoline region: addresses of host (HLE) functions, `Process::register_host_function` |
| `0x08000000` | NSO images in the order `rtld, main, subsdk*, sdk` (text RX, rodata R, data+bss RW), also the ASLR region base |
| `0x1000000000` | alias region (64 GiB): shared memory views, `MapPhysicalMemory` |
| `0x2000000000` | heap region (`SetHeapSize`) |
| `0x3000000000` | stack region (`MapMemory` destinations) |
| `0x4000000000` | thread-local pages (0x200 bytes per thread, IPC buffer in the first 0x100) |
| `0x4100000000` | main thread stack (`main.npdm` stack size) |

Memory is reserved once (`mmap(PROT_NONE, MAP_NORESERVE)` / `VirtualAlloc(MEM_RESERVE)`) and committed on demand; a Horizon-style state map answers `QueryMemory`. `MapMemory`/`UnmapMemory` do not alias pages (the reservation is flat): content is copied at map and copied back at unmap while the source stays inaccessible. Shared memory is written by the host through `KSharedMemory::write`, which updates every guest view; guest writes to a view are not seen by the host.

Process start: modules are mapped at the `layout_modules` addresses, `main.npdm` is parsed (title id, main thread priority/core/stack size, service access list, thread priority and core ranges, SVC mask, handle table size), the main thread starts at `rtld`'s first instruction with `x0 = 0`, `x1 = main thread handle`, `tpidrro_el0 = TLS`.

Implemented SVCs (every other number aborts with `unimplemented SVC 0x..`):
`01 SetHeapSize, 02 SetMemoryPermission, 03 SetMemoryAttribute, 04 MapMemory, 05 UnmapMemory, 06 QueryMemory, 07 ExitProcess, 08 CreateThread, 09 StartThread, 0A ExitThread, 0B SleepThread, 0C/0D Get/SetThreadPriority, 0E/0F Get/SetThreadCoreMask, 10 GetCurrentProcessorNumber, 11 SignalEvent, 12 ClearEvent, 13/14 Map/UnmapSharedMemory, 15 CreateTransferMemory, 16 CloseHandle, 17 ResetSignal, 18 WaitSynchronization, 19 CancelSynchronization, 1A ArbitrateLock, 1B ArbitrateUnlock, 1C WaitProcessWideKeyAtomic, 1D SignalProcessWideKey, 1E GetSystemTick, 1F ConnectToNamedPort, 21 SendSyncRequest, 22 SendSyncRequestWithUserBuffer, 24 GetProcessId, 25 GetThreadId, 26 Break, 27 OutputDebugString, 28 ReturnFromException (aborts), 29 GetInfo (ids 0-8, 9, 10-18, 20-24, 0xF0000002), 2A/2B Flush*Cache, 2C/2D Map/UnmapPhysicalMemory, 30/31/37 GetResourceLimit{Limit,Current,Peak}Value, 32 SetThreadActivity (run only), 34 WaitForAddress, 35 SignalToAddress, 36 SynchronizePreemptionState, 40 CreateSession, 41 AcceptSession, 43/44 ReplyAndReceive(+WithUserBuffer), 45 CreateEvent, 53 CreateInterruptEvent (never signalled), 70 CreatePort, 71 ManageNamedPort, 72 ConnectToPort`.
`Process::override_function(addr, fn)` replaces a guest function by a host function for calls that go through the dispatcher.
Not implemented (abort): `20 SendSyncRequestLight, 23 SendAsyncRequestWithUserBuffer, 33 GetThreadContext3, 42 ReplyAndReceiveLight`, all debug/process/device-address-space/code-memory SVCs.

Threads: one host thread per guest thread; the kernel lock plus per-thread condition variables give deterministic wake order (guest priority, then arrival). Mutexes (`ArbitrateLock/Unlock`), condition variables (`WaitProcessWideKeyAtomic/SignalProcessWideKey`) and `WaitForAddress/SignalToAddress` follow the kernel algorithms (handle values stored in the user word, listener bit `0x40000000`). Limits: no priority inheritance, no core affinity (threads run in parallel on the host), `SetThreadActivity(pause)` and `GetThreadContext3` abort, a thread that never enters the kernel cannot be terminated by `ExitProcess`.

IPC: `ipc.hpp` is the HIPC/CMIF codec (A/B/W/X/C descriptors, handle descriptors, pid, domains, control commands), `services.hpp` the service framework: a service is an `Interface` subclass registering `cmd(id, "Name", &T::Handler)`; handlers pop arguments (`c.pop<T>()`), use buffers (`c.in_buf(i)`, `c.out_buf(i)`), push results and return objects (`c.out_object`). Unknown commands abort with `unimplemented IPC command: service '<name>' command <n>`; `--log-services` prints every request and result. Guest-hosted servers (`CreateSession`/`ReplyAndReceive`) work for in-process sessions with CMIF-agnostic message copying.

Services (`sm:` is the only named port; `sm:GetService` aborts naming any other service):

| service | state |
|---|---|
| `sm:` | Initialize, GetService (names outside the main.npdm access list return ResultNotAllowed 0x1015; allowed but unimplemented names abort), TIPC and CMIF |
| `fsp-srv` | SetCurrentProcess, OpenDataStorageByCurrentProcess (RomFS image built from `--romfs`), OpenSaveDataFileSystem (+System id, +ReadOnly), CreateSaveDataFileSystem (no-op: directories are created on open), access-log stubs; IFileSystem (create/delete/rename/open file and directory, entry type, free space, commit), IFile, IDirectory, IStorage on host files under `--save` |
| `lm` | OpenLogger, Log (guest log lines are printed as `[guest-log]`) |
| `set` | language and region code queries (`--language`) |
| `apm` | OpenSession, GetPerformanceMode, performance configuration |
| `appletOE`/`appletAE` | OpenApplicationProxy, ICommonStateGetter (focus, operation mode, messages, resolution), ISelfController, IWindowController, IAudioController, IApplicationFunctions (language, display version, NotifyRunning...) |
| `hid` | applet resource and shared memory fed at 60 Hz from the host input back end and from scripted input (`--press BTN SEC HOLD`, `--stick LX LY SEC HOLD`): npad style set, joy assignment and the active style's lifo (FullKey @0x28, Handheld @0x378, JoyDual @0x6C8, JoyLeft @0xA18, JoyRight @0xD68 of the npad entry at 0x9A00 + n*0x5000; 17-entry ring, tail+1 mod 17, count saturating at 16, sampling numbers incrementing, timestamp = system tick), npad configuration commands. Colours, device type, system properties, battery and six-axis lifos are not written (unverified) |
| `vi:u`, `vi:m` | display service: OpenDisplay, resolution (1920x1080), OpenLayer/CreateStrayLayer (parcel with a `dispdrv` binder id), vsync event, hosbinder relay (`TransactParcel` aborts: NVN is provided by the run-time) |
| `nvdrv`, `nvdrv:a` | Open/Close/Ioctl/Ioctl2/Ioctl3/QueryEvent/Initialize/SetClientPID/FinishInitialize; devices `/dev/nvmap` (create, alloc, free, param, from-id, get-id), `/dev/nvhost-ctrl-gpu` (characteristics, tpc masks, zcull, vsms, slot mask, gpu time, events), `/dev/nvhost-as-gpu` (GPU VA allocator: alloc/free space, map/unmap buffer, VA regions), `/dev/nvhost-gpu` (channel setup: nvmap fd, gpfifo alloc with syncpoint fence, object context, priority; SUBMIT_GPFIFO aborts), `/dev/nvhost-ctrl` (syncpoints and fence events: every fence counts as reached, the NVN layer finishes each submission before it returns), `/dev/nvhost-nvdec` and `-vic` (host1x command streams are executed: NVDEC decodes VP9 with libvpx, VIC converts the pictures into the game's surface; see `docs/VIDEO.md`), `-nvjpg`, `-msenc` (channel setup, command buffer mapping, submissions accepted as complete without work). State is in `nxrt::NvState` (`nvdrv.hpp`). Other nodes/ioctls abort naming device and code |
| `audout:u` | IAudioOut with queued PCM16 buffers played through SDL (or consumed in real time without a device) |
| `audren:u` | registered, aborts on its first command (the CRI Atom library may use it: the abort names the command) |
| `time:u`, `time:s` | standard user/network/local clocks (UTC), steady clock, time zone service (calendar times in the host's time zone) |
| `mm:u` | multimedia clock requests: granted at once |
| `pctl`, `acc:u0`, `csrng`, `aoc:u` | minimal single-user answers, random bytes, no add-on content |

### Test tools of `nx-run`

They exist to reach a game state quickly and reproducibly on a headless machine. Results obtained with them must say so.

| option | effect |
|---|---|
| `--time-scale N` | the guest clock (`GetSystemTick`, time:u/s, time shared memory), `SleepThread`, `WaitSynchronization`/`WaitProcessWideKey`/`ReplyAndReceive` timeouts, the vi vsync event, the hid sampling, audout/audren release pacing and the present pacing all run N times faster (0.1..100, `--headless` only: a real audio device cannot follow). The game's own 30 fps pacing therefore shrinks N-fold as long as the CPU keeps up. |
| `--no-present` | no window; pixels are read back from the GPU only for screenshots (headless already skips the read-back unless a screenshot is due). |
| `--pad-clock frames` | `--press`/`--stick`/`--screenshot`/`--poke` times are numbers of presented frames instead of seconds, so scripts are deterministic against the game's own progress and independent of host speed. |
| `--control FILE` | Live pad input: lines appended to FILE while the game runs (`press BTN HOLD [AT]`, `stick LX LY HOLD [AT]`; AT is an absolute time like `--press`'s, default: the moment the line is read) are queued like `--press`/`--stick`. UTF-16/BOM output from Windows shells is tolerated. Lets a person or script drive the game interactively with screenshots. |
| `--poke ADDR[/SIZE] VALUE FRAME` | writes 1, 2, 4 (default) or 8 bytes of guest memory once FRAME frames have been presented (reaching a test state; unmapped addresses abort). |

## Graphics (`runtime/nvn/`, library `nxrt_nvn`, details in `docs/NVN.md`)

The game's NVN driver is replaced: `nvnBootstrapLoader` is overridden and hands out host implementations of the NVN functions (493 of the 535 the game requests; the rest abort naming themselves when called: compute, transform feedback, tessellation, image bindings, storage buffers, `DrawTexture`, virtual/sparse memory...), executed on a worker thread that owns an OpenGL 4.5 core context (EGL surfaceless / hidden WGL window, loaded at run time). Command buffers are recorded host-side and played back at `nvnQueueSubmitCommands`; vertex, index and uniform data are read from guest memory at draw time, textures are host objects (only *packaged* textures are de-swizzled from guest memory, once). Shaders are Maxwell SASS translated to GLSL (`runtime/nvn/shader/`): the vertex/fragment subset the shipped shaders use, with unsupported opcodes aborting with name and shader hash. Frames reach the front end as RGBA8 through `nxrt::nvn::Presenter`; `nx-run ... --screenshot <sec> <file.png> [--log-nvn]` writes the first frame presented after `<sec>` seconds. Performance: all fixed-function state is re-applied per draw and presentation is a GL read-back (see `docs/NVN.md`). Tests: `nvn_gl_test`, `nvn_shader_test`, `nvn_table_test` (GPU tests skip with exit code 77 without OpenGL 4.5; ctest runs them on llvmpipe).

Host back ends: `HostBackend` provides controller input and audio sinks. SDL2 (found on the system, or downloaded with `-DNXRT_FETCH_SDL=ON`) reads the first game controller, falling back to the keyboard (arrows d-pad, WASD left stick, K/J/I/U = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter/Backspace = +/-; needs the window owner to pump events); `--headless` selects the null back end.

Diagnostics: `--log-services` (every IPC call; romfs reads with file name; fs paths), `--trace-svc`, `--watchdog <s>`, `--dump-threads <s>` with `--peek <addr>` (also prints, per interval, each thread's time inside supervisor calls — blocking waits included — and the slowest IPC commands, to tell a thread waiting from one computing), `--verify-romfs-reads <n>` (compares sampled reads with the host files).

Tests (`ctest`): `ipc_test` (all descriptor kinds, hand-computed bytes), `memory_test`, `handle_test`, `sync_test` (arbiter, condition variables, WaitForAddress, events with real threads), `fs_test` (RomFS image checked by an independent reader, file services on a temp directory), `services_test` (CMIF-level calls of the services above), `fake_guest_test` (synthetic exefs, loader, SVCs, IPC bytes, domains, guest threads and guest-hosted sessions driven by C++ functions registered through the same dispatch table the generator emits). `nso-info --npdm main.npdm` prints the process parameters of a title.

## Performance

`docs/PERF.md`: profiling (`--profile`), what frame rate the game asks for, measured numbers.

## Windows

Cross-build with Zig, deploy and run over SSH, routes, measured state: `docs/WINDOWS.md`.
