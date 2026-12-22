# Front-end scripts (smos): format, VM and how to change the menus

Every DS menu screen (racer select, course select, Grand Prix, options, results, ...) is a compiled
Sumo **smos** script in `FrontEnd/FrontEndScripts.sbn`. Siff files (docs/SIFF_UI_FORMAT.md) only hold
the scenes; the scripts hold the logic and the menu data (rosters, course lists, button targets).
Status (2026-12-19): **container, bytecode, constants and VM fully decoded**. All 76 modules and the
package rebuild byte-identical from the listings. An edited script was checked in game: 5 laps
in single race (`LAP 1/5`, race still running when stock finished).

## Tools (`scripts/ui/smos.py`)
| Command | What it does |
|---|---|
| `dis all [--out extract\smos]` | One assemblable listing per module (`<module>.txt`). |
| `pack <dir or listings> --out <file>` | Assembles every listing given, rebuilds the `.sbn`; unchanged modules are copied. |
| `asm <listing> --out <file>` | One module blob. |
| `roundtrip` | dis → asm → pack of everything must equal the ROM file. **Keep it at 0 failures.** |
| `verify` | Decode check: every jump/call/function lands on an instruction. |
| `natives` | Which natives each module calls (census). |
| `smos_crack.py [--write]` | Dictionary search for identifier hashes → `smos_names.txt`. |

Name files: `smos_names.txt` (real names; the hash is Sumo lookup2 with seed 0x04C11DB7, the same as Siff and SSRT),
`smos_aliases.txt` (descriptive `$Names` for hashes whose string is unknown; the assembler accepts them),
`smos_natives.txt` (`lib:fn Name`).

**Making a mod:**
```
.venv\Scripts\python.exe -I scripts\ui\smos.py dis all --out work\smos
  (edit work\smos\SetupInGameData.txt, delete the listings you did not touch)
.venv\Scripts\python.exe -I scripts\ui\smos.py pack work\smos --out <mods>\FrontEnd\FrontEndScripts.sbn
```
`<mods>` = the runtime mod folder (host: `<ROM folder>\mods` or `-mods DIR`; Android: `<files>/mods`).
The file may change size; the mod loader appends it when it no longer fits.

## Listing syntax
```
.module SetupInGameData        ; which module (the data block comes from the ROM's copy)
.vars 3                        ; module variables (getvar/setvar n)
.const k1 = [["ssh_medium", 0, 1], ...]   ; constant table entries; edit or add (k<new>)
L_0456:                        ; label (or an exported function name)
  0456  pushk k1               ; the leading hex pc is informational, ignored by the assembler
  0468  native Race_SetTrack 2 ; @1:88   (native NAME|nLIB_FN argc; "; @file:line" = debug info)
```
- Values: `123`, `u:NAME`/`u:0xHASH` (uint), `#NAME` (hash type), `f:1.5`, `"raw string"`,
  `j"json \" string"`, `nil`, `[a, b]` (array), `{k: v}` (map). Hash operands accept names (hashed
  on assembly), `0x` hex or `$Alias`.
- The assembler picks the shortest encoding. `.16`/`.32`/`.xx` suffixes appear only where the
  original compiler used a longer one (kept for byte-exact rebuilds).
- Constants: unchanged entries keep their bytes, edited or new ones are appended to the module.
- Jumps are s16 (±32 KB), calls s32: no limits in practice.

## Container
`smospkg2` header: +08 table offset (self-relative, 0x20), +0C record count (79), +10/+14 hashes, +18 root
hash, +1C a hash, +20 root name→, +24 end of the name block. Records (0x20 bytes from 0x28):
`{height, left→, right→, parent→, hash, name→, owner→ (package start), data→}` (pointers self-relative
to their own field; the tree fields are an AVL tree the loader `func_02053F30` builds; lookup = BST
`func_02053FFC`; hash = lookup2(name)), then names, then 4-aligned `smosbin` blobs.
**The game rejects a package with more than 79 records** (blank front end even with a correct table):
new modules must take over a retired module's record (`smos.py` FREE_SLOTS, renamed in place).
Three names alias a shared blob (Ladder = SelDiff, Licence_Create = Licence_menu,
PWARacePoints = PWA_Standing).

