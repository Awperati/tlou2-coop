# NdGameSdk check (issue #6)

Checked 2026-12-22. Reference: <https://github.com/VIPO777/NdGameSdk> (MIT), read only, not a dependency, no code
copied. Only facts (byte patterns, struct field positions, function names) were compared.

## What was compared

- Our side: `config/offsets.ini` (8 byte patterns, 2 hashes, struct offsets), the hard-coded RVAs in `src/mod`
  (184 distinct, appendix), and the struct offsets quoted in `src/mod` comments and `docs/ROADMAP.md`.
  `code_patch.h` and `sigscan.cpp/.h` hold no game offsets. `fiber_hook.cpp` and `game_bridge.cpp` hold RVAs only.
- SDK side: repo at commit `6082fbb` (2025-11-14). `shared/NdGameSdk/shared/sharedpatterns.hpp` (T2R block, lines 6-299)
  and `ndgame/t2r/ndgamepatterns.hpp` (438 patterns in all, T2R and T1X), plus the regenny struct dumps in
  `shared/NdGameSdk/regenny/t2r`.
- Repo identity: `ChartedClickers/NdGameSdk` now redirects to `VIPO777/NdGameSdk` (same repo id, same commits, same
  `created_at` 2024-08-09, HEAD identical). It is one repository under a renamed account, not an original plus a fork.
  Newest commit 2025-11-14; last push 2026-02-17. The older `T1X.ModClient` repo is its legacy predecessor.
- Which game build the SDK targets: **not stated anywhere** (no version, hash or PE timestamp in the code, README or
  release notes). It ships patterns, not RVAs, so it is meant to survive patches. Releases run 2025-04-17 (1.0.0) to
  2025-10-05 (1.6.2). Our build `67ED75F7` is dated 2025-04-03, 14 days before the first release, so the SDK
  could have been written against it or against a later patch: unknown. Marked "unstated" below.
- Not possible here: the game is not installed, so no SDK pattern could be run against our exe, and no RVA of ours
  could be tied to an SDK function by address.

## 1. Byte patterns (offsets.ini)

Method: every pattern of ours was slid against all 438 SDK patterns, wildcards matching anything. The best overlap
for each is 5 to 14 concrete bytes (`event_send` 14, `get_player` 12, `igc_query` 8, others 5 to 6), which is
what common x64 prologues give by chance. No SDK pattern covers the same bytes as one of ours.

| Name (offsets.ini) | Ours | SDK | SDK build | Result |
|---|---|---|---|---|
| `[player] pattern` (GetPlayer handle load) | 38 bytes, hits `mov rcx,[PlayerHandle]` | no such pattern; SDK has no Process or Player struct | unstated | not in SDK |
| `get_player` (rva 0xDA8A80) | 53 bytes | none | unstated | not in SDK |
| `event_send` (rva 0x156F870) | 67 bytes | none (nearest by name: `LevelMgr_Sync`, a different function) | unstated | not in SDK |
| `binding_default` (rva 0x133A130) | 45 bytes | none | unstated | not in SDK |
| `boundframe_ctor` (rva 0x133A1B0) | 59 bytes | none | unstated | not in SDK |
| `components` (EngineComponents getter, rva 0x126CC80) | 22 bytes | `EngineComponents_s_table`, 36 bytes + offset 0x14, a different function that loads the same global table | unstated | differs (different function, same table; cannot compare bytes) |
| `task_graph_mgr` (GameTaskGraphMgr global, rva 0x1AF0995) | 24 bytes | none | unstated | not in SDK |
| `igc_query` | 22 bytes | none | unstated | not in SDK |
| `get_any_buddy_fn`, `cinematic_mgr_fn` | by assert string, no bytes | none | n/a | not in SDK |
| `teleport_event`, `npc_teleport_event` | FNV-1a 64 of `teleport-player`, `teleport` | SDK `ToStringId64` uses the same offset basis `0xCBF29CE484222325` and prime `0x100000001B3` | n/a | match (hash function); the event names are not in the SDK |
| `npc_teleport_vslot = 4520` | vtable offset | none | n/a | not in SDK |
| `pos = 0x130`, `rot = 0x140` (Process) | field offsets | none (the SDK has no Process layout; its `Level` struct has unrelated fields at 0x130 and 0x140) | n/a | not in SDK |
| `[companion]`, `[world]`, `[objective]`, `[combat]` | empty | n/a | n/a | n/a (empty) |

