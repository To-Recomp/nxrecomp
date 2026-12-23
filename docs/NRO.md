# Plugins (NRO)

Some titles keep their game logic in a plugin the process loads with `nn::ro` (Tales of Eternia Remastered: `Plugins/GameNative.nro`, loaded by Unity's IL2CPP code). The plugin is translated together with the process modules and loaded at a fixed address by the `ldr:ro` service.

## Generating

`nx-gen <exefs> <out> --modules rtld,main,subsdk0,sdk --nro GameNative=<romfs>/Plugins/GameNative.nro@0x20000000`

- The NRO is analysed as one more module of the program, at the base given after `@` (page aligned, inside the ASLR region and clear of the process modules). Its imports are resolved against the exports (`.dynsym`) of the process modules, exactly as the `ro` module does when it loads it; its relocations (`RELA`, `JMPREL` and the compact `RELR` form) are applied to the analysis image.
- Its functions go to files of their own (`gen_nro_NNNN.cpp`), so adding or changing a plugin does not touch the files of the process modules. `nx-gen` rewrites a file only when its content changed.
- `gen_program.cpp` lists it as a `GeneratedModule` with `dynamic = 1` and its build id (hex of the 32 bytes at 0x40 of the NRO header). The process loader does not map or read it.

## Loading

`ldr:ro` (`runtime/src/services/ro.cpp`): `LoadNro` takes the image the game read into memory, finds the dynamic module whose build id matches (the NRO must be the file the program was generated from; any other one stops the process with a message asking to regenerate), maps text RX, rodata R, data RW and the bss at the module's base, as module code (memory types 8 and 9) and returns the base. The dynamic relocations are not applied by the service: as on the console, the `nn::ro` client library inside the game does it (applying them in the service as well would add the load address twice to every `RELR` entry). `LoadNrr`, `UnloadNrr`, `UnloadNro` and `Initialize` are accepted without checks. The service must be in the title's `main.npdm` access list.

Not done: unloading does not unmap; the NRR hash list is not checked; a second plugin needs its own `--nro` and base.
