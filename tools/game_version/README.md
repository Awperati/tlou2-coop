# Tools for game versions

They make and test the rules the mod uses to find things in the game. Playing or building the mod does not need them.
What the rules are for: [docs/game-versions.md](../../docs/game-versions.md).

**No game files are in this repo, and none may be added.** You need your own copies of `tlou-ii.exe`.

## Setup

Linux or WSL with Bash, Python 3.12 or newer, clang++ and `objdump`. Not tried in plain Windows.

```bash
python3 -m venv ~/tlou2-venv && ~/tlou2-venv/bin/pip install capstone==5.0.9
export PYTHON=~/tlou2-venv/bin/python
export TLOU2_EXE_FOLDER=/path/to/exes
```

`TLOU2_EXE_FOLDER` has one folder per game version:

```
1.0.10402.1014/tlou-ii.exe
1.0.10407.714/tlou-ii.exe
1.4.10515.636/tlou-ii.exe
1.6/tlou-ii.exe
```

A test needs only the versions it names, and `run.sh` says which ones it could not test. Making rules needs 1.0. `rebuild.sh` needs all four.

| Path | Contents |
|---|---|
| `src/version` | What the mod uses: the finder, `rules.txt` (made by `analysis/rebuild.sh`) and `table.txt` (made by `version_table.py`) |
| `resolver`, `hooks` | Test programs for the finder and the hook installer |
| `analysis` | Scripts that make the rules |
| `live` | A memory reader and a debugger for the running game |
| `data` | Input and results of the scripts |

## Test

```bash
resolver/run.sh      # every address and position in every exe you have, and damaged exes
hooks/run.sh         # can every function be hooked? With PYTHON set, a second decoder checks the moved code
```

If a version folder holds several copies of the exe, also in subfolders, all of them are tested.

## Add an address

1. Write `BuildRva(0x...)` with the address in 1.0 into the source.
2. Make rules for it and see how sure they are:

   ```bash
   $PYTHON analysis/find_rules.py      # rules from 1.0
   $PYTHON analysis/check_rules.py     # tries them on every version
   analysis/rebuild.sh                 # writes src/version/rules.txt
   resolver/run.sh && python3 ../../tests/version_rules_test.py
   ```

3. If only one byte pattern was found, `run.sh` lists the address under `weak`. Look for a second rule: add the address to the list in
   `analysis/second_rules.py`, run it, then `rebuild.sh` again.
4. Say in `analysis/find_features.py` which part of the mod needs it, if the script does not see it by itself.
5. For a hook, add a line to `hooks/targets.txt` and to `kHooked` in `src/version/game_version.cpp`.

## Add a position inside an object

1. Add the source line that uses it to `data/positions.json`: file, line, number of bytes, text.
2. Tell `analysis/find_position_rules.py` which object it belongs to.
3. Run `analysis/rebuild.sh` and `resolver/run.sh`. If the position stays open, find the code that uses it with the debugger, see below.

After any change of the source, `rebuild.sh` follows the moved lines. If a listed line is gone it stops and names it. Check that this is right, then run it again.

## Add a game version

1. Put the exe into a new folder, for example `1.7/tlou-ii.exe`.
2. `$PYTHON analysis/version_table.py fill 1.7` applies the rules and adds a column to the table. What the rules find needs no entry. For the
   rest it writes proposals such as `48?`, with the reason.
3. `$PYTHON analysis/version_table.py show 1.7` lists what is open.
4. Check each open value, see below or by hand, then `$PYTHON analysis/version_table.py confirm 1.7 EntitySpawner+48 "how it was checked"`.
   If the proposal is wrong, add `--value 56`.
5. Play it before calling the version supported. An address that was found does not prove that a feature works.

| Cell | Meaning |
|---|---|
| `48` | confirmed for this version, used |
| `48?` | proposal, **not used** |
| `rule` | found by the rules |
| `-` | unknown |

A confirmed value counts only for exactly that exe. The scripts never confirm anything by themselves.

`MeshEntry+24` is the one value in the table today, so every new version needs this check: `IDrawControl::SetupMesh` copies a reference to
entry+0x10, and the id is at +8 in a reference.

## Look into the running game

```bash
live/build.sh        # builds the memory reader and the debugger
```

For the game on Windows it also needs clang-cl with the MSVC libraries and the Windows SDK: `TLOU2_LLVM_BIN` (folder of clang-cl),
`TLOU2_VCTOOLS_DIR` (`.../VC/Tools/MSVC/<version>`) and `TLOU2_WINSDK_DIR` (`.../Windows Kits/10`). Under WSL the scripts then use the `.exe` files.

### Check a value by its content

```bash
$PYTHON live/discover.py 1.0            # first: do the checks find the known numbers?
$PYTHON live/discover.py 1.6 --write    # then: confirm clear results in the table
```

Start the game yourself and load a save with enemies or companions nearby. The mod does not have to be loaded. This only reads memory.

### Find the code that uses a value: the debugger

Use it on 1.0, where the number is known. One find becomes a rule for every version.

```bash
$PYTHON live/trace.py                          # all open values
$PYTHON live/trace.py --only MeshEntry+24      # one value
$PYTHON live/trace.py --write                  # keep what was found, in data/found-places.tsv
analysis/rebuild.sh && resolver/run.sh         # make rules of it and test them on every version
```

It asks the processor to stop a thread right after it touched the value (a hardware watchpoint) and shows the instruction that did it.
`FOUND` means that this instruction used exactly the known number on this object. `other` lines are no proof.

- **Use a save you can lose.** The game can stutter or crash while a debugger is attached.
- **Never kill `trace` or `trace.exe`.** It removes the watchpoints when it ends; if they stay, the game crashes. On Windows let it run out.
- Only one debugger at a time.
- If the script cannot reach an object, give its address yourself: `--at ADDRESS --id TYPE+POSITION`.
- To try it without the game: `$PYTHON live/test_trace.py` runs it on a harmless program and finds known values there.

The same by hand in WinDbg: `ba r4 ADDRESS`, `g`, `ub @rip L3`, `ln @rip`; at the end `bc *` and `qd`.

### With Claude Code (optional)

Start it in this folder and use `/fill-table 1.6`. It follows the same steps and asks before it reads the game or attaches the debugger.

## Tests of the tools

```bash
$PYTHON analysis/test_version_table.py
$PYTHON live/test_discover.py         # needs live/build.sh
$PYTHON live/test_trace.py            # needs live/build.sh
```

`third_party/zydis` decodes the instructions (Zydis 4.1.0, MIT licence, unchanged).