Result: 0 patterns match, 0 patterns differ in a way that shows an error of ours, 1 related-but-different
(`components`), 7 patterns plus the vtable slot and Process offsets not in the SDK.

## 2. Struct and engine facts we use, against the SDK's T2R struct dumps

These are the useful part: the SDK's dumps cross-check field positions we found by hand.

| Fact (ours) | Source of ours | SDK (regenny t2r) | Result |
|---|---|---|---|
| EngineComponents is a pointer table, `LevelMgr` = entry 6 | offsets.ini line 64 | `EngineComponents` `m_ptrs[33]` (8-byte pointers), enum `LevelMgr = 6` | match |
| `Level+0x100` = entity spawner table | ROADMAP:151, game_bridge.cpp:1303 | `Level::m_pEntitySpawners` at 0x100 | match (SDK leaves it untyped; our `{+8 EntitySpawner**, +16 count}` is not in the SDK) |
| `Level+0x48` = `char*` name, `Level+80` = name StringId64 | game_bridge.cpp:1037-1060 | `m_LevelName` at 0x48, `m_LevelId` at 0x50 | match |
| `LevelMgr+424` u32 count, `+432` `Level**` | game_bridge.cpp:1037 | `m_loadedLevels` ListArray at 0x1A8 = `{u32 size, u32 cap, T** data@+8}` | match |
| LoadRegistry want lists at `+0` and `+168`, each `{u32 count; ...; WantLoadInfo** at +8}` | dllmain.cpp:890 | `m_WantLoads` 0x0, `m_WantLoadsLocked` 0xA8; list = `{u32 size, u32 cap, data@+8}` | match |
| `WantLoadInfo` `+8` sid, `+32` type, `+34` flags | dllmain.cpp:891 | `m_nameId` 0x8, `m_type` (u8) 0x20, `m_flags` 0x22 | match; we read type as u16, the SDK has a u8 plus a pad byte at 0x21. Harmless unless that byte is non-zero |
| `WantLoadInfo(info, 1, name)`: type 1 is a level | game_bridge.cpp:1832-1857 | `Type::Level = 1`, `Actor = 2`, `TaskGraph = 4` | match |
| LevelMgr level-loaded listener list: sentinel `LevelMgr+0x481568`, node `+8` next, `+16` prev | fiber_hook.cpp:893 | `LevelLoadObserver` `{vtable, next@8, prev@0x10}` at `LevelMgr+0x481564` | **differs by 4** |
| StringId = FNV-1a 64 | offsets.ini line 52 | `ToStringId64`, same basis and prime | match |
| Job fibers: engine code needs fiber TEB data | offsets.ini line 39 | `ndjob::FiberData` and per-worker `Fiber` structures exist; the SDK runs its own loop on a fiber | consistent (no offsets to compare) |

The one difference: the listener list. The SDK puts the observer at `LevelMgr+0x481564`, which is not 8-byte
aligned, and its next member `m_commandHistory` lands at `0x48157C`, also unaligned. The dump is `pack(1)`, so a
4-byte slip in the dump is likely. Ours (`0x481568`) is 8-aligned and was verified by a live dump in the 2026-10-19
hang (fiber_hook.cpp:893-912, ROADMAP "second player links a level listener twice"). Verdict: ours is probably right
and the SDK dump is off by 4. Nothing to change. Listed under in-game checks only for completeness.

### RVAs that name a function the SDK also names

Our RVAs are for build `67ED75F7`. The SDK stores no RVAs, so these cannot be compared by address, only by function.

| Our RVA | Function (ours) | SDK pattern name | Result |
|---|---|---|---|
| 0x1AEDF40 | `LoadRegistry::AddWantLoad` | `LoadRegistry_AddWantLoad` | same function, address not comparable |
| 0x1AF1270 | `LoadRegistry::RemoveWantLoad` | `LoadRegistry_RemoveWantLoad` | same function, address not comparable |
| 0x1AAEE20 | `WantLoadInfo` constructor | `LoadRegistry_WantLoadInfo_Constructor` | same function, address not comparable |
| 0x1A4D2A0 | `LevelMgr::OnLoadLevel` | `LevelMgr_*` (no `OnLoadLevel` entry) | not in SDK |
| 0x122D520 | `IsDebugMemoryAvailable` | SDK patches the same function (see section 3) | same function, address not comparable |
| 0x1240C70, 0x156B280 | debug TTY print, script/error print | `DebugPrintF`, `CommonGame_PrintF`, `ScriptManager_ErrorPrintF`, `SsManager_*PrintF` | possibly the same functions; unconfirmed |
| everything else (about 175 RVAs: Npc, Player, Process, dialog, camera, cinematic, GameTaskGraphMgr, event, checkpoint, natives) | | no SDK entry (the SDK stops at engine plumbing: memory, job system, file system, packages, levels, script manager, dev menu) | not in SDK |

