# Track expansion packs: Mario Kart DS and M&M Kart Racing → SASR

Feasibility study, 2026-12-19. This is research: nothing in the runtime loads donor data yet.
Wishlist source: `observations.txt` ("see how compatible mario kart DS tracks are", "other ds kart racer maps").

## Verdict

- **Tracks: feasible, and worth doing.** Both donors keep render model, collision, AI path, checkpoints and item placement in separate files, and SASR has an engine-side match for each one. **All SASR track data is now decoded (`en`, `tc`, `se`; `tc` rebuilds byte-exact).**
- **M&M Kart Racing is the easier first target.** Its data is plain float arrays with collision
  already split by surface (boost, jump, slide, slowdown). Use it to prove the pipeline.
- **MKDS: 32 race courses + 6 battle stages.** Most of them are static layouts plus scenery. Courses whose
  gameplay depends on scripted objects (moving collision, hazards) need native entity code, or
  they ship without those objects at first.
- **Characters: possible, but several times the work of tracks.** See "Characters" below.
  SASR has no kart select because each racer's vehicle is part of the racer's model. So an imported MKDS
  racer should be its driver model merged with **its own standard kart** (`kart_XX_a`), not
  one shared default kart.
- **Grand Prix cups: easy once tracks load.** A cup is a list of 4 tracks. The work is in the
  SASR cup/track tables and the menu (UI) side.

## Donor inventory (extract with `scripts/research/nds_extract.py <rom> extract/donor/<name> --narc`)

### Mario Kart DS (AMCE, `extract/donor/mkds`)
- `data/Course/<name>.carc` (LZ77 NARC): `course_model.nsbmd` (track), `course_model_V.nsbmd`
  (+ `.nsbta`, sky), `course_collision.kcl`, `course_map.nkm`, `MapObj/` (scenery models).
  `<name>Tex.carc`: `course_model.nsbtx`, `course_model_V.nsbtx`, `Map2D/` (minimap).
- Race courses: 16 `*_course` (cross, bank, beach, mansion, desert, town, pinball, ridge, snow,
  clock, mario, airship, stadium, garden, koopa, rainbow) + 16 retro `old_*`. Battle: `mini_*` (6).
  Unused/dev: test1_course, test_circle, dokan, donkey, luigi, nokonoko, wario_course, old_mario_gc.
  `*D` variants = alternate copies of the same layout.
- NKM sections (all parse): OBJI objects, PATH/POIT routes, KTPS start, KTPJ respawns, KTPC
  cannons, CPOI/CPAT checkpoints (with lap-key flags), IPOI/IPAT item routes, EPOI/EPAT CPU racing
  line (point + radius), MEPO/MEPA (battle), AREA, CAME (intro/replay cameras).
  **Item boxes = OBJI id 0x0065** (5-26 per course). Other ids are scenery and hazards (0x012D-0x01B5).
- KCL: fx32 prism collision, about 500-1700 triangles per course. Type = `(attr >> 8) & 0x1F`. Counts
  over all courses (the IDs follow the community KCL tables; check each one against the game before relying on it):
  road 13145, walls 08/09 ~18000, offroad 01/02/03/05 ~7800, boost panel 07 = 152, fall-out 0A/0B ~1100,
  ramp 0C = 242, cannon 0F = 8, loop/special road 13/14 = 723 (rainbow), 15 = 2610, sound 04, recalc-route 16.
- Characters: `KartModelMain.carc/character/<id>/E_XX.nsbmd` (13 drivers, **no skeletal animation
  files**: rigid parts + shared face texture pattern `common/P_faceanim.nsbtp`) and
  `kart/<id>/kart_XX_{a,b,c}.nsbmd` (3 karts each, `a` = standard). Physics/offset params in
  `kartphysicalparam.bin`, `kartoffsetdata.bin`, `charphysicalparam.bin`.
- Sound: `data/Sound/sound_data.sdat` (NitroSDK SDAT, the same format our native ARM7 driver plays).

### M&M Kart Racing (YMZE, `extract/donor/mmkr`)
- 11 tracks in `data/tracks/` (abstract, alien, alien_c, arctic, choco, city, collos, farm, forest,
  nascar, vulcanoes). `<t>_track.bin` = LZ10 NSBMD (MDL0 + TEX0), `<t>_track.nsbca` (animation).
