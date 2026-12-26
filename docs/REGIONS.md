# Regions

nxrecomp translates the program of one title; the region is whatever the player's own dump contains. The translator, the run-time and the route driver serve every region
below. What differs is the dump (`romfs`), `--language`, and the legal texts the first launch asks the player to accept.

| Region | Title (`main.npdm`) | Version | Status |
|---|---|---|---|
| Japan | Tales of Symphonia Remastered `01002B8014440000` | 1.3.1 | new game, first battle won, save, load: Linux and Windows |
| USA / Europe (one package, several text languages) | Tales of Symphonia Remastered `0100A410169A4000` | 1.3.1 | new game, first battle won, save, load: Linux and Windows; `fr` played through the first battle and save; `de` boots to the user agreement |
| Asia | - | - | blocked: it needs a base-game dump of that region; none was available |

The `exefs/main` of the Japanese and the USA/Europe 1.3.1 dumps are the same file: one `nx-gen` output (and one Linux binary, one Windows pack) runs both; only the `romfs`
and the run-time arguments differ.

## Preparing a region

1. Dump the game and its 1.3.1 update from a console you own, with your own keys and a third-party container tool. nxrecomp opens no NSP/XCI/NCA and ships no keys.
2. Extract plain, update-merged folders: `exefs/` (`rtld`, `main`, `main.npdm`, `sdk`) and `romfs/` (see `docs/INPUT.md`).
3. `nx-gen <exefs> <out>` once, then build `nx-game` with `-DNXRT_GENERATED_DIR=<out>` (Linux) or `tools/windows/build.sh --gen <out>` (Windows, `docs/WINDOWS.md`).
4. Start it with the region's language: `nx-game <exefs> --romfs <romfs> --save <dir> --language <code>` (`--language` defaults to `en-US`).

The title reads its text language from `--language` (the `set` and `appletOE` services answer with it) and the region from the dump. Japan wants `ja`; the USA/Europe package takes any
of its text languages (`en-US`, `fr`, `de`, ...). The language also selects the legal text, whose length the route configs have to know (the driver stops when the text has
another length than the config says):

| Dump | Language | User agreement | Privacy policy |
|---|---|---|---|
| Japan | `ja` | 30 pages | 16 pages |
| USA / Europe | `en-US` | 25 pages | 11 pages |
| USA / Europe | `fr` | 28 pages | 14 pages |
| USA / Europe | `de` | 30 pages | not counted |

Saves are the title's own files under `--save`. A save made by one dump loads in that dump's program (the Japanese and the USA/Europe saves were not exchanged).

## Routes

`tools/routes/nx_route.py` drives the title from the pictures it presents (closed loop, so a faster or slower machine needs no re-timing) and writes `replay.args`, the inputs of
that run as `--press`/`--stick` arguments. A Windows host is driven closed-loop too: `nx_remote.py` stands in for `nx-game` (`--game tools/routes/nx_remote.py --margin 150`, `NXR_DEST`/`NXR_SAVE` name the folder and save on the host), runs `nx-game.exe` over SSH and syncs the control file and the screenshots. A frame-exact `replay.args` is not used on Windows: the title frame varies from run to run.

| Dump | New game to the first save | Load in a fresh process |
|---|---|---|
| Japan | `tools/routes/symphonia-jpn.json` | `tools/routes/symphonia-jpn-load.json` |
| USA / Europe, French | `tools/routes/symphonia-usa-fr.json` (its settings-prompt signature is a black frame: the prompt hash was not learned) | - |
| USA / Europe | `tools/routes/symphonia-usa.json` | `tools/routes/symphonia-usa-load.json` |

The new-game route accepts both legal texts, starts a new game (opening movie, classroom, village), wins the first battle and saves at the Memory Circle. With a save present the title
screen is skipped by the game: the load route waits for the main menu and loads slot 1.

## Not covered

* Asia (see above). The translator reads any 1.3.1 `exefs`; the missing input is a dump, not a known incompatibility.
* German was taken as far as the first page of the user agreement only; French has a new-game route but no load run.
* The in-game voice-language setting (the dumps carry `VOICE_JP`) is a game option; no route changes it.