## 3. The debug-memory dead end

Ours (ROADMAP.md:148, game_bridge.cpp:1265): the dev-menu "Spawn Character" gates on `IsDebugMemoryAvailable()`
(rva 0x122D520), which returned 0 in retail; the character list (symbol `0x83B038A657C850A5`) is not loaded.

What the SDK's ExtendedDebugMenu does (all in `shared/src/corelib/memory/memory.cpp` and neighbours), in my words:

1. It does not leave the gate alone. It finds the dev-menu "Particles" append function by pattern, follows a relative
   call inside it to the gate function, and overwrites the gate so it always says yes.
2. A yes alone gives an empty pool, because the retail memory map has the dev CPU and dev GPU entries at no real size.
   So it also resizes those two map entries (about 2000 MB CPU and 1256 MB GPU), clears the "no debug memory"
   command-line flag byte, clears a GPU virtual-memory allocation flag, and no-ops a context-validation check that would
   otherwise reject the new sizes.
3. It hooks the allocate-at-context function so that any request tagged for a dev context (dev menu, dev CPU,
   dev CPU large page, dev CPU always) is retagged as a normal app context. So code that expects dev memory gets
   ordinary memory.
4. Where a yes matters to other systems it also: patches the script native `is-final-build?` to return false, grows the
   dev-menu low-memory entry by about 6 MB, and, for script loading, uses the ScriptManager globals' debug-bins switch
   (`m_DisableDebugBins`, byte at +0x5B) and debug module bucket (`m_DebugModulesBucket`, +0x798) so the debug script
   modules are returned from the lookup.

Does it suggest a route we missed? **Yes, in part, and it explains the dead end rather than fixing it.**

- Our probe only read the gate (0), and then looked for the list. The SDK shows the gate is one of at least five
  things that make debug memory real in retail. Forcing the gate to 1 alone would very likely send dev allocations into
  zero-sized pools and fail; the memory map resize and the context retagging in step 2-3 are what make it safe.
  We never tried that combination.
- The missing list may not be a memory problem at all. The SDK treats debug script modules ("debug bins") as a separate
  bucket that is only used when a flag allows it. If our character list lives in a debug module, it would stay
  unloaded whatever the gate says. That is checkable without running anything risky: read
  `ScriptManagerGlobals+0x5B` and the bucket pointer at `+0x798` live, and check whether any module in the
  bucket holds symbol `0x83B038A657C850A5`. If the retail archives carry no debug module, this route is closed and
  the earlier "dead in retail" verdict stands.
- Cost and risk: the SDK needs about 3.2 GB more address space and several patches, and its own source notes a crash
  case in the dev "Play Task" menu with debug memory on. Not obviously worth it for spawning, since `c-spawn-npc` already
  spawns a Dina (M5). Treat it as a research lead, not a plan.

Nothing from the SDK was run or copied. Everything above is from reading its source.

## 4. Offsets that need an in-game check

None of ours looks wrong. Two small items, both optional:

1. `LevelMgr+0x481568` (listener sentinel) against the SDK's `0x481564`. Ours was live-verified, so low priority. A
   check is one read of the sentinel and of `LevelMgr+0x481564`/`+0x48156C` in the same level, to see which one holds a
   self-pointing or list node.
2. `WantLoadInfo+32` as u16 (ours) against u8 plus pad (SDK). Only matters if something writes a flag into byte +0x21.

SDK items worth a read-only check in game if the debug-memory lead is pursued: `ScriptManagerGlobals+0x5B`,
`ScriptManagerGlobals+0x798`.

## Appendix: hard-coded RVAs in src/mod

Collected by pattern from the sources (184 distinct values; some appear in comments only). All are "not in SDK"
unless listed in section 2. Build `67ED75F7` only.