- Collision: `<t>_vertices.dat` (u32 count + float xyz) / `<t>_faces.dat` (u32 count + u16
  indices); separate `_boosts`, `_jumps`, `_slides`, `_slowdowns` vertex/face pairs; `_coll_data.dat`.
- AI: `<t>_waypoints_1..4.dat` (float), checkpoints `<t>_control_lines.dat` (float segments).
- Minimap `data/maps/mapN.*` (Nitro BG). Sound `data/sound/ingame.sdat`. Item placement not yet
  found (not in the track files; possibly in ARM9 or derived from waypoints).

## SASR track format (what is known)

`/Tracks/<name>/Track.pkg` is a text manifest (`key<TAB>path` lines). Track names are a
**hard-coded string table in ARM9 at 0x02106888** (`ssh_medium` ... `seasidehill_arena`, 8 themes x
easy/medium/hard + 3 arenas). The APK's `STTrackManager::AddTrackFileMap(name, STStage, STLevel)` /
`LoadTrack(STStage, STLevel)` shows that the track set is enum-indexed.

| key | file | content |
|---|---|---|
| Track_texture | `tt` | LZ11, texture bank (names, e.g. `grid3`) |
| TrackCol | `tc` | LZ11, **collision + nav, decoded 2026-12-19**, see below |
| Sections | `se` | **decoded**: `u32 nsec; u32 vis_mask[nsec]; u32 nprops; u32 prop_section[nprops]` (`STTrack::SetVisibleSection`) |
| Entities | `en` | **decoded**, see below |
| TrackN / TrackN_remap | `tNd` / `tNm` | LZ11 **precompiled GX display lists** + remap table (texture/palette name → patch offsets in the list). The same idea as an NSBMD polygon block. |
| PropN (+_remap/_anim/_texanim) | `pNd/pNm/pNa/pNt` | props with animation |
| distantobjects | `do_d/do_t` | far scenery |
| sky | `skyd/skym/skyt` | sky dome |
| lN | `lNd/lNm` | further model chunks on some tracks |

### Collision + nav `tc` (decoded 2026-12-19; tool `scripts/analysis/track_tc.py`)
`--check` parses **and rebuilds all 29 tracks byte-identical**; `<track> --nav` lists nav points, `--obj` exports
the mesh + nav routes. Layout found from the APK's `STTrack::Create` (Android loads the same structs as model
"blind data") and confirmed on the DS files. Top-down renders were checked: road coloured by section, walls, and the nav
line centred on the road with the width matching the road.
- Header: fx32 `xmin, xmax, zmin, zmax`.
- **48x48 grid** over those bounds (cell index = `cz * 48 + cx`). Each cell: `u16 n, na, nb, nc`, 3 pointer
  slots (`0x12345678`, filled at load), `u16 tri[n]` as lists A/B/C, padded to 4 bytes with `0xABCD`.
  List = surface high byte: A = floors (0x0xx), B = 0x1xx (walls `0x1FE`, flagged floors `0x100|sec`),
  C = 0x2xx (walls `0x2FE`). Inclusion rule: exact triangle-vs-cell overlap in XZ with a ~2-4 unit margin.
  The game's own data is matched to within a few triangles per track, and a 4-unit margin never misses one, so new
  tracks can use it.
- Triangles, 16 bytes: `u16 base, e1, e2` = indices into a **shared vector pool** (base point + two edge
  vectors, not three vertices); `s16 nx, ny, nz` unit normal (fx 4.12); `u16 surf` (low byte = section id, `0xFE`
  = wall; high byte = list/flags); `u16 colour` (RGB555, maybe the lighting tint under the racer).