`smosbin` header (u32, offsets from the module start):
| off | field |
|---|---|
| 00 | `smosbinL` |
| 08 | module size |
| 0C | code start (0x50) |
| 10 | code size, including a final `00` (end) byte |
| 14 | function table `{n, {hash, code offset}×n}`: exported functions (`Exit`, `OnUpdate`, `OnDebugRender`, `OnNetworkMessage`, ...) |
| 18 | constant table `{n, {value, type\|0x80}×n}`; at first load `type&0x80` entries are relocated (strings → pointer, arrays/maps via the type handler) |
| 1C | identifier table `{n, hash×n}`, sorted (front_globals names; not needed by the VM) |
| 20 | stack growth step (32) |
| 24 | module hash |
| 28 | module variable count (stack is pre-filled with nil up to this) |
| 2C / 30 | file table (offsets to source names) / file count (0 = front_globals.smoh, 1 = the module) |
| 34 | main source file name |
| 3C..4B | 16 bytes, probably a source MD5 (unused by the VM) |

Stored objects (constants and their items, `{value, type|0x80}` with self-relative values):
array = `{n, n, 9, 0xFFFF, item×n}`; map = `{pairs, 0, 9, 0xFFFF, (key item, value item)×pairs}`
(keys sorted by hash); strings = NUL-terminated, 4-aligned.

## VM (ARM9, Thumb)
- Context (`ctx`): +04 pc, +08 module, +0C value stack (u32), +10 type stack (u8), +14 capacity,
  +16 sp, +18 frame pointer, +24 state. Interpreter `func_0206b4c0` (jump table 0x0206b4e8, 94 opcodes),
  operand readers `0x0206b23c` u32 / `0x0206b278` s16 / `0x0206b290` u8. Function lookup by hash
  = binary search `0x0206c3d0`. FE script slots: up to 6 running scripts (`0x02117d18`), started by
  `func_0204b68c(module hash, arg)`; the derived VM vtable is 0x02108834 (base 0x0210a8bc).
- Value types: 0 nil, 1 float, 2 int, 3 uint (also used for hashes), 4 hash, 5 heap string,
  6 constant string, 8 array, 9 map (7+ = registered type handlers, table 0x0210ab00).
- Opcodes (operands little-endian; J = s16 relative to the next instruction):

| op | listing | operands |
|---|---|---|
| 00 | end | |
| 01/51/52/53/54 | pushi | s32 / s8 / s16 / u8 / u16 |
| 02/55/56 | pushu | u32 / u8 / s16 |
| 03 | pushf | f32 |
| 04 / 05 | pushs | inline C string / J to a string elsewhere in the code |
| 2B / 2C | pushsh | same, as a heap string |
| 5D | pushhash | u32 |
| 31 / 17 | pushnil / push0 | |
| 06/07/08 | dup n | copy of stack[sp-n] (u32/u8/s16) |
| 0E/0F/10 | put n | pop into stack[sp-n] |
| 0A/0B/0C | pusharg n | stack[fp+n] (function arguments) |
| 29/57 | getvar n | module variable n (s16/u8) |
| 27 | setvar n | |
| 09/58 | pushk k | constant table entry (s16/u8) |
| 2F / 2D / 2E | getglobal / setglobal / setglobalpath | u32 hash (shared across all scripts) / u8 depth + hash |
| 23 / 2A / 24 / 28 | index / setindex / setpath / setpathv | container access |
| 22 | new | u8 type, u8 flag, u32 count: build an array/map from the top `count` values |
| 0D k / 36+k | operators | neg tofloat toint touint tostring hashof not bnot (unary 1..8), mul div mod add sub shl shr lt le gt ge eq ne band bxor bor land lor (binary) |
| 13 / 14 / 15 | jt / jf / jmp | J |
| 1A / 34 | call | u8 argc, s32 relative target (+ s16 file, s16 line) |
| 1B / 59 | ret / ret2 | |
| 1C / 35 | call_missing | u8 argc, u32 hash (+ line): unresolved call, pushes 0 |
| 5B / 5C | calldyn | u8 argc (+ line): call by name/hash value |
| 12 / 32 | native | u8 argc, s16 id = lib<<8 \| fn (+ line) |
| 1D / 33 | exit | (+ line): leave the script with the top value |
| 16 | print | u8 n |
| 18 / 19 | pop / popn1 n | pop 1 / pop n+1 |
| 1E / 1F / 20 / 5A | argn / len / typeof / next | |
| 25 / 26 | error | (u32) |

