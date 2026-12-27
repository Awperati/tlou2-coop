---
name: fill-table
description: "Find and confirm open values of src/version/table.txt in the running game, by reading memory, or with the debugger after a separate approval. Use for /fill-table VERSION, when positions without a rule must be checked for a game version, or to find the code that uses a value with the debugger."
---

# Fill the version table from the running game

Argument: the game version (`1.0`, `10407`, `1.4`, `1.6` or a folder name in `TLOU2_EXE_FOLDER`). All commands run in the folder that holds `resolver/`, `analysis/` and `live/`. Use the Python with Capstone from README.md.

## Rules

- **Ask before the first memory access of a session**, naming the game version and process. The person starts the game themselves; never start or stop it.
- **Ask again before `live/trace.py`.** It attaches a debugger: the game can stutter or crash, or may refuse it. The person should use a save they can lose. Never kill `trace` or `trace.exe`; let it end by itself.
- Never write game memory, never use the mod's `poke32`, `copymem` or `native` commands.
- Only this skill's checks or a check the person made in the game may confirm a value. A plausible number is not proof, and neither is a proposal that equals the 1.0 number.
- Never edit `table.txt` by hand and never change 1.0 values. If a confirmed value is contradicted, stop and show both.
- Keep exes, dumps and output private.

## Steps

1. `live/build.sh` if `live/out/` has no reader. Under WSL `memread.exe` is needed.
2. If the version has no column: `analysis/version_table.py fill VERSION`. Then `analysis/version_table.py show VERSION`.
3. If `data/live-proof.json` is missing or `discover.py` says "not proven on 1.0", the checks must first run on 1.0: ask the person to start 1.0, load a save with enemies or companions nearby, then run `live/discover.py 1.0`. `WRONG` means the check itself is bad: do not use it, find out why.
4. Ask the person to start VERSION the same way. Run `live/discover.py VERSION` without `--write` and explain the result.
5. For `OPEN` lines with too few objects, say what the person should do in the game (the line has the hint) and run again with `--only ID`.
6. Clear results: run again with `--write`. This confirms them in the table with the reason.
7. `resolver/run.sh`, then `analysis/version_table.py show VERSION`. Report what was confirmed, what moved, what is still open, and whether the mod would start on this version (`resolver/run.sh` prints it for the known versions). One open value is enough to refuse it.

## Better than confirming: find the code (1.0 only)

Try this first when 1.0 is available, because one find closes the row for every version.

1. Ask the person to start 1.0 and load a save with enemies or companions nearby. Get the separate approval above.
2. `live/trace.py` without `--write`. `FOUND` means: this instruction used exactly the known number on this object. `other` lines are not proof.
3. `OPEN`: do what the hint says while it runs again with `--only ID --seconds 60`. If no object is reached, find its address with the memory reader and use `--at ADDRESS --id ID`.
4. Clear results: again with `--write`, then `analysis/rebuild.sh`, `resolver/run.sh` and `analysis/version_table.py show 1.6`. The row must be gone and no version may show a conflict. If the script says there is no way to find the function, tell the person; the row stays open.

## New checks

There are checks for a part of the table only. To add one in `live/discover.py`:

- Start from objects that can be reached by reading (`Game`), never by calling game code.
- The test must recognise the content, not the number: a text that matches its hash, an id that matches the process, a count that matches a list. "Is a pointer" or "looks like a small number" is not enough.
- It must find exactly the known number on 1.0. Extend `live/fake_game.cpp` and run `live/test_discover.py`.
- Some values exist only for a moment (function arguments) or have no recognisable content. Leave them open and say so. They need the debugger or a test with the mod.
