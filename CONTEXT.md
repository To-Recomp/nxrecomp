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

## Rules

- Nothing derived from a game is committed: no NSO, no romfs, no generated code, no shader, no screenshot. Hashes (build ids) of supported releases may appear in `config/`.
- No decryption code and no keys: the repository never reads NSP, XCI, NCA, or any encrypted container. `docs/INPUT.md` tells the player which third-party tools produce the plain `exefs`/`romfs`.
- Generated C++ is written to a directory the player chooses and compiled there; the repository holds the generator.
- Differential tests (generated code against an independent reference interpreter) are the correctness bar for the instruction set; no instruction family is "done" without one.
- Heavy jobs one at a time (`flock /var/tmp/heavy.lock nice -n 19 ...`), builds `-j4`, build trees under `/var/tmp`.
