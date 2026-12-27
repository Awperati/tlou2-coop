# Game versions

One build of the mod runs on several versions of the game. At start it finds the game's functions, data and object
positions by rules instead of fixed addresses.

| Game version | PE timestamp | State |
|---|---|---|
| 1.0.10402 | `67ED75F7` | supported, tested in the game |
| 1.6.10721 | `687DF976` | supported, tested in the game |
| 1.0.10407 | `67F3E26D` | everything is found and can be hooked, not played with the mod |
| 1.4.10515 | `6825F3EA` | everything is found and can be hooked, not played with the mod |

This is about `tlou-ii.exe`. `tlou-ii-l.exe` is a different build: the mod does not find everything there and does not start.

## What happens at start

1. The mod reads the exe file on disk and applies `src/version/rules.txt` (about 0.3 s).
2. For the few values no rule finds, it uses `src/version/table.txt`, which has one column per game version.
3. It checks that every hook can be installed.
4. If anything is missing, contradicts itself or has moved inside an object, **the mod does nothing**: no hook, no change in the
   game. It shows "this game version is not supported" for 15 seconds, and `tlou2-coop.log` names what is missing.

There is no half-working state and no fallback to the 1.0 numbers. So a game update turns the mod off until someone has looked at it.

The numbers in the source, such as `BuildRva(0x133D6B0)`, are the addresses in 1.0.10402. They are the *names* of the things;
`BuildRva` returns where they are in the running version.

## Rules for new code

New code must not depend on one game version unless there is no other way.

- **Find functions and data without fixed numbers.** Use the first way that works:
  1. the name of the script function
  2. a class name or text the function uses
  3. another function that is already found
  4. a byte pattern, only if nothing else works, with exactly one match in every version you have
- **Read object positions from game code** that uses them, from at least three places that agree. One place is enough if it is
  certain which object the code works on.
- **Hook with `InstallHook`** (`src/mod/fiber_hook.cpp`). It needs no list of expected bytes. Add the address to `kHooked` in
  `src/version/game_version.cpp`, so that it is checked before the mod changes anything.
- **If no rule is possible**, the value goes into `src/version/table.txt`, not into the code. Fill in the column of every game
  version you have, and check it in that version. Leave the others open (`-`) and say so in the pull request. The mod does not
  start on a version with an open value, so someone who has that version must fill it in before a release.
- **Never guess**, and never take the 1.0 number for another version because it looks right.
- **Test new features in the game on 1.0.10402 and 1.6.10721.** Write in the pull request what was not tested.

`python tests/version_rules_test.py` checks that every address in the source has a rule. It needs no game.

Still done the old way: the replacement of `GetPlayer` (its code is compared, and fits all four versions), the XInput functions
(another DLL), and the hooks of the first-person module (shared with other mods). They have reasons; do not copy them.

## Tools

How to make a rule, check all versions, and find the code that uses a value with the debugger:
[tools/game_version/README.md](../tools/game_version/README.md).
