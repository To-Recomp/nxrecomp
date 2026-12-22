# nxrecomp

Static recompiler and run-time for Nintendo Switch (Horizon OS, AArch64) games. Game-agnostic: per-game facts live in the game repository (`tos-recomp` for Tales of Symphonia Remastered).

## Language

- **NSO**: Horizon's executable module (`rtld`, `main`, `subsdk0..9`, `sdk`). Header `NSO0`, three segments (text, rodata, data) that may be LZ4-compressed, BSS size, build id, `.dynstr/.dynsym` ranges. The player supplies them **already extracted** from the NSP/XCI (the `exefs` folder) together with the `romfs` folder.
- **Module set**: the NSOs of one title, mapped in order one after another, `rtld` first. The process starts at `rtld`'s first instruction with x0 = 0 and x1 = the main thread handle; `rtld` relocates the other modules by their `MOD0` header and jumps to `main`'s entry.
- **Guest function**: a range of code found by analysis, emitted as `void f_<addr>(Ctx&)`.
- **Import (host function)**: a guest address in the reserved trampoline region whose implementation is C++ (`GuestFn`). SVCs, NVN entry points and anything else the run-time provides go through this mechanism.
- **Dispatch table**: flat table over the code range, `GuestFn` per 4-byte slot; indirect calls (`blr`, `br`) look the target up in it and fall back to the host-function registry.
- **Service**: an IPC server of Horizon the game talks to through `svcSendSyncRequest` (sm:, fsp-srv, hid, vi, nvdrv, audout...). Implemented in C++ in the run-time, session handles are kernel objects.
- **NVN**: the Switch's native GPU API. The game obtains a function table through `nvnBootstrapLoader`; the run-time provides that table.
- **Process**: the run-time object for one running title (`nxrt::Process`): guest memory, handle table, kernel lock, threads, services, host back end. One kernel mutex protects all wait lists; every guest thread blocks on its own condition variable.
- **Guest thread**: a host thread (explicit 64 MiB stack) running generated functions with its own `Ctx`; created by `svcCreateThread`/`StartThread`, ended by `svcExitThread` (an exception unwinds the host stack). The process ends on `svcExitProcess` or when the last started thread has exited.
- **Memory state map**: what `svcQueryMemory` reports (type, permission, attribute per block); kept next to, and separate from, the host protection of the flat reservation.
- **Interface**: a C++ service object (`nxrt::Interface`) with a table of command handlers; **IpcCall** is the decoded request (payload, handles, buffers) plus the response being built; **HleConn** is the object table of one session (several objects behind one handle once converted to a *domain*).
- **RomFS image**: the RomFS binary format synthesised at run time from the player's romfs folder and served as `IStorage`; the SDK parses it itself.
- **Host back end**: `HostBackend` (audio sinks, controller input): SDL2 or the null one.

- **Origin**: why analysis believes an address is a function entry (entry, dynsym, bl-target, pointer-table, code-address, tail-call, prologue-scan, gap-scan).
- **Jump table**: a `br` whose target is computed from a table in rodata; recovered by abstract interpretation, emitted as a C++ `switch` over absolute targets.
- **Differential test**: random encodings translated by `nx-gen --test-words`, run on random states and compared with Unicorn (`tools/difftest.py`).

## Rules

- Nothing derived from a game is committed: no NSO, no romfs, no generated code, no shader, no screenshot. Hashes (build ids) of supported releases may appear in `config/`.
- No decryption code and no keys: the repository never reads NSP, XCI, NCA, or any encrypted container. `docs/INPUT.md` tells the player which third-party tools produce the plain `exefs`/`romfs`.
- Generated C++ is written to a directory the player chooses and compiled there; the repository holds the generator.
- Differential tests (generated code against an independent reference interpreter) are the correctness bar for the instruction set; no instruction family is "done" without one.
- Heavy jobs one at a time (`flock /var/tmp/heavy.lock nice -n 19 ...`), builds `-j4`, build trees under `/var/tmp`.