## Natives
Table 0x021082A0: 12 libraries `{function table, &count}`, dispatcher `func_02054450`
(`libs[id>>8][id&0xFF](vm, call)`; call +0C = argument values, +10 argc, +14 result).
| lib | count | what |
|---|---|---|
| 0 | 34 | Siff scene objects: attach/detach scenes, object state/visibility/anim/text |
| 1 | 10 | resources: `Scene_Load(path, flag)` |
| 2 | 6 | debug print |
| 3 | 29 | input: pad and touch states (`Input_Confirm`, `Input_Back`, directions 16..19) |
| 4 | 8 | sound effects / music |
| 5 | 31 | flow: `Screen_Goto(module)`, `Script_Call(module, fn, args)`, handles |
| 6 | 15 | (not used by the FE scripts) |
| 7 | 113 | network (DWC/WM, wireless and WFC screens only) |
| 8 | 46 | race setup: `Race_SetParam(hash, value)`, `Race_SetTrack(name, slot)`, `Race_SetPlayerRacer`, `Race_AddAIRacer`, GP race list (11/12/13), results |
| 9 | 78 | save/profile: unlocks, `Save_GetSetting(hash[, i])`, rules/audio/control settings |
| 10 | 5 | SSRT params lookup `(row hash, column hash, type)`: 0 racers, 1 tracks, 2 music, 3 GP cups, 4 missions |
| 11 | 9 | background/splash helpers |

Race setup struct = `*0x027E0064` (fields `+AE0..+BD0`; `Race_SetParam` hashes and fields in
`smos_aliases.txt`; `+B10` = laps, verified).

## The menus to modify
All indices are 0-based; `k0` in every module is the same 20-entry racer order table.

**Racer select (`FE_char_select`, Siff `charselect`, 5x4 grid = 20 slots).**
`k5` = roster `[name, group, world]` (Sonic ... Opa; `name` drives `Charsel_TopboxChar_<name>` and the
voice), `k1` = racer name hashes (unlock: `Params_Racer(hash, Index, int)` → `Save_GetSetting(0xd984a039, i)`),
`k4` = cursor anims `PULSE_01..`, `k0` = slot → racer id. The choice goes to `$g_SelectedRacer`;
`SetupInGameData` calls `Race_SetPlayerRacer(k0[g_SelectedRacer])` and then `Race_AddAIRacer` (racers − 1) times.
Racer stats: SSRT `Racers` in `FrontEnd/FrontEndParams.dat` + `Vehicles` in `Params/RacerParams.dat`.

**Course select (`FE_Track_select_new`, Siff `TrackSel`, 6x4 grid = 24 slots).**
`k1` = slot → `[course id "sonic_seaside01", world]`, `k3` = picture names (`tracksel_trackimage_topscrn_<k3>`),
`k2` = course hashes (lock: `Params_Track` → save), `k4` = per-slot Siff objects. Confirm stores the slot in
`g_SelectedTrackIndex` and starts `SetupInGameData`, whose `k1` = slot → `[registry name, world, variant]`
(`ssh_medium` ... `jsrf_hard`, then 3 arenas). That module calls `Race_SetTrack(name, slot)`, `$RaceWorld`, `$RaceVariant`.
**A new course = a new `k1` entry in SetupInGameData (registry name from docs/TRACK_IMPORT.md) + a slot or page in course select.**

**Grand Prix (`FE_Grand_Prix`, `FE_Grand_Prix_SelDiff`/`_Ladder`, results `FE_Results_Grand_Prix`/`_GP_*`).**
6 cups (`k4` = "sg1000" ... "dreamcast", `k1` = cup row hashes). The 4 courses of a cup are **data**:
SSRT table `GPCups` in `FrontEnd/FrontEndParams.dat` (columns 0x1abe06ec / 0xf2ca8029 / 0x247765aa /
0x0a060706 = races 1-4, values = course hashes like `SeasideHill_01`). The script maps them to slots with `k3`
and calls `n8_11(4)` (race count), `n8_12(0)` (current race), `n8_13(slots)`. Each race then runs
`SetupInGameData` mode 2: `GP_TrackOfRace(GP_CurrentRace())` → slot. New cups need an SSRT writer
(`ssrt_dump.py` only reads) or script-side lists in place of the `n10_3` lookups.

