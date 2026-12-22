# nxrecomp

Nintendo Switch (AArch64, NVN) static recompilation toolkit

Front end (NSO/NRO loader, A64 decoder, analysis, C++ code generator) and run-time (HorizonOS kernel and service HLE, NVN to host GPU).

Bring your own game: nothing derived from a game is stored in this repository, and no decryption code or key is either. The player supplies an already decrypted game (see `docs/INPUT.md`).

Status: front end and run-time in development. See `CONTEXT.md` for the vocabulary and rules.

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
Not implemented (abort): `20 SendSyncRequestLight, 23 SendAsyncRequestWithUserBuffer, 33 GetThreadContext3, 42 ReplyAndReceiveLight`, all debug/process/device-address-space/code-memory SVCs.

Threads: one host thread per guest thread; the kernel lock plus per-thread condition variables give deterministic wake order (guest priority, then arrival). Mutexes (`ArbitrateLock/Unlock`), condition variables (`WaitProcessWideKeyAtomic/SignalProcessWideKey`) and `WaitForAddress/SignalToAddress` follow the kernel algorithms (handle values stored in the user word, listener bit `0x40000000`). Limits: no priority inheritance, no core affinity (threads run in parallel on the host), `SetThreadActivity(pause)` and `GetThreadContext3` abort, a thread that never enters the kernel cannot be terminated by `ExitProcess`.

IPC: `ipc.hpp` is the HIPC/CMIF codec (A/B/W/X/C descriptors, handle descriptors, pid, domains, control commands), `services.hpp` the service framework: a service is an `Interface` subclass registering `cmd(id, "Name", &T::Handler)`; handlers pop arguments (`c.pop<T>()`), use buffers (`c.in_buf(i)`, `c.out_buf(i)`), push results and return objects (`c.out_object`). Unknown commands abort with `unimplemented IPC command: service '<name>' command <n>`; `--log-services` prints every request and result. Guest-hosted servers (`CreateSession`/`ReplyAndReceive`) work for in-process sessions with CMIF-agnostic message copying.

Services (`sm:` is the only named port; `sm:GetService` aborts naming any other service):

| service | state |
|---|---|
| `sm:` | Initialize, GetService |
| `fsp-srv` | SetCurrentProcess, OpenDataStorageByCurrentProcess (RomFS image built from `--romfs`), OpenSaveDataFileSystem (+System id, +ReadOnly), CreateSaveDataFileSystem (no-op: directories are created on open), access-log stubs; IFileSystem (create/delete/rename/open file and directory, entry type, free space, commit), IFile, IDirectory, IStorage on host files under `--save` |
| `lm` | OpenLogger, Log (guest log lines are printed as `[guest-log]`) |
| `set` | language and region code queries (`--language`) |
| `apm` | OpenSession, GetPerformanceMode, performance configuration |
| `appletOE`/`appletAE` | OpenApplicationProxy, ICommonStateGetter (focus, operation mode, messages, resolution), ISelfController, IWindowController, IAudioController, IApplicationFunctions (language, display version, NotifyRunning...) |
| `hid` | applet resource and shared memory fed at 60 Hz from the host input back end (npad 0, FullKey lifo), npad configuration commands. Device type/properties/battery/six-axis fields are not written (unverified) |
| `vi:u` | display service: OpenDisplay, resolution (1920x1080), OpenLayer/CreateStrayLayer (parcel with a `dispdrv` binder id), vsync event, hosbinder relay (`TransactParcel` aborts: NVN is provided by the run-time) |
| `nvdrv`, `nvdrv:a` | Initialize, Open, Close, QueryEvent (never signalled), SetClientPID; every ioctl aborts naming device and code |
| `audout:u` | IAudioOut with queued PCM16 buffers played through SDL (or consumed in real time without a device) |
| `audren:u` | registered, aborts on its first command (the CRI Atom library may use it: the abort names the command) |
| `time:u`, `time:s` | standard user/network/local clocks, steady clock, time zone service (always UTC) |
| `pctl`, `acc:u0`, `csrng`, `aoc:u` | minimal single-user answers, random bytes, no add-on content |

Host back ends: `HostBackend` provides controller input and audio sinks. SDL2 (found on the system, or downloaded with `-DNXRT_FETCH_SDL=ON`) reads the first game controller, falling back to the keyboard (arrows d-pad, WASD left stick, K/J/I/U = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter/Backspace = +/-; needs the window owner to pump events); `--headless` selects the null back end.

Tests (`ctest`): `ipc_test` (all descriptor kinds, hand-computed bytes), `memory_test`, `handle_test`, `sync_test` (arbiter, condition variables, WaitForAddress, events with real threads), `fs_test` (RomFS image checked by an independent reader, file services on a temp directory), `services_test` (CMIF-level calls of the services above), `fake_guest_test` (synthetic exefs, loader, SVCs, IPC bytes, domains, guest threads and guest-hosted sessions driven by C++ functions registered through the same dispatch table the generator emits). `nso-info --npdm main.npdm` prints the process parameters of a title.