- Vector pool: `u32 n`, then fx32 xyz **stored >> 3** (world = value * 8). Android shifts on load; the DS data is pre-shifted.
- Nav block (offsets relative to its start): `pts_off=0x18, npts, routes_off, nroutes, links_off, nlinks`.
  - Nav point, 32 bytes: fx32 `x, y, z`; s16 `up[3]`; s16 `side[3]` (unit lateral axis; Android builds the
    start grid as pos + side * 40, y + 20); `u16 width` (full road width); `u8 flags` (bits 0-4 = route id,
    0x20/0x40 = probably AI hints, to confirm); `u8 flags2` (0x04 seen); fx32 `dist` (cumulative distance along the route; a
    branch starts at its fork's distance).
  - Routes `{s32 first, u32 count}`, `(-1, 0)` = unused slot. Links `{from_nav, to_nav}` = fork (point → first of a
    branch) and merge (last of a branch → point). **The same graph shape as MKDS EPAT/CPAT.**
- Hooks into the game: `STTrack::GetNearestNavPoint(OnRoute)`, `Get{Next,Prev}NavPoint`, `GetTrackDirection`.

### Track registry
`F_02033E9C` (= `STTrackManager::STTrackManager`) registers every track with `F_02033E7C`
(`AddTrackFileMap(name, stage, level)`). The ARM9 name table at 0x02106888 is just its list of string arguments. The map is
**sorted by case-folded STHash of the name** (12-byte records, binary search in `F_020344D8`), so expansion tracks
are new named entries added in an override of the constructor, not a fixed-size array. File paths are
`Tracks/%s/Track.pkg` by name, so mod-folder packs need no path changes.

### Entity file `en` (decoded 2026-12-19; tool `scripts/analysis/track_en.py`, `--check` parses all 29 tracks byte-exactly)
`u32 count`, then per entity `u32 type, u32 name, s32 mode, fx32 x,y,z, u32 rot[3], u32 nprops`,
then props `{u32 key, u32 kind, value}` (kind 0 fx32, 3 int/colour, 4 hash, 5 bool, 6 inline string).
All hashes are **STHash = Jenkins one-at-a-time** (`F_0203B000`; `F_0203B034` = case-folding variant).
Entity types used: `Pickup` (item boxes), `BoostPad`, `JumpLauncher` + `JumpTarget` (launcher names its target
by string), `ReplayCamera` (`IntroCam` flag), `LevelProperties` (fog/background colour), `TriggerLocator`,
`Firework`, `PointLight`, and mission types (`Gate`, `Collectible`, `Trap`, `MissionEndMarker`).
`mode` filters entities per game mode (-1 all, 10 race; other values are missions, still to be mapped).
`rot` = Euler angles in fx32 degrees (BoostPad yaw 111.06, -63.0; 0 on most pads).
`TriggerLocator` has a single `Effect` property: `StickyTrack` (comes in pairs: zone start/end, to confirm),
`Green/Yellow/Red/No/Random/OrderedZone` (missions). **Sticky track is a trigger zone, not a collision flag.**
Start grid: built from the first nav point (see `tc`), not from entities.

### Hazards (`Trap` entities)
`Trap` + `GimmickType`, with state animations `<type>_IDLE/ATTACK/MOVE/JUMP/DESTROYED` from `traps/traps.pkg`.
A trap record is only a type and a position (no path), so each type's movement is in code. Where they are used:
Crab (Seaside Hill, BH medium), ChopperFish (Seaside Hill), Spring (Casino Park, Seaside Hill), Robot (Casino Park,
Final Fortress incl. Turbine Loop), Bumper/LeftFlipper/RightFlipper (CP_easy pinball), Zombie1/2 (HOTD), Crow and
**Egg** (Billy Hatcher; Egg = 67 on BH_medium), Banana/MonkeyBall (SMB), Pot2/Speaker/Balloon(2)/`#0a8252b0`
(Samba). `Rudie`, `Police`, `SentryGun` exist in the code but no track places them.

Donor object mapping (user direction 2026-12-19):
| MKDS object | SASR analogue | status |
|---|---|---|
| Cheep Cheep Beach crabs | `Crab` | direct |
| Pinball bumpers / flippers | `Bumper`, `Left/RightFlipper` | direct |
| Jumping fish | `ChopperFish` | direct |
| DK Pass snowballs | Billy Hatcher `Egg` (BH_medium) | user's pick; check the Egg's movement code (rolls along a route? toward racers?) |
| Goombas / walkers | `Zombie1/2` | user: probably scripted pathfinding; find the movement code |
| Shroom Ridge cars | Jet Set Radio traffic | user's lead. **Not** `Trap`s: JSRF tracks place no traps and their props are scenery by texture name (posters, glow, walls; `pNa` content not decoded), so the cars likely come from another system (code-spawned on routes?). Research: break on the car model's load in a JSRF race |
| Thwomps, Tick-Tock Clock gears, other moving collision | none found | custom native gimmick code (user OK) |

## Feature mapping

| Donor feature | SASR target | Notes |
|---|---|---|
| KCL / M&M collision meshes | `tc` (grid + tris + vector pool) | decoded; generator rule known |
| NSBMD course model | `tNd/tNm` display lists + `tt` | NSBMD already holds GX display lists; split per material, rebuild remap. Retexture via `tt`. |
| Sky model (`_V`) + `.nsbta` | `skyd/skym/skyt` (+ texanim) | |
| MKDS item box (OBJI 0x0065) / M&M powerup spots | `Pickup` entity | direct |
| KCL boost panel triangles (07, 12) / M&M `_boosts` mesh | `BoostPad` entity per panel cluster (centroid + facing from the triangle normal / route direction) | The MKDS panel art stays in the course model; the SASR pad model can be hidden |
| KCL ramp (0C) / M&M `_jumps` | ramp geometry as-is, or `JumpLauncher`/`JumpTarget` for long jumps | `tc` has no jump surface flag; SASR long jumps are launcher entities |
| MKDS cannon (KTPC + KCL 0F) | `JumpLauncher` → `JumpTarget` | close match: both are scripted launches |
| Loop / anti-gravity road (13/14) | `TriggerLocator` `Effect=StickyTrack` zones | SASR already has sticky track |
| Offroad / slippery / fall-out | `tc` surface high byte (meaning of 0x100 floors still to test) + respawn from nav | offroad slowdown may be an entity/zone; to find |
| EPOI/EPAT CPU line; M&M waypoints | `tc` nav points + routes + links | decoded; width from CPOI checkpoint ends / M&M control lines |
| CPOI checkpoints (lap keys); M&M control lines | nav `dist` (cumulative) | SASR tracks progress along nav points |
| CAME intro cameras | `ReplayCamera` + `IntroCam` | |
| Fog/clear colour | `LevelProperties` | |
| Course music (SDAT SSEQ) | sound runtime | Same SDAT format. Load the donor SDAT as a second archive. |
| Minimap (`Map2D`, M&M `maps/`) | native race minimap | the minimap is native already, so it can be drawn from the nav line |
| Hazards | `Trap` + `GimmickType` (see Hazards) | direct matches for crabs, bumpers, flippers, jumping fish; path followers need one new type |

Tracks likely to work early: static layouts (Figure-8, the SNES/GBA retro tracks and similar). Need entity work:
clock_course, pinball_course, airship_course (cannon), rainbow_course (loops), ridge_course (traffic).

## Menus: room for a page 2 (checked 2026-12-19)

The front end is **compiled Sumo scripts**: `FrontEnd/FrontEndScripts.sbn` (`smospkg2`, 79 `smosbin` modules, one per
screen: `FE_Track_select_new`, `FE_char_select`, `FE_Grand_Prix*`, `FE_Shop_Stages`, ...). The VM is DS-only (the
Android port has a different front end), started by `F_0204B6FC("front_main")` on the context at 0x02117CB0 and stepped by
`F_02049354`. Identifiers in the bytecode are 32-bit hashes, not the STHash of plain names. The opcode set is **not decoded**.
- **Track select**: Siff scene `TrackSel` = a fixed 6x4 grid (24 icon slots, lock overlay per slot, 24 cursor keyframes
  `PULSE_01..24`). The script holds the slot list (`SeasideHill_Easy` ... `Jetset_Hard`), the picture prefixes
  (`tracksel_trackimage_topscrn_`, `Topbox_TrackMap_`) and `g_SelectedTrackIndex`.
- **Racer select**: Siff scene `charselect` = a 5-wide grid with `UNLOCKED/LOCKED/USED` states per slot. The script
  holds the roster (Sonic ... Opa) and loads `Charsel_TopboxChar_<name>`.
- So neither screen can take more entries without new slots. Two ways to add a page 2:
  1. **Native page (recommended, no VM work):** the renderer already tracks these screens' cursors (the picture the
     script loads on each cursor move, `pick` rules) and draws native panels over them (`ui_panels.c`). A page toggle
     (L/R, or a tab drawn in the 16:9 side space) draws page 2's icons over the same 24 slots. On confirm, the chosen slot
     is remapped to an expansion track at the registry (`F_02033E9C`/`F_020344D8`), so the race loads
     `Tracks/<pack>/Track.pkg`. Lock state, time records and the course map panel would come from our own data.
     For racers it is the same idea, once characters exist.
  2. **Script-level:** decode the smos bytecode (VM loop still to locate), then add slots/pages to the scripts and new
     Siff scenes (`siff.py pack`). This is more native-looking, but a much larger RE job. It is only worth it if other menus need it too.
