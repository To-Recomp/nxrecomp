# nxrecomp

Nintendo Switch (AArch64, NVN) static recompilation toolkit

Front end (NSO/NRO loader, A64 decoder, analysis, C++ code generator) and run-time (HorizonOS kernel and service HLE, NVN to host GPU).

Bring your own game: nothing derived from a game is stored in this repository, and no decryption code or key is either. The player supplies an already decrypted game (see `docs/INPUT.md`).

Status: scaffolding. See `CONTEXT.md` for the vocabulary and rules.
