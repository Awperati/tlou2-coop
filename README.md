# TLOU2 Co-op

LAN co-op for *The Last of Us Part II Remastered* (PC). Two players play the story at once.
How to play, on a LAN or over the internet: [docs/PLAYING.md](docs/PLAYING.md).
Player 2 takes the chapter's companion: Dina, Lev, Jesse, and so on.
Fall too far behind and you **hold T** (or Back on a controller) to teleport to your partner, Dying Light style.

> **Status: early, not released.** The network layer, teleport rules, roster, overlay and loader work and are tested.
> The mod runs on Steam versions 1.0.10402 and 1.6.10721; new code follows [docs/game-versions.md](docs/game-versions.md).
> The game link works in tests: player position and teleport, the companion puppet and
> spawning a companion are verified in game; world sync, checkpoint sync and the relay are partly built.
> See [docs/ROADMAP.md](docs/ROADMAP.md). Offsets were compared with NdGameSdk: [docs/ndgamesdk-check.md](docs/ndgamesdk-check.md).

## Install

1. Build (below).
2. In the game folder, next to `tlou-ii.exe`, make a `tlou2-coop` folder. Copy the files from `config` into it,
   plus `build\coop.dll`, `build\coop_inject.dll` and `build\coop_launcher.exe`. (`deploy.cmd` does all of this.)
3. Host: set `Mode = host` in `tlou2-coop\coop.ini`. Partner: `Mode = client`.
4. Run `tlou2-coop\coop_launcher.exe`, before or after starting the game. It waits for the game, attaches the
   mod about 8 s after the game window appears, and keeps watching so a restarted game gets it again.
   Close the launcher window to stop attaching; a game it already attached keeps the mod until it exits.
5. Play in **borderless or windowed** mode so the prompt overlay shows.

Old way: `build\version.dll` next to `tlou-ii.exe` makes the game load the mod by itself, with no launcher
(`set COOP_AUTOLOAD=1` before `deploy.cmd`). Don't use both: the launcher skips a game that already has the mod.

Uninstall: delete the `tlou2-coop` folder (and `version.dll` if you used the old way).

## Settings ([config/coop.ini](config/coop.ini))

| Setting | What it does |
|---|---|
| `HostAddress` | Leave empty to find the host on the LAN automatically |
| `Character` | Who you play when the chapter has no story companion (`random` allowed) |
| `HoldKey`, `HoldPad` | Teleport key and controller button |
| `HoldSeconds`, `FarDistance` | How long to hold, and how far before the prompt shows |
| `PressInsteadOfHold` | One press instead of a hold |
| `SpeakPrompts`, `SoundCues` | Spoken prompts and sound cues |

Chapter-to-companion mapping and character loadouts are in [config/roster.ini](config/roster.ini).

## Build

Needs Visual Studio 2022 Build Tools with C++.

```bat
build.cmd
```

This builds `build\version.dll`, runs the unit tests, and builds `coop_lan_sim.exe`.

## Tests

`build.cmd` runs all tests that need no game. On Linux (CMake, Ninja and a C++20 compiler) this builds and runs the
ones that do not need Windows either; the mod itself is not built there:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build --output-on-failure
```

Add `-DCOOP_SANITIZE=ON` to the first command to check for memory errors and undefined behavior (use another `build` folder).

New tests should also work on Linux. Exceptions are tests of Windows behavior and tests that need the game; they
state the reason.

## Test the network without the game

```bat
build\coop_lan_sim.exe host
build\coop_lan_sim.exe client
```

Run them on one PC or two on the same LAN. The client wanders off, holds teleport, and lands behind the host.

## Layout

| Path | Contents |
|---|---|
| `src/core` | Game-free code: protocol, UDP session, teleport, roster, INI |
| `src/mod` | The DLL: loader proxy, game bridge, overlay, main loop |
| `config` | `coop.ini`, `roster.ini`, `offsets.ini` |
| `src/version`, `src/hook` | Finds the game's functions in the running game version, and hooks them |
| `tests`, `tools` | Unit tests, LAN simulator, IDA scripts, tools for [game versions](docs/game-versions.md) |
| `third_party/zydis` | Zydis 4.1.0, an instruction decoder (MIT licence) |
| `translate.js` | Makes translated copies of docs and comments for contributors |

No game files are in this repo. You need your own copy of the game.

## Translations

[`translate.js`](translate.js) makes translated copies of the docs, config comments and code comments for contributors. It needs Node.js 20+ and writes to `translations/<lang>/` with the same layout as the repository; the originals are never changed. Markdown syntax, URLs, code spans and line prefixes are kept intact.

```sh
node translate.js --lang es                                      # OpenAI, DeepL or LibreTranslate (see --help for keys)
node translate.js --lang de --provider deepl --kinds docs,text
node translate.js --lang ja --provider echo --out /tmp/tlou2-ja  # offline test, no key needed
node translate.js --self-test                                    # offline tests
```

`node translate.js --help` lists all options. `--strings` also translates natural-language string literals in C/C++ code; it is off by default, and its output should be reviewed. Finished translations are cached in `.translate-cache.json` (ignored by git); use `--force` to redo files.

## Licence

Copyright (C) 2026 Awperati.

This project is licensed under the GNU General Public License v3.0 (see LICENSE). Versions before 22 Dec 2026 had no licence (all rights reserved). Forks and redistributions must stay open source under the GPL-3.0 and keep this notice.