- Grand Prix cups: the scripts `FE_Grand_Prix*` own the cup ladders. Expansion cups fit the native-page approach too
  (a cup = 4 registry names).

## Characters

A SASR racer (`/Characters/<NAME>/Player.pkg`) is `model.stdl` + 2 LODs (driver and vehicle in **one** model),
an All-Star model `model_as`, and **~30 `STANIM2` skeletal animations** (boost, jumps, spins, taunts,
start, All-Star on/off). Plus racer stats (SSRT `Vehicles` in `/Params/RacerParams.dat`, name→id table
at ARM9 0x0210539C), menu art (Siff scenes), voice clips (`Audio/wav/chvo/...`) and an All-Star move.
The roster arrays have a fixed size in ARM9, so new racers need overrides.

MKDS drivers are rigid-part NSBMDs with **no skeletal animations**, so their animations would have to be made
(procedural lean, spin and jump poses) rather than converted. The All-Star move could reuse a generic one.
Work needed: `stdl`/`STANIM2` format decoding, roster table extension, menu entries. Start this after tracks.

## Plan (smallest steps that each give a result)

1. ~~Decode `tc` and nav data~~ (done 2026-12-19, round-trip exact).
2. ~~**Writer proof**~~ **done 2026-12-19:** `scripts/trackpack/tc_build.py` builds `tc` from world-space triangles +
   nav (fresh vector pool, bounds, grid at 4-unit margin, lists, LZ11 without distance-1 copies). `regen ff_easy` (Turbine
   Loop) differs from the original in 32 of 2304 cells, yet the scripted GP race (`build/turbine_input.txt`, host
   `-fixedrtc -nosave -hash 60`, 14600 frames) gives **identical vram/pal/oam/io hashes on all 243 samples** and pixel-identical
   frames at 10300/11400/13000 (main RAM differs because it holds the file's bytes). Control: the same mesh raised 40 units
   diverges at frame 9900, so the game does load the mod file. Normals: recomputing them changes 492/2193 by up to 34/4096
   (Sumo computed them before the >>3 quantization) and the race diverges at 10680. **Take normals from the most precise
   source (KCL face normals, M&M floats), not the quantized mesh.** Next writer test: an edited `en` (moved item box).
3. **Registry override** of `F_02033E9C`: add names read from a pack manifest in `mods/`.
   Test by launching an expansion name with a copied SASR track.
4. **Converter `scripts/trackpack/`**: M&M first (float meshes, waypoints → nav, control lines → widths), then MKDS
   (KCL → tc, EPOI/EPAT → nav + links, OBJI → Pickup/Trap, KTPC → JumpLauncher, NSBMD → tNd/tNm/tt).
   A per-pack world scale is needed (calibrate on kart size and jump arcs).
5. **Native page 2** for track select (above), then cups, music from the donor SDAT.
6. Path-following gimmick type for moving MKDS objects; then characters.

Risks: physics tuning (gaps and ramps built for the donor's speeds); the polygon budget at 16:9 (MKDS draws the whole
course; one section or split by nav distance); offroad/slowdown semantics (the `tc` high-byte flags are not tested yet);
item and AI behaviour on branching routes.