- `mod\code_patch.h` (1): `0xDA8A80`
- `mod\dllmain.cpp` (5): `0x3603788`, `0x36A8658`, `0x383ED70`, `0x9363E60`, `0x9363E70`
- `mod\fiber_hook.cpp` (17): `0x316C50`, `0x8215E0`, `0xA83F30`, `0xA84010`, `0xA842A0`, `0xAD61E0`, `0xB3C330`, `0xC31A36`, `0xE3E817`, `0x1240C70`, `0x12541C4`, `0x156B280`, `0x160F950`, `0x1B6FB00`, `0x1D91F80`, `0x40FC87E`, `0x40FC880`
- `mod\fiber_hook.h` (9): `0x392070`, `0x3921E0`, `0xB7AF30`, `0xB8D9A0`, `0xD1E150`, `0x133D360`, `0x133EC60`, `0x158F710`, `0x1D4A120`
- `mod\game_bridge.cpp` (151): `0x313FB0`, `0x3172A0`, `0x331A80`, `0x3FF7D0`, `0x407A70`, `0x40F700`, `0x40F7A0`, `0x41FF10`, `0x421FF0`, `0x422FB0`, `0x4230A0`, `0x423490`, `0x427500`, `0x441CE0`, `0x626240`, `0x626710`, `0x626CF0`, `0x62D110`, `0x631C70`, `0x632260`, `0x632E20`, `0x634350`, `0x6346A0`, `0x6351A0`, `0x635FE0`, `0x636130`, `0x636280`, `0x6382C0`, `0x63A8E0`, `0x63AC80`, `0x63C270`, `0x63D260`, `0x63DDD0`, `0x63E7F0`, `0x63F0E0`, `0x640020`, `0x644620`, `0x645800`, `0x646740`, `0x647210`, `0x648B60`, `0x649B90`, `0x64BB40`, `0x650960`, `0x7BB0E0`, `0x7FA650`, `0x7FAAD0`, `0x88FBF0`, `0x953390`, `0xAB04F0`, `0xB71D70`, `0xB92990`, `0xC31230`, `0xC34C80`, `0xC5A3B0`, `0xC6E800`, `0xC6F020`, `0xC885E0`, `0xC8ED20`, `0xC8EF60`, `0xC8F1D0`, `0xC8F270`, `0xC8F870`, `0xC900F0`, `0xC90B80`, `0xC96EF0`, `0xC987F0`, `0xC9B110`, `0xC9C070`, `0xC9C980`, `0xC9CC10`, `0xC9DA80`, `0xC9DEC0`, `0xC9DF00`, `0xC9DF90`, `0xC9E260`, `0xC9E3A0`, `0xCA15F0`, `0xCA1880`, `0xCA1BB0`, `0xCA8A40`, `0xCAA920`, `0xD3BA00`, `0xD45850`, `0xD48660`, `0xD4BA80`, `0xD4BB40`, `0xD4D170`, `0xD54D00`, `0xD60F60`, `0xD61110`, `0xD611A0`, `0xD612F0`, `0xD61380`, `0xD61500`, `0xDBB470`, `0xDBCF70`, `0xDC1440`, `0x105E5E0`, `0x105F4E0`, `0x105F8F0`, `0x1200770`, `0x122D520`, `0x12432F0`, `0x1243A50`, `0x126CC80`, `0x133B8C0`, `0x133C140`, `0x133D550`, `0x133D6B0`, `0x133DD70`, `0x1353DF0`, `0x1440CD0`, `0x1447EB0`, `0x1448C10`, `0x147ECD0`, `0x1484610`, `0x156F870`, `0x15B6C90`, `0x15B6D70`, `0x15FDC10`, `0x187B110`, `0x1A4D2A0`, `0x1A4D870`, `0x1A4E210`, `0x1AAEE20`, `0x1AEDF40`, `0x1AF1270`, `0x1AFCAD0`, `0x1AFD810`, `0x1B1A020`, `0x1B29110`, `0x1B2924B`, `0x1B6DD90`, `0x1B6E4C0`, `0x1B6F4D0`, `0x1BBE450`, `0x1C129D0`, `0x1C3F180`, `0x1D51060`, `0x1DDA660`, `0x1E1D050`, `0x1E1D2D0`, `0x28F2010`, `0x2B049E0`, `0x35F71A0`, `0x3603768`, `0x3603798`, `0x411A510`, `0x824C860`, `0x9334570`
- `mod\game_bridge.h` (1): `0x1CE32A0`