**Settings.** `FE_options_menu`: `k4` = button → screen (`FE_Race_rules`, `FE_ControlOptions`,
`FE_AudioOptions`, 0x10601bec = WFC (handled through network native `n7_3`), `FE_Credits`), `k1` = Siff objects
per button. Repointing a button = editing `k4`. `FE_Race_rules`: 5 rows saved by `Save_SetRule0..4`
(`n9_64..68`), read back by `Save_GetSetting` with `$RuleRacers`, `$RuleLaps`, ... Row 0 = racer count
(minimum 2 in the script). `SetupInGameData` single-race mode (`$g_GameMode` 1) copies them into
`Race_SetParam`. Audio: `n9_58..61`; controls: `n9_62/63`.
Wishlist "8 racers / 9 laps": the menu side is these scripts (limits in `FE_Race_rules`, `var0 = 6`
racers in SetupInGameData). The race side must first be checked for room: fixed 6-racer arrays,
HUD position list `POS01..06`, AI slots.

## Port additions (2026-12-19)
- **Script native library 12** (`runtime/src/hle/fe_natives.c` overrides the dispatcher `F_02054450`; other ids
  go to the game's): `Port_Get/Set(id[, v])`, `Port_Count`, `Port_Save`, `Port_Defaults(group)`,
  `Port_Unmapped`, `Port_Version`; 12:16-23 = track packs (`Port_TrackText`, `Port_CupText`, `Port_RaceTrack`...).
  A native returns a string as type 6 with a guest pointer (kept in `sasr_port_ram`, after the game heap). Settings store `sasr/portcfg.h` (video, controller map), file
  `sasr.cfg`.
- **`smosc.py`**: a small C-like language → listings (`module`, `base`, `global NAME = hash`, `const`, `var`,
  `func`, `main`, `#include`, natives by name or `nL_F`, `u"NAME"` = lookup2 hash, 8-digit hex = uint).
  New modules need `base <module>` (assembled on that module's data block) and take a FREE_SLOTS record.
- **`build_fe.py --out <mods>`**: patches game screens (`fe/patches.py` SMOS: exact-once text edits of the
  listings), compiles `fe/*.smc`, packs with `--strip-debug` (drops `; @f:l` line records, ~52 KB), applies
  string edits (`siff_text.py`, every language; header strings live in GlobalBG), generates the GP grid
  (`fe/gp_grid.py`).
- Screens built so far: `FE_VideoOptions`, `FE_ControlOptions` (remap), `FE_Extras` (main menu stub), all on
  `fe/optlist.smh` (OptionsMenu scene rows as a scrolling list); `FE_Grand_Prix` (cups) and `FE_TrackPacks`
  (single race page 2), both on `fe/grid.smh` (paged icon grid, scene GP_CUPS_BOT).
- Pictures: `scripts/ui/ntft.py` reads/writes `.ntft` (LZ11 texels) + `.ntfp` (BGR555 palette); `n0_26(object,
  path)` loads them into the object's texture (same format and size as that scene texture). Natives seen:
  `n0_16`/`n0_17` show/hide, `n0_18(obj, textbuf)`, `n0_25(obj, scene texture)`, `n0_8(group, keyA, keyB, 0)`
  play keys A→B, `n0_12(group)` done, `n5_13/14/17` text buffers.
- **Port-made files go in new folders** (e.g. `Resource/SumoToolResources/PortTextures/`): new files in an
  existing ROM folder renumber its file ids and blank the menus.

## Open
- Most global/identifier names are uncracked (`smos_crack.py`; aliases stand in).
- Natives: only the ones above are named; the input button order of lib 3, and lib 0/9 detail, are still to be done.
- SSRT writer for GP cups and per-course data.
- Shop pages (AGENT_LOG menu overhaul F); racer select paging the same way as the GP grid.
