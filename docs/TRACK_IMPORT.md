# Track expansion packs: Mario Kart DS and M&M Kart Racing → SASR

Updated 2026-12-21. The host loads converted SASR expansion packs from all three donor ROMs.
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
**Decompilation (checked 2026-12-21):** [SMarioMan/mkds](https://github.com/SMarioMan/mkds) (MIT, fork of RonyxDumb/mkds),
a byte-matching C decomp built with ds-decomp (dsd, the toolkit this project already uses). It targets USA `AMCE` SHA-1
691e00d9…48785, **the same dump as `Game/Mario Kart DS.nds`**, and reports 11,498/11,498 functions matched (99.83% of bytes,
2026-11). It has `config/usa/arm9/symbols.txt` plus overlays (`src/00`, `01`, `03`). Few gameplay files have names yet
(`Course/MapObjectModel.c`, `Kart/KartAiCallbacks.c`, `Race/RaceCellTables.c`, ...), so most behaviour is matched C under
address names. Use it to read map object behaviour (Thwomp, Tick-Tock gears, snowballs, Shroom Ridge cars) and CPU
pathing instead of disassembling it ourselves. Their code is MIT, but every port is written natively here; nothing is
linked or recompiled from MKDS. ai-tdd-labs/mkds-decomp is EUR-only and ~7% done.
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

### Mario Kart DS CTGP (user-supplied, `Game/Mario Kart DS CTGP.nds`, 42.6 MB, added 2026-12-21)
- The named retail courses match MKDS in model, collision and route data. The numbered archives include
  75 race entries (hex 37 through 71 and 78 through 87). Entries 72 through 77 lack race routes.
  Keep the source IDs even where two courses share collision, such as 66 and 6F.

### MKDS and CTGP race packs (2026-12-21)

Run from the repository root. The first two commands are needed only to populate the donor folders.
The SASR extraction in `extract/files` supplies the base level, menus, audio, sky mesh and map frame.

```powershell
.\.venv\Scripts\python.exe scripts/research/nds_extract.py 'game/Mario Kart DS.nds' extract/donor/mkds --narc
.\.venv\Scripts\python.exe scripts/research/nds_extract.py 'game/Mario Kart DS CTGP.nds' extract/donor/ctgp --narc
.\.venv\Scripts\python.exe -I scripts/trackpack/mkds_convert.py build/mkds_packs
.\.venv\Scripts\python.exe -I scripts/trackpack/check_mkds.py build/mkds_packs
.\build\host_xp\sasr_host.exe 'game/Sonic and Sega All Stars Racing.nds' -mods build/mkds_packs/mkds -window
```

The packs hold no menu scripts: the port's built-in menus list them ("Menus" below), so several packs can be merged
into one mod folder (at most 128 tracks). They need a build with the pack menus (2026-12-21 or later). In a visible
window the host adds `build/portdata` (the menus) itself; for `-glhidden` runs merge `build_fe.py --out` output into
the mod folder. Each adjacent CSV lists donor IDs and conversion counts. Rebuild one pack with `--pack mkds`. The
checker expects all seven. (Older output with `mkds_nitro` / `mkds_retro` and a FrontEndScripts.sbn replaces the
built-in menus: regenerate.)

| Directory | Race entries | Count |
| --- | --- | ---: |
| mkds | The 32 retail courses: 8 cups, names, pictures (`mkds_menu.py`) | 32 |
| ctgp | 75 CTGP races: 18 cups, names, pictures | 75 |
| mkds_extra | Unused and test courses with race paths | 8 |

- Static course NSBMD positions scale by 16 to KCL/NKM space, then by 1.6 to SASR units.
  Read external BTX0 or embedded textures. Reconstruct KCL triangles from face and edge normals,
  retaining the original face normal. The KCL prism offset points 16 bytes before the first record.
- KTPS anchors the grid. Follow the first closed EPAT cycle, subdivide EPOI segments, sample the
  nearest floor and use CPOI gate spans for approximate widths. Generate a minimap, cameras, a
  gradient sky, OBJI 0x65 pickups and boost pads. Every section draws the full model.
- **All 32 retail tracks can be lapped by the AI (2026-12-21).** Host, 19000 frames, `-mmlog -1` positions against the
  nav route: every AI racer laps, falls are rare. Six tracks had trapped every AI racer; the fixes in `mkds_convert.py`:
  - *Cannons* (KTPC + KCL 0F: airship, pinball) = `JumpLauncher` -> `JumpTarget`. The launcher (update 0x020179D8) fires
    for a racer within 500 units (largest axis) that is past the plane of the second nav point before it and higher
    than 10 below it. So it goes just under the last floor before the cannon mouth, not at the mouth.
    It flies each racer by (target - launcher) from where that racer leaves the ground, so the converter subtracts the
    ramp's length. Flights over 2500 units are held on a straight line and ended at the target by `hle_racer_handling`
    (the game's own loft of 1/4 of the distance goes through the tube's roof, and steering drags the target along).
    Since 2026-12-23 `cannon_fly` gives them MKDS's speed (0x020708A4: 30 units a step, from 1000 units before the end on
    20 + 1/100 of the way left; pinball's tube takes 3 s, was 12), tilts the kart along the path (racer +0xFC = right, up, forward) and
    `hle_mtx_lookat` swings the camera by the same angle (`sasr_track_view_pitch`), so it looks at the exit.
  - *Platforms* (lava blocks, gears, drawbridge, turntable, rolling log): see "Map objects, third part".
  - *Loops* (KCL 13, rainbow): nav position and up vector follow the nearest loop face, and a pair of `TriggerLocator`
    `Effect=StickyTrack` zones encloses each stretch with up.y < 0.5 (3 nav points before, 4 after), named as
    SASR's own (`STICKY`). Without the zones karts climb the loop and fall off at the top.
- **Fixes after the first device test (user, 2026-12-21), all host-verified, not yet retested on a device:**
  - *Gravity* (`gravity` line in the `.trk`, 2.36): SASR pulls 0.18 per update at speed ~15, MKDS 0x2B9 = 0.17 at ~7.5
    on tracks 1.6 times smaller. With SASR's own, about 30 crests on 11 tracks were flights of 1000-2400 units into the
    next wall (Pinball nav 64). `hle_racer_handling` scales racer +0x718 for the call while airborne outside StickyTrack.
  - *Drifts* need nav flags 0x20 (positive curvature) / 0x40: the drift timer (+0x860, starts at 45) is only refilled
    there. `tc_build.corner_flags`, fitted to the stock tracks (79 % match).
  - *Falls*: surface 0x2FE resets a racer at once; without one the game waits 180 airborne frames. Out-of-bounds planes
    get it, `safety_net` lays it under open drops, `pits` marks floors with no way back to the route (Delfino canal),
    `clear_falls` lowers planes lying just under a dip.
  - *Floors*: `split` (edges over 1500, first 2500: the hit test overflows, GBA Luigi Circuit hung on a white screen), `uncross`
    (MKDS lets the slopes of a dip run on below each other; racers fell through Cheep Cheep Beach).
  - *Textures*: MKDS models use Maya texture matrices (texMtxMode 0): t moves by (1 - scale) * height. Seen on mirrored
    textures as swapped halves (seams in the road, garbled Waluigi sign).
  - *Lane width* = twice the way to the nearer road edge (stock: the road's width). CPOI gates reach far past it.
  - Debug: `SASR_LOG_RACER=N` logs the player every N updates, `-N` also every AI racer each update.
  - Left: the AI still falls off Rainbow Road's unfenced bends (about 7 times a race), and now and then on Banshee
    Boardwalk and the GBA beach/sky tracks.
- **Second round after the user raced all tracks (2026-12-22), on the Odin 3 since d9824d9:**
  - *Sound was dead with any pack*: sound addresses were cut to 27 bits, but the expansion RAM (0x0C000000) needs 28
    (`snd_hw.c`, `snd_driver.c`). **Test packs with `-wav`, not only `-noaudio`.**
  - *Boost panels* are MKDS's own faces (KCL kinds 7, 18, 19), not SASR pads: `Expansions/<name>.pad` = u32 count, then per
    triangle fx32 throw + fx32 forward speed + 9 fx32 corners. `ride_panels` calls the game's pad boost on contact and keeps its timer up
    (60 frames as in MKDS). Kind 12 throws up, see the third round.
  - *Music*: `mkds_music.py` adds MKDS's 28 course songs to the game's archive (`sdat.py`, `Audio/ssr.sdat`, the same file in
    every MKDS/CTGP pack); `music SEQ_mk_<n>` in the `.trk` picks one (`hle_track_load`: STTrack +0x50 = sequence number,
    normally by world through 0x02106708 -> 0x02106780). FUN_02059AC8 loads a song into a 0x20800-byte heap: too small for
    MKDS's largest (138 KB), so `hle_snd_heap_create` moves it to expansion RAM at 0x30000. CTGP tracks take turns
    through the MKDS songs for now; its own 32 extra songs are in `extract/donor/ctgp/data/Sound`.
  - *Own sounds*: `Audio/tracks/<name>.xml` is empty (was Turbine Loop's robots and lightning).
  - *Minimaps*: MKDS's own (`mkds_map.py`), fitted to the route by trying 4 quarter turns; drawn from the route if the map
    has another size (CTGP) or the route leaves it.
  - *Cameras* (`mkds_cams.py`): 24 ReplayCameras, each at the spot beside the road that sees most of it past the model's
    geometry, the 3 best as intro shots. They were 12, always 180 units over the road's edge.
  - *Course page*: spinning map (`ui_layout.c`: `pick course */PortTextures/Track_* /BG/*/MAP_BGMap_0.pkg`; needs
    `picture` = the track's name), preview pictures without wrong palettes (the game keeps an empty tile in front).
  - *World*: the base stays Turbine Loop (world 5, level 0); the only world code left is a rare lightning flash whose sound
    is not loaded. Pack tracks are not in time trial, so its records and ghosts are not written.
- **Third round (2026-12-22), confirmed by the user on the Odin 3; loudness raised once more after that (.pad records grew from 40 to 44 bytes: app and packs must be updated together):**
  - *Mini jumps* (kind 12: GBA Bowser Castle 2, SNES Choco Island 2, GBA Sky Garden) flew too far. The surface variant is
    bits 5-7 of the KCL attribute, not 13-15 (every pad had the strongest throw), and MKDS also holds the kart to a forward
    speed per variant until it lands (0x0216559C: 7, 6.25, 4, 6.5, 3.75). `ride_panels` now flies the whole arc; racers slower
    than the pad are pushed (one respawning before the pit fell in 26 times). 37 throws in a race, none fell in.
  - *Songs* were always MKDS's own banks and waves, but written for 16 channels; the game gives music 8, so 23 of the 28 lost
    notes. The pack's song has channels 16-31 of the driver (`sasr_sound_own_channels`); the DS's 16 stay as they were
    (unmodded sound byte-identical).
  - *Loudness*: `music SEQ_mk_27 1.89`: the number is the gain (`mkds_music.LEVELS`), with a soft limit on peaks. Equal RMS
    was still "a little too quiet" on the Odin 3: MKDS's songs carry more bass, up to 5 dB quieter on small speakers. Now set by
    BS.1770 loudness at race volume (-5.2 dB), half of it above 300 Hz only, never louder than the game's loudest (-13.9 LUFS).
  - Measure with `SASR_SND_SOLO=1 -wav FILE` (imported song only). Remember the archive volume of a sequence is linear.
  - Not imported: MKDS's ambient sounds. They belong to map objects (crowds, waterfalls), so they come with those.
- **Skies (2026-12-22, on the Odin 3, user test pending; app and packs must be updated together):** `scripts/trackpack/mkds_sky.py`.
  - MKDS draws `course_model_V.nsbmd` first, with the race camera's full view: it stands still in the world and shares depth
    with the course (its mountains and huts stand between parts of the track). Behind it is the STAG fog colour.
  - The converter writes it as the skydome, divided by 600 (SASR enlarges its dome that much), with a box of the clear
    colour 22000 away. Skies that reach further (CTGP) are shrunk; `.trk` line `sky <scale>`.
  - `hle_sky_place` (SkyDomePreRender 0x02031D88) keeps it still in the world. Depth is W, and SASR's sky projection has scaleW 0x800
    against the race view's 0xFEC, so skies covered track parts twice as near: the hook gives both the same scaleW.
  - Fixed on the way: clamped textures were moved by whole repeats (`write_tnd`, also road textures and M&M); NSBMD node
    scale and pivot rotations (`nsbmd.py`).
  - Checked: all 32 tracks in races, 15 against the real game at the start line; unmodded frames identical with and without the hook.
  - Open: a clear-colour (often black)
    void below some tracks. A sky drawn at scale k (24 tracks) is k times
    as near as it looks, so it covered the course (user: Coconut Mall's road under its sea; distant parts of 38, 39, 3A, 66, 6F-71, 84 missing).
    Fixed 2026-12-24 in the hook: scaleW / k gives the sky its true depth. All 24 compared on host, app change only.
- **Animated textures (2026-12-22, host-verified; app and packs must be updated together):** `scripts/trackpack/mkds_anim.py`.
  - `course_model.nsbta`, `course_model_V.nsbta` (clouds): per material a looping slide (no retail course turns or resizes one);
    `course_model.nsbtp`: texture swaps (lava, sea, wall flames, pinball tunnel). One animation frame per 60 Hz step (read from the
    real game's memory). Maya matrix 0x01FF96CC: s - S * transS * width, t + T * transT * height.
  - The display list loads a texture matrix for such a batch; a table behind the list (`'TANM'`, format at `sasr_track_anim` in
    track_registry.c) says which parameters to change. The port does so in guest memory before the instance is drawn
    (`inst_draw_tagged`, fidelity.c); it stops with the pause. Swapped textures get an empty batch each, so the game's remap
    fills in their VRAM parameters.
  - Checked: tracks without animations are pixel-identical to the old pack; cloud drift equals the real game's (Luigi Circuit).
    Not seen on camera: Frappe Snowland's water, Sky Garden's jump pads.
  - Turning, flipping textures (2026-12-24, host-verified; 9 in CTGP 3D, 4A, 51, 60, 61, 7C, 84: windmill, fans, propellers, moon, a walking Koopa, lava,
    a leaping fish): `_turns` bakes the whole matrix (Maya, 0x01FF9828: turns about the middle of the texture) per frame into a table 'TURN' after
    'TENV'; their vertices keep MKDS's own texture coordinates. An older app ignores the table and leaves them still.
  - `tw_sea` (Delfino Square) and `hyu_ike1` (Banshee Boardwalk) are in the files but not in the course models. The seas there are map objects.
  - DeSmuME runs need a ROM file name not used before: a save under the old name changes the menus.
- **Map objects, first part: scenery and water (2026-12-22, host-verified; app and packs must be updated together):**
  `scripts/trackpack/mkds_objects.py`, `runtime/src/hle/track_objects.c`.
  - One more track chunk per course: its display list starts with empty room, then every model once, then a table `'TOBJ'` of
    placements (format in track_objects.c; tNd header +0x41C points at it). Before each draw the port fills the room: per
    object push, matrix, copy of the model, pop. Works in every renderer, costs nothing without the table.
  - Done: trees, mushrooms, houses, pipes, cannons, cows, chandelier, pictures, puddles, Delfino's bouncing figures, the seas of Cheep
    Cheep Beach (rises and falls), Delfino Square, Yoshi Circuit, Banshee Boardwalk. Cards turn about their vertical to
    the camera (0x020E6CBC). MKDS fades objects out past 1100-2500 of its units; here they are always drawn.
  - Trunks and pipes that MKDS gives a cylinder (`MapObj/grpconf.tbl`: kind, view radius, draw distance, shape, size) are walls in `tc`.
  - Reference for the rest: SMarioMan/mkds. Kind table 0x0216B268 (kind, descriptor, argument; descriptor +0x04 size, init, kind data,
    3 draw lists, update list), `src/Main/Unknown/code_020d2dec.c` (CreateMapObject), names `Init/Draw/Update<Thing>`.
- **Map objects, second part: moving hazards (2026-12-22, abcf585, on the Odin 3; app and packs must be updated together):**
  - `scripts/trackpack/mkds_motion.py` replays each MKDS hazard step by step (both games run 60 a second) and stores its loop as keys;
    `mkds_objects.py` says which model, motion, shape and effect each kind gets; `track_objects.c` plays the keys and tests racers.
    What is random in MKDS uses a fixed seed and a long loop. The table's magic (`'TOB4'` now) changes with the format: an app and a pack of different age show no objects.
  - Done: cars, buses, trucks (with tyres), Thwomps, Goombas, rocks and snowballs, moles, Cheep Cheeps, snowmen, bubbles, burners, piranha
    plants with fireballs, crabs, Chain Chomps, Bullet Bills, pinballs, bumpers, fire bars, pokeys, walking trees, airships, manholes, crates.
  - Contact (`touch_objects`, track_registry.c): SPIN calls the game's own spin-out (0x02028634, speed 0x8000 as its traps do), then
    90 updates of rest per racer; stars and shields protect. SOLID and BUMP change the velocity. CRUSH (Thwomp) spins those
    below it while it falls, else it is a wall. Goombas, snowmen, crates and the like give way and come back.
  - Light: `lamp` + `GLOW` = MKDS's camera light and its emission 0x294A (func_02084968) as fixed vertex colours.
  - Checked on host: AI races on all 32 tracks, progress close to the old pack's where compared; the pause stops the objects.
    Seen in races: spin-outs, Thwomps as walls, bumpers. Not seen: a Thwomp landing on a racer, crates breaking, walking trees as walls.
  - `SASR_LOG_HITS=1` logs contacts. The `-dbgdrive` player can get stuck on koopa (it cuts corners), with the older pack too.
  - What was left over here: see the fourth part.
- **Map objects, third part: moving platforms (2026-12-23, on the Odin 3; app and packs together):**
  - Done: gears cb and wall gears ce, clock hands cd and pendulum cf (spin racers out), rotating room d0, rolling log d1, lava blocks ca,
    Delfino's drawbridges cc, flippers 1a9, slot machine drums d2 (`platform()` in mkds_objects.py, motions in mkds_motion.py).
  - *Turning things* keep their shape, so their collision stands still in `tc` (disc, upper side of the log); *carrying*
    (`sasr_track_objects_carry`) moves racers on them by what the surface did this step, as func_020e0680. The kart's heading is
    not turned with it (MKDS does that).
  - *Blocks and drawbridges* have real moving floors: their triangles are the last ones in `tc`, with vectors of their own and listed
    in every grid cell they can reach; `move_floor` rewrites them in the game's memory (STTrack `*0x02114718`: +0x238 triangles, +0x234
    vectors, +0x230 file, +0x254 cell pointers) before racers are handled, so every test of the game sees them.
  - The game's hit test wants corners and normal to agree (counter-clockwise from the normal's side) and misses long thin triangles.
  - Checked on host: AI races on Bowser's Castle, Tick-Tock Clock, Delfino Square, Pinball: progress slightly under the old pack's on some,
    at most one fall per racer; pause; `tc` of the other 28 tracks unchanged. Not seen: a kart hit by a flipper.
  - Block sides and turning karts on gears: see "details" below. The raised drawbridge is a solid slab since "Water splashes".
- **Map objects, fourth part: the missing objects (2026-12-23, host-verified; app and packs together):**
  - Added: ghosts (follow the player, fade), mansion coffin with bats, the bats of the pyramid, Cheep Cheep leaping over the boardwalk,
    swinging chandelier and pictures, the walking trees' feet, the drawbridge's frame and chains, the desert's sun with flames
    and fireballs, unseen posts, the Chain Chomp's lunge with its chain, dark spots on the ground under what jumps or walks (`SHADOWS`).
  - Skeleton animations (.nsbca): `mkds_anim.joints` samples them, `rig()` makes one PART object per rigid part (file names `model#mesh_mesh`).
  - The object record is 44 words (`'TOB4'`): the last 7 say what the player sets off (NEAR, HAUNT, CHOMP, LINK) and the flip-book (`track_objects.c` header).
  - Flames and lava bubbles were invisible since the second part: their .nsbta also shifts the texture sideways and widens it.
    `mkds_anim.flames` reads all of it, one picture every 2 steps.
  - Seagulls (0x139) are not in MKDS's kind table: they never appear in the original either.
- **Object sounds (2026-12-23, host-verified; app and packs together, no change to the object record):**
  - `mkds_sounds.py` plays each sound of MKDS's first sequence archive once (entry = the game's sound number) and keeps it as a clip:
    `Audio/mk_objects.snd`, 63 clips, 105 s, 4.6 MB, the same file in every pack. Endless ones are cut to a loop and blended.
    Checked against the port's own driver by playing 12 of them as a course song: loudness curves agree 0.94 to 0.999.
  - `Expansions/<name>.snd` = cues (`mkds_sounds.cues`): LOOP over spans of the motion, SHOT at steps of it, HIT, AFTER a hit, LUNGE, AMBIENT
    (beach surf and insects, mansion). The steps come from the poses, so a change of a motion moves its sounds along.
  - `hle/track_sounds.c` runs them once per step of the animation clock with MKDS's distance, side and pitch rules (`SoundFalloff.c`);
    `sound/snd_fx.c` mixes up to 24 clips beside the DS channels: the game's own effects lose no channel, the guest sees nothing.
    They follow the effects volume of the options, and are held when the race is paused.
  - Level: `LEVEL` in `snd_fx.c` (1.4). `SASR_LOG_SOUNDS=1` logs every clip that starts.
  - Not there: a vehicle's horn after a star hit it (ours do not hop), the cheering figures of Delfino Square, kart surface sounds.
- **Map objects, details (2026-12-23, host-verified; app and packs together, object record unchanged but a new behaviour TRAIL):**
  - Piranha Plants run `UpdatePakkun` whole (`mkds_motion.piranha`): bob, turn, lift the head, swell, spit at frame 10 of the mouth's animation.
  - Flying fire is MKDS's own particle pictures (`mkds_sparks.py` reads `MainEffect/RaceEffect.spa`): files `ef_*`. TRAIL objects
    show their owner's place of `age` steps ago, shrink and rise: no motion data.
  - `looks()`: pictures of an object whose texture slides (flames, Rainbow Road's stars, flippers), one copy of the model each. A `~x` in a file name
    says what it is used for: `car_tire~bus_a` (tyres are PARTs that turn), `water_efct~bk_wave` (the fish's splash with that animation).
  - Gears turn racers: the lasting heading is the matrix at racer **+0xD8** (3 x 3, level); the game makes +0xFC of it every update, a turn
    written only there is lost. `sasr_track_objects_carry` returns the turn. The sides of Bowser's Castle's blocks push racers out (BOX hit below the top).
  - Sounds at the step an object appears or goes were lost (it is hidden between a hidden sample and the next): `cues` moves them to a visible step.
  - `water_efct` in most courses is the splash of a kart that falls in, not scenery. Not there: object kinds 0x2 and 0x8.
- **Fog (2026-12-23, host-verified; app and packs together):** `mkds_sky.fog`. Four retail courses have it (STAG +5: Luigi's Mansion, Desert Hills,
  Rainbow Road, Choco Mountain) and ten of CTGP.
  - Colour, start and slope go into LevelProperties. MKDS stores 256 depth steps per unit, SASR about 816 for the same way, and slopes are powers
    of two, so the course's curve (three kinds, `InitRaceFog`) is sampled anew: `.trk` line `fog` = 32 densities.
  - `place_fog` (track_registry.c, from the sky hook) writes them each frame and puts the game's own table (0, 4 ... 124) back on tracks without.
  - Materials keep their fog bit, also the sky's: the mansion's windows glow in the mist. Start lines of the mansion and Desert Hills match DeSmuME's.
- **Water splashes, waiting sun, solid drawbridge (2026-12-23, host-verified; app and packs together):**
  - *Splash:* object kinds 0x5, 0xE, 0xF give the course's water or lava level (beach: the moving sheet). `splashes()` adds three groups per
    course with the sets kind DIVE: the player's (wave model + particles) and two the others share (particles only, as MKDS). `follow` /
    `dive` in track_objects.c see a racer cross the surface at more than 2 units a step, move a group there and start it. Sounds 0xCE
    (water) and 0x15D (lava) only where the course's deadly planes are of variant 1 or 2 (`falls`).
  - Particles are MKDS's own effects (RaceEffect.spa 0x37, 0x38, 0x39 lava, 0x40 and 0x41 fish), simulated by `mkds_sparks.burst`.
  - The camera stays where it was until the kart is put back (`sasr_track_camera_held` in the LookAt hook; units there are not the world's).
  - `under_water` (mkds_convert.py) puts deadly planes over water 60 units below it: the game fades out near one, before the kart got there.
  - *Sun:* `shine`: sets out when a racer is in lap 2 (laps are counted from the nav point, racer +0xB50), waits at its places until one is
    within 1200 units; its fireballs (sets kind SHOT) start at steps of its round, two sets that take turns.
  - *Drawbridge:* BOX hit whose axes tilt with the pose (`Hot.tilted`), top 10 units below the road on it.
  - The header's material index of the object chunk is cut at 63 entries: the port needs the last one (MARK), nothing reads it for objects.
  - Checked: drops into the water on 13 tracks (one splash each, right height and sound), AI races old against new packs on 10, slab at
    both ends of the bridge's motion, 115 packs validated. Speed on devices not measured.
- **CTGP pack (2026-12-23, host-verified; on the Odin 3, user test pending):** one pack `ctgp` (75 races) instead of five.
  - *Roads:* 17 course models are turned, scaled or moved by their nodes; `render()` now draws every mesh where its node puts it
    (`mkds_sky.parts`). Collision floor covered by the model on those 17: 0% before, 97-100% now.
  - *Names, pictures, cups* (`mkds_menu.write_ctgp`): order from CTGP's cup tables (arm9 0x02175B8E, 0x02175BD2), pictures `CupPicture/NNN.NPCS`
    (NNN = course number, decimal), emblems `morecups_01..03`. Cup names are ours (CTGP has only pictures). 6F, 70, 71 have no name or cup.
  - *Menus:* L / R turn a page in the course and cup grids (`grid.smh`); mkds + ctgp together = 107 tracks, 5 pages, 26 cups, 6 pages.
  - `-dbgtrack` found only the first 64 names of the registry (cheats.c); the game itself always had them all.
  - *Songs* (`mkds_music.py`): CTGP's own 32 are sequences 76-107 of its sdat; course n (>= 0x37) -> sequence byte at arm9 image offset 0x1715D9 + n.
    Levels measured like the retail songs. Every pack writes the same ssr.sdat (96 sequences, limit 128).
  - *Ramps*: many CTGP courses run flat road on under a slope; `uncross(ramps=True)` cuts it there (racers drove through the ramp).
    2026-12-24: also under gentle slopes, sloping floors and ramps whose foot sinks into the road, down to 45 units below (user: Coconut Mall 6C
    could not be finished; 78 and 4C had the same). One floor lying under a whole building is halved if it would break into over 100 pieces.
  - *Fall planes over a road* (Animal Crossing 66 / 6F / 70 / 71): `clear_roofs` takes those parts away.
  - *Large faces*: the game misses floors where a large sloped face lies below (Hyrule Circuit 6B: racers fell through the landing).
    `BIGGEST` 2500 -> 1500 fixes it, all packs, 8 % more triangles.
  - *Pyrenean Harbour (67)*: its route heights are wrong; `navigation` follows the road instead when most points are off it.
  - *Beta Nokonoko (4C), 5E*: racers go under the steep boost ramp before the hole; jumps scripted (`RAMP_JUMPS`). The flight starts at the ramp's lip, so the
    target is lowered by the lip's height above the launcher (without it: 80 units too high and 330 too far at Mushroom Gorge).
  - *Moving item boxes* (kind 0xC9, 78 on 15 courses; 2026-12-24): real `Pickup` entities. The converter gives each a start of its own on level ground and an object
    `BOXES` with that place in its axes and the way as its motion (`mkds_motion.box`, UpdateGroupItemBox). `hle_item_box_setup` (0x02018E30) notes which box starts
    where, `hle_item_box_update` (0x02019090) writes base +0x74 and the ground mark (instance at +0x4C: place +0x10, axes +0x28) before the game's own update,
    which does the pick-up, bobbing and return. New overrides: run `recomp/recomp.py` before building.
  - *Bumpers* (0x1A8, `cream` 0x1B4 on 7E and 49, 0x1B5): bump and wobble (fate `WOBBLE`), stand along the ground's normal; four of Waluigi Pinball's go round on a path.
    Left out: the cream splat on the player's screen.
  - *Once-through of all 107 (2026-12-24)*, found and fixed: the pinball stood 40 units too low (its radius), bats of 46 / 69 vanished at once (height limit only holds as
    they climb away), no ground shadows for cars, rocks, pendulums and the big fish, `pits` killed Bowser Castle's lower road (side routes count now).
    Not in MKDS either: 0x139 (seagulls, Yoshi Circuit); 0x2, 0x8, 0xA are Lakitu and sounds. Goombas on 4F are half in the ground there too.
  - AI racers often fall off courses without walls (SNES Rainbow Road 56, Goomba Lake 58), as on the retail Rainbow Road: they push
    each other off. The game's own behaviour (user, 2026-12-23): leave it.
- **Environment maps (2026-12-23):** Environment Map Cave (52) and shiny parts of 37, 40, 48, 4A, 51, 57, 5F look their texture up by the
  surface normal in the camera's space (TEXIMAGE bits 30-31 = 2; NNS_G3dFuncSbc_ENVMAP: middle of the picture = facing the camera).
  The list keeps the normals (`env` in `write_tnd`), a table 'TENV' after 'TANM' names the texture matrices, `sasr_track_anim` fills them
  from the camera matrix each frame. The picture may turn (`mkds_anim._spin`: 52's river). An older app ignores the table and draws those
  parts in one colour. Map objects with such a texture (7D) stay plain.
- **Ground (2026-12-23):** SASR's floors are all one kind. The converter gives each course up to 16 sorts (`ground()` in mkds_convert.py),
  file `Expansions/<name>.gnd`: 'GRND', count, {f32 speed, f32 grip, u32 sound, u32 dust}; 0 = road. A floor's sort is hidden in its colour in
  `tc`: the lowest bit of each channel and bit 15 (the colour tints karts, a whole-red floor makes them red). The game copies it to racer +0x1F4 (`ground_kind`).
  - *Speed* (`slow_ground`): MKDS kinds 2, 3, 5, 6 = 0.8, 0.5, 0.25, 0.9 of the top speed (+0x6A8; kartphysicalparam.bin, standard kart),
    falling 5 % a step, back at once on the road; boosts and stars drive over it. All racers. `lane_widths` counts only road for the AI.
  - *Grip*: share of the sideways slide stopped each step: MKDS road 0.854, kinds 1 / 2 / 3 / 5 / 6 = 0.049 / 0.244 / 0.171 / 0.122 / 0.012;
    SASR 0.2 everywhere (+0x704) and 0 in a drift (+0x708). The smaller of both, **players only**: with it the AI slid off every bend (Desert Hills -13 %).
  - *Sound* (`sasr_track_sounds_roll`): clips 0x72-0x79, pitch +22 semitones up to the top speed, full volume from a third of it on.
    Not taken: the drift and landing sounds of each ground (SASR has its own), the clicks of planks (0xFFD0, 0xFFD1).
  - *Dust*: the `dust` number is an effect of RaceEffect.spa (rows at arm9 0x02155908; number d = row d - 1): 1, 2 dust (0xF, 0x1C), 3 grass (0x20),
    4 spray (0x1E), 5 mud (0x18, two pictures), 6 petals (0x28), 7 snow (0x26), 8 leaves (0x23). The converter puts the pictures, one piece per step
    of colour/opacity, into the chunk of map objects (`mkds_objects.dust`, behaviour DUST; courses without objects get the chunk for it alone);
    `track_objects.c` moves up to 48 particles (`k_dust`, `sasr_track_dust`) as Nitro's SPL library does and draws them from the chunk's room.
    Ours: the places of the wheels (these cars are wider), mud without MKDS's forward push (it hid in front of the car), nothing beyond 500 units from the player.
    To look at an effect: convert a course with `ground()` patched to give every floor that number.
  - The racer log (`SASR_LOG_RACER`) shows `kind` = the sort. Unpack MKDS's arm9 (BLZ) before reading its tables.
- **Map objects shook as the camera turned (user, 2026-12-23), fixed in the app:** the game scales the world by 1/8 before a chunk draws, so
  objects were placed with 9 bits of the camera's direction (up to 8 units off in Sky Garden). `seen()` in track_objects.c loads the finished
  matrix with all 12 bits. No new packs needed.
- Limits include one CPU route, standard SASR laps. Battle, mission, credits and duplicate D archives are outside these packs.
- Verified all 115 packages structurally. Host software run with `-fixedrtc -nosave` and
  `build/turbine_input.txt` extended to `10400:A:9000` finished Figure-8 Circuit in 1:38.866
  and reached lap 3 on CTGP 37 by frame 14500. Contact sheets are in `build/mkds_nitro.png`
  and `build/ctgp_37.png`. Android untested.

### Packs as zip files (2026-12-24, user request)
- `scripts/trackpack/zip_pack.py build/mkds_packs/mkds "build/mkds_packs/Mario Kart DS.zip"`, the same for `ctgp` -> `CTGP.zip`. Put them into the mods folder
  unopened: any `<mods>/*.zip` with the folder's paths inside is read (`runtime/src/modzip.c`; stored or deflate, CRC checked). Loose files go before zipped
  ones, then the first zip by name. Either pack works alone; what both hold is identical.
- Host: zips = loose files (same 3978 files, states equal over 11400 frames on Mario Circuit and Coconut Mall), each zip alone (menu, race), damaged/cut/foreign
  zips only give a warning. Start to frame 60: 2.8 s zipped, over 6 s loose (the host's 5 s watchdog stopped that run). Needs an app with modzip.c.

### Menus for track packs (2026-12-21)
- `Expansions/<name>.trk` (`base`, optional `title`, `picture`, `logo`, `gravity`, `music`, `sky`) and `Expansions/<any>.cup` (`title`, `about`,
  `picture`, `order`, `tracks a b c d`), read by `track_registry.c`. Pictures: pal256 `.ntft/.ntfp` in
  `Resource/SumoToolResources/PortTextures/` (sizes in `scripts/trackpack/mkds_menu.py`); without them the
  `*_default` pictures of `gp_grid.py` show.
- Grand Prix: the cups follow the game's six on the paged grid (always open). The save has six cup slots, and the
  game's trophy/unlock functions ignore a cup index past them, so pack cups save no trophy.
- Single race: going right past the last column of the course select (or tapping its arrow) opens `FE_TrackPacks`:
  24 courses a page (6x4, 32x32 icons), the name on the top screen. `grid.smh` is the paged grid of both screens.
  The cursor moves at once, as in the game's course select; the top screen's picture catches up (`top_update`, 2026-12-22;
  before, presses during its ~20 frames were lost). Testing menus: a mod folder with its own `FrontEnd/` overrides `-portdata`.
  Not in time trials: those records belong to the base track's course slot.
- `g_SelectedTrackIndex` stays the base track's real slot. The picked cup/track lives in the runtime
  (`Port_PickCup`, `Port_PickTrack`; `Port_RaceTrack(mode, race)` answers), and `SetupInGameData` / `FE_Loading`
  (patches.py) use its registry name, title and pictures.
- Host-verified: full cup of 4 races, results, retry, change course, back to a game cup after a pack race, time trial
  and no-pack menus.

### M&M Kart Racing (YMZE, `extract/donor/mmkr`)
- 11 tracks in `data/tracks/` (abstract, alien, alien_c, arctic, choco, city, collos, farm, forest,
  nascar, vulcanoes). `<t>_track.bin` = LZ10 NSBMD (MDL0 + TEX0), `<t>_track.nsbca` (animation).
- Collision: `<t>_vertices.dat` (u32 count + float xyz) / `<t>_faces.dat` (u32 count + u16
  indices); separate `_boosts`, `_jumps`, `_slides`, `_slowdowns` vertex/face pairs. **These meshes are floor only.**
- **Walls: `<t>_coll_data.dat`** = u32 count, then 13-byte records float x, y, height, s8 group. Model point =
  (x, height, -y). Group >= 0 = closed loop, < 0 = open line. The car update (0x02009FE0) takes the nearest segment
  within +-5 units of height and hits within 1.5. Each group has a runtime enable flag (+8); alien_c and collos switch
  groups from the third on and off with moving gates (0x0202E624, 0x02030018).
- AI: `<t>_waypoints_1..4.dat` (float), checkpoints `<t>_control_lines.dat` (float segments).
- Minimap `data/maps/map<i+1>.*` (Nitro BG, 256x192 4bpp illustrated pictures, route drawn in), i = the track's
  index in the ARM9 name table at 0x020615F4: forest, choco, city, arctic, alien, farm, vulcanoes, nascar, alien_c,
  abstract, collos. Menu previews `data/menu/_ss_<t>` (8bpp, extended palette slot = NSCR bits 12-15, palette
  `_ss_palette_upper`). Sound `data/sound/ingame.sdat`. Item placement not yet found (not in the track files;
  possibly in ARM9 or derived from waypoints).
- ARM9 is BLZ-compressed (module params at 0x02000BBC: compressed end 0x0203D5D4); decompress before searching.
- **Sky: there are no sky models or images.** Each track's init (0x02025C4C forest .. 0x0202F164 collos, one per
  track, same order) calls G3X_SetFog(on, mode 0, shift 7, offset 0x12C), sets FOG_COLOR = the clear colour
  (alpha 31), loads a linear fog table (0..124) and G3X_SetClearColor(colour, 31, 0x7FFF, 63, 0). Depth is
  W-buffered (SwapBuffers 2), so the far scenery fades into a flat sky colour. collos: no fog, sky textures in its
  mesh. Colours (BGR555): forest 28A0, choco 6739, city 1400, arctic 7D29, alien 2842, farm 17FF, vulcanoes 0D51,
  nascar 7D6B, alien_c 7C21 (fog 7C2A), abstract 635D, collos 12D9 (`MM_SKY` in the converter).

## SASR track format (what is known)

`/Tracks/<name>/Track.pkg` is a text manifest (`key<TAB>path` lines). Track names are a
**hard-coded string table in ARM9 at 0x02106888** (`ssh_medium` ... `seasidehill_arena`, 8 themes x
easy/medium/hard + 3 arenas). The APK's `STTrackManager::AddTrackFileMap(name, STStage, STLevel)` /
`LoadTrack(STStage, STLevel)` shows that the track set is enum-indexed.

| key | file | content |
|---|---|---|
| Track_texture | `tt` | LZ11, texture bank, **decoded 2026-12-21**, see below |
| TrackCol | `tc` | LZ11, **collision + nav, decoded 2026-12-19**, see below |
| Sections | `se` | **decoded**: `u32 nsec; u32 vis_mask[nsec]; u32 nprops; u32 prop_section[nprops]` (`STTrack::SetVisibleSection`). Section s = chunk `Track(s+1)`; the camera's section (collision `surf` low byte under it) draws the chunks in its mask, props by their section; `lN` = low-detail stand-in drawn while chunk N is hidden. Runtime notes: `runtime/src/hle/fidelity.c`. An imported track can use one section (always drawn) |
| Entities | `en` | **decoded**, see below |
| TrackN / TrackN_remap | `tNd` / `tNm` | LZ11 **precompiled GX display lists** + remap table, **decoded 2026-12-21**, see below |
| PropN (+_remap/_anim/_texanim) | `pNd/pNm/pNa/pNt` | props with animation |
| distantobjects | `do_d/do_t` | far scenery |
| sky | `skyd/skym/skyt` | sky dome |
| lN | `lNd/lNm` | low-detail stand-in for chunk N (draw distance 0.5), see Sections |

### Display lists `tNd` / `tNm` and texture bank `tt` (decoded 2026-12-21; writer in `scripts/trackpack/mmkr_convert.py`)
Same layout for `pNd`, `do_d`, `skyd`. Checked on every track: the size word equals file length - 0x4BC.
- `tNd` (LZ11, id `0xD1000009`):
  - +4 vertex shift w1 (world fx32 = VTX value << w1); +8 node count (0 for tracks, props e.g. 17); +0xC bbox shift w3.
  - +0x10 s16 bbox min xyz + size xyz (<< w3 = fx32); +0x1C fx32 bounding sphere centre xyz + radius.
  - +0x2C batch table, 64 x 16 bytes `{STHash(lowercased tex name), DIF_AMB param offset (from DL start), 0xFFFFFFFF, u16 w, u16 h}`.
  - +0x42C batch count, 0, 0; +0x438 32 node-hash slots (0xFFFFFFFF for tracks).
  - +0x4B8 DL size; the DL starts at +0x4BC.
  - The DL is a standard packed GX list. Track batch = `TEXIMAGE(0x40030000 placeholder) PLTT(0) POLYGON_ATTR DIF_AMB(0xFFFF)`
    `SPE_EMI` then `BEGIN COLOR TEXCOORD VTX16/XY/XZ/YZ/DIFF ... END`. Baked vertex colours, no normals.
- `tNm`: 0x30-byte entries `{texname[16], cmd_off, param_off, palname[16], cmd_off, param_off}`; offsets are from the
  DL start (cmd_off = the command id byte). Patch (FUN_02038944):
  - TEXIMAGE = (DL value & 0xC0030000) | bank param, so only transform mode + repeat come from the DL.
  - PLTT = palette address >> 3 (4-colour textures) or >> 4.
- `tt` (LZ11): `{0xE1000001, ntex, npal, -1, -1}`; then
  - textures `{name[16], u32 size, u32 TEXIMAGE param without address, data}`;
  - palettes `{name[16], u32 size, 0, data}` (partial 256-colour palettes allowed).
  - SASR never uses 4x4 (format 5). Banks are 82-218 KB.
- Tools:
  - `scripts/trackpack/gxdl.py`: GX DL decode/encode.
  - `scripts/trackpack/nsbmd.py`: BMD0 reader; dictionary data offset = dict + u16(dict+6); material +0x1E flags,
    +0x20/+0x22 w/h, texture scale at +0x2C when flags bit1 is clear.
  - `scripts/trackpack/dstex.py`: decode all DS formats incl. 4x4, re-encode to 16/256 colours.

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

### Track registry (decoded 2026-12-19; override `runtime/src/hle/track_registry.c`)
`F_02033E9C` (= `STTrackManager::STTrackManager`, object at `*0x027E0094`) registers the 24 tracks (stage 0-7 x level 0-2,
track index 0-23) and 3 arenas (stages 8/10/9, index -1, arena flag) with `F_02033E7C` (fill a record) + `F_020344D8`
(insert). The ARM9 name table at 0x02106888 is just its list of string arguments. Manager layout:
`+0` current record index, `+4/+8/+0xC` record array count/capacity/pointer, `+0x10/+0x14/+0x18` name array
count/capacity/pointer. **Both arrays are allocated with capacity 32 (`F_020341F8`, `F_0203421C`) and never grow.**
- Record (0x28, sorted by `+0`): `+0` key = `stage << 16 | level`, `+4` name[0x14] (folder of `Tracks/%s/Track.pkg`),
  `+0x18` stage = world (minimap `BG/<world>/`, world-specific code paths, a per-world table at 0x02106708),
  `+0x1C` level (minimap `MAP_BG*_<level>`; a few level-specific checks), `+0x20` track index (records, ghosts),
  `+0x24` arena flag.
- Name entry (12 bytes, sorted unsigned by `+0`): case-folded STHash of the name (`F_0203B034`), stage, level.
- `F_020343C8(mgr, name)`: name hash → (stage, level) → key → record index into `+0`. The race setup (`F_02030384`)
  uses it when `Race_SetTrack(name, slot)` (smos native 8:2 = `F_0204D2D0`, stores the name at setup `+0xB84` and the
  slot at `+0xBD8`) set a name, in Grand Prix too (`GP_TrackOfRace` → slot → the same table); otherwise
  `F_02034340(mgr, stage, level)`. The slot also indexes a per-slot array at setup `+0x1FC` (u16 each).
- The game also opens **`Audio/tracks/<registry name>.xml`** (the track's sound list: e.g. Turbine Loop's robot and
  lightning sounds). A missing one does not crash, but those sounds are not loaded and the race plays out differently.
- **The key only has to be unique; nothing checks it against a record's stage/level fields.** That is how expansions
  are added (next section).

### Expansion packs (working 2026-12-19, host-verified)
- **Registry**: `hle_track_mgr_ctor` runs the original constructor, then inserts every `/Expansions/<name>.trk`
  (`base <registry name>` line) as a copy of the base record with its own name and key `base stage << 16 | 0x100 + n`,
  plus a name entry with that key. World, level, track index and arena flag stay the base track's, so the minimap,
  world code and records behave as on the base track, and only the folder differs. The two array constructors are
  overridden to add the number of expansions to their capacity of 32. API `sasr/track_registry.h`.
- **New files from the mod folder** (`runtime/src/romfs.c`): a mod file whose path the ROM lacks is added. NitroFS
  numbers a folder's files consecutively, so a folder that gains files moves to a fresh id range after the last FAT
  entry (its own files keep their data and order; overlays are untouched), new folders get new ranges, and the
  rebuilt FNT/FAT go to the end of the image. `SASR_LOG_READS=1` logs every file the game opens (good for
  finding the paths a pack must supply).
- **Pack tool** `scripts/trackpack/xp_pack.py <mods> <name> --base <track> [--own en,tc,...] [--slot N]`: writes the
  `.trk`, `Tracks/<name>/Track.pkg` (full paths, so only owned files are copied and repointed), the
  `Audio/tracks/<name>.xml` copy, and with `--slot` points course-select slot N at the expansion
  (`SetupInGameData` k1, via `smos.py`). `track_en.py` now has `build()` (byte-exact inverse of `parse()`, checked on all 29).
- **Tests** (Turbine Loop, `build/turbine_input.txt` = GP, slot 6, host `-fixedrtc -nosave -hash 60`, 14600 frames):
  1. *Alias*: `xp_test` = ff_easy with no own files, slot 6 → `xp_test`. The game opens `Tracks/xp_test/Track.pkg` and
     `Audio/tracks/xp_test.xml`; **vram/pal/oam/io/wram hashes identical to the unmodded run on all 243 samples**, same
     file sequence. (Without the audio xml: diverges at 9900. That is how the xml was found.)
  2. *Item boxes*: own `en` with the first race row of 4 Pickups moved from z=8477 to z=6000 (start straight). Identical to
     the unmodded run until frame 10440, then the player drives through them and holds an item at 10560-10620
     (unmodded: no item until the original row). **Mode filter:** that row is `mode=10` and is *not* spawned in this GP
     race; the test boxes had to be `mode=-1`. So 10 is not "race" in general (single race or time trial: to check);
     converters should write `-1` for race items.
- Limits: an expansion shares its base track's time records, ghost, minimap picture and Grand Prix (stage, level) key;
  slots ≥ 27 would index past the per-slot array at setup `+0x1FC`, so a page 2 should reuse slot numbers or override
  that too. Registry names are at most 19 characters.

### M&M converter (working 2026-12-21: `scripts/trackpack/mmkr_convert.py`)
`python scripts/trackpack/mmkr_convert.py <track> <mods_dir> [--slot N] [--colours 16|256] [--chunks 32] [--view 3.2] [--scale 20] [--reverse] [--allvis] [--wall 20]`
writes `<mods>/Tracks/xp_mm_<track>/` (Track.pkg, tt, t1..N d/m, tc, se, en) and registers the pack (xp_pack `register`).
`--slot` puts it in a Grand Prix slot for testing.
- **Axes:** model = (10x, 10z, -10y) of the collision floats (exact fit). Control lines / waypoints (px, py) → model (px, -py).
  World = model x 20 (scale): widths 340-700, laps 19k-75k units.
- **Nav:**
  - One point per control line; the direction comes from waypoints_1. Control lines are ~50% wider than the road and
    can span two roads, so `fit_route` cuts them at the walls and takes the middle of one drivable piece per line
    (shortest closed route). The route crosses no wall on any of the 11 tracks (before: city 8, forest/farm/choco 2).
  - y and up come from the floor under the point; width = length of the fitted piece.
  - **Control line endpoints are not consistently ordered**: the converter puts endpoint 0 on the left of travel.
    Without this, the edge walls zig-zag across the road.
- **Collision:**
  - Floors: M&M floor faces, winding flipped up; surf = section.
  - Walls: M&M's own `_coll_data` walls. Each segment faces the nearest route point in sight (one inside/outside rule per
    loop is wrong where a track crosses itself: alien); obstacles face outwards; open lines get a face on each side. 20 units
    high, but always below the floor that passes over them (`height_at`), or they poke through the upper road.
  - `outline_gaps` links the ends of M&M's outline where it is open to nothing (abstract 6, choco 1, arctic 1). Walls at
    the control-line ends remain only where M&M has no wall in between.
  - An **apron floor** (the control-line strip, 0.3 model units under the mesh) stops falls in the verges between the road
    mesh and the edge walls.
- **Visuals:**
  - **Chunks are spatial, sections follow the route** (2026-12-21). A track holds at most 32 of each and `se` masks are the
    only link. `spatial_chunks` splits the primitives (strips cut at 60 model units) so that the sum of polygons x box
    diagonal is smallest; the game then frustum-culls every chunk by its sphere (tNd +0x1C). Chunk s is always drawn in
    section s. All chunks share one vertex shift, so shared edges round alike (no cracks).
  - Section mask = chunks within the view distance of the section's route. Fog and view distance are M&M's x `--view`
    (default 3.2: fog starts at 2400 world units, solid at 4448). M&M's own (1.0) is ~3 road widths of view.
  - Polygon budget: a whole M&M track overflowed the DS's 2048-polygon RAM with the old far view (nascar peaked ~3150; the overflow
    drops the list's last polygons). Expansions get their own geometry budget (`SASR_GX_XP_BUDGET`, x9 = 18432 polygons) at every fidelity level
    (`sasr_track_expansion_selected()` in fidelity.c's render hook); SASR's own tracks keep the DS budget at
    level 0. Polygon attributes keep bit 15 (fog) from M&M's materials.
  - Lighting is baked into the vertex colours (M&M uses normals); texcoords are scaled by the material's texture scale.
  - 4x4 textures are re-encoded to palettes: 16 colours = 126 KB on nascar, 256 = 244 KB (too big).
- **Entities:**
  - LevelProperties: the base track's entity with M&M's sky. BackgroundColour = the clear colour,
    FogColour/FogEnabled as M&M. SASR applies them as G3X_SetFog(on, 0, slope, offset) (wrapper 0x02039010,
    slope clamped 0-10). Units (both games W-buffer, depth = clip w in 20.12):
    - SASR: the camera scales world by 1/8 (world_to_view 0.125) and the projection has w scale 1, so depth =
      512 per world unit: **FogOffset is the fog start in world units** (BH_medium 400, ff 2000, 32000 = off in
      practice), and the fog runs over 32768 >> FogSlope world units.
    - M&M: perspective near 0x64, far 0x64000 = 100.0 (collos 400), w scale 1, in **model units** (the track is drawn at
      identity scale; the loader multiplies the collision floats by 10): fog 37.5 -> 69.5. Ours = model x scale (`fog_params`).
      An earlier version of this file read these as collision units, 10x too far.
  - Fog is drawn by both port renderers since 2026-12-21 (`sasr/fog.h`): software as the hardware's
    post-pass, GL per fragment.
- **Sky (2026-12-21):** SASR sets its clear colour with **alpha 1** (FUN_02038FF8 -> G3X_SetClearColor(c, 1, ...)),
  so open sky shows the black backdrop; SASR tracks cover it with a skydome. The converter writes one
  (`write_sky`): BH_easy's dome mesh (`skyd`; t = 0 at the zenith, 64 at the horizon, white vertices, no fog bit),
  its own `skym` naming `XPSKY`, and a `skyt` bank with a 64x64 8bpp gradient: M&M's clear colour at the horizon,
  22% darker at the zenith. Host: nascar's blue sky in software and GL.
- **Minimap (2026-12-21):** M&M's maps are pictures, so the converter draws a SASR-style map from the smoothed nav
  route (`write_minimap`), in M&M's orientation (x right, z down: city and nascar fit their M&M maps that way).
  - World map files: `MAP_BGMap_<lv>` (affine 256x256 BG: u8 screen, NSCR format 1), `MAP_BGFrame_<lv>` and
    `MAP_BGTile_<lv>` (bottom-screen frame and chequer, text BGs with u8 entries) all share one "Merged" NCGR:
    chars 0-29 frame, 30 blank, map chars from 31 (<= 256 in all). Palette `BG/Common_BG_Pal.NCLR`; map style:
    white 18 (5 px), navy 91 (1 px outline + 2 px drop shadow), chequered start (1/18). `MAP_INFO_<lv>` ->
    `.info` = 5 s32 {scale x, scale y (world units per pixel, 20.12), offX, offY, angle (20.12 deg)}.
  - Output `BG/<name>/`: `Map.NSCR`, `Merged.NCGR` (the base world's chars 0-30 + the map's), `Map.info`, and
    `MAP_*_{0,1,2}.pkg` (Frame/Tile reuse the base world's screens). The map fits x 8-248, y 28-164; the scale
    grows until the tiles fit the 256 chars.
  - Runtime: `hle_minimap_ctor` (minimap.c) uses the record's own name (+4, a live guest string) as the folder
    when the record is an expansion (key level >= 0x100) and `BG/<name>/MAP_BGMap_<level>.pkg` exists; otherwise
    the base world's map as before. The DS view and the native map both load it.
  - Host (nascar): racer icons sit on the line in both the native map and the DS bottom screen.
  - Synthetic item rows at 15/45/75% of the lap, since M&M item positions are unknown.
  - BoostPads at `_boosts` clusters, **at most 64** (a 65th corrupts memory while loading; alien_c has 134 clusters,
    so the spacing grows until they fit); 12 ReplayCameras (IntroCam on 0/4/8).
- **Result (nascar, `--slot 6 --colours 16`, host):**
  - Full 3-lap GP race: correct textures, items collected, laps count, FINISH, results screen
    (laps 28.0/23.5/23.6 s), AI finishes.
  - The test input is `build/turbine_input.txt` with `10400:A:8000`, the player only holding throttle.
- **All 11 convert.** Decompressed track data (DL + tt + tc), KB: collos 391, nascar 445, alien_c 449, abstract 527,
  vulcanoes 538, alien 631, choco 648, arctic 766, farm 802, forest 919, city 1093 (SASR's largest = SDA_hard 687).
  - On the DS heap, tracks over ~690 KB corrupted memory (city).
  - **With expansion RAM (below) city and forest race intact** (host, 2026-12-21); alien and nascar race as well.
- **Memory: game heap in expansion RAM (2026-12-21, `runtime/src/hle/heap.c`):**
  - The game heap is one 0x2B2C00 block (FUN_020383BC) split into 3 arenas (sizes at 0x021147AC, descriptors at
    0x021147D8). Arena 0 is 0xF5800 in every mode; arena 1 is 0x1BD000 in a race (track data) and 0x89800 in the
    front end, where arena 2 = 0x12C000. FUN_0203818C lays them out under a built-in 0x2B2C00 limit.
  - The allocator FUN_0203803C spins forever when an arena is full. With flag 0x0211479D (set by the track loader
    around `Track_texture`) it allocates top-down from arena 1's end **with no bounds check**. That is how city's big
    `tt` overwrote live data.
  - Port fix: a native **expansion RAM** at 0x0C000000 (the DSi's extra-RAM window; fast path in `sasr_fast_ptr`,
    `sasr_ram_ptr`/`sasr_is_ram` for native code). The heap block goes there and arena 1 gets **+8 MB** in every
    mode (overrides of 0x020383BC, 0x02037FC8, 0x02037F88, 0x0203818C).
  - It is **on only when the mod folder adds files**. `SASR_XRAM_MB=<n>` forces the size; 0 turns it off. The
    unmodded game keeps its exact layout.
  - Native code that followed guest pointers assuming 0x02xxxxxx now uses the helpers: sound samples/sequences,
    minimap, touchpad, DMA.
- **Texture memory: extended texture pages (2026-12-21, `runtime/src/video/texture.c`, `hle/heap.c`):**
  - Races map VRAM A-D as the four texture slots, so the full 512 KB address space is in use (palettes in E).
    TEXIMAGE's 16-bit address (and NNS's texture keys) cannot reach past it; racers, items and track share it, and
    a failed allocation gives address 0 (textures overwrite each other).
  - Port fix: host-side **pages** of 512 KB image + 128 KB palette (8 in a ring). The page travels in PLTT_BASE
    bits 17+ (18+ for 4-colour textures), which hardware ignores; `gx.c` keeps them, `texture.c` reads through the
    page, and the GL cache keys and generations include it.
  - The bank upload FUN_0203ABD8 is overridden (`hle_track_tex_upload`). A bank marked `'XTEX'` (0x58544558) at
    header +0xC (the converter writes it; SASR's banks have 0xFFFFFFFF) goes to its own page while expansion RAM is
    on. The upload gives palettes the "address" page << 21 | offset, so the game's remap writes the page into PLTT.
    Every remap entry needs a palette name (the converter gives each texture one, empty for direct colour).
  - Result: **city at 256 colours (452 KB image) races**, software and GL renderer. The unmodded game never uses
    pages.
  - Limit now: 512 KB image / 128 KB palette per bank (the converter warns).
- **Runtime fixes needed by larger mod folders (2026-12-21):**
  - Boot chip ID: `boot.c` derived it from the image size, while the card reported the header capacity.
    Past 65 MB of image the SDK saw a "pulled-out card" (PXI CARD tag 14) and boot stalled.
    Both now use `sasr_card_chip_id()`.
  - The game caches FNT+FAT (~132 KB) in its main heap at boot (`FS_LoadTable` 0x020CC634, caller 0x020052C2).
    That heap has only a few hundred bytes free, so about 70+ added files made the allocator spin forever at 0x0203809E.
    The override `hle_fs_load_table` (romfs.c) skips the cache once the mod folder added files. Unmodded = unchanged.
- **Open:**
  - One replay camera sits inside scenery. M&M's extra models (props in `<t>_track.bin`) are dropped.
  - **Forest/city polygon load (2026-12-21).** Models: forest 14,316, city 19,985, nascar 5,320 polygons. With the
    10x-too-far view, forest and city overflowed the x3 budget (peaks 8251 / 14591).
    - M&M has no mesh visibility: one node, one mesh per material, one NNS_G3dDraw of the whole track (CStage1 draw
      0x02027E18). It relies on the far plane (projection 0x0201E25C, 60 deg vfov, 4:3): max polygons in view are forest 994,
      city 1434, nascar 915, so **M&M does not overflow the DS**. (An earlier note here said it does: unit error.)
    - **Fixed (2026-12-21): expansion cap x9.** gx.h `SASR_GX_MAX_BUDGET` 9 (capacity; untouched BSS costs no
      memory, gx reset now clears frame headers only) and `SASR_GX_XP_BUDGET` 9; fidelity level 1 stays x3.
      `sasr_gx_budget_raise()` (called at the scene hook) applies it to the list in progress, so a race's
      first list is not built at x1. Host, frames 0-26000: peaks forest 8251 / city 14591 polygons
      (29352 vertex RAM), **0 drops in every window**, city holes gone. Cost, city x3 vs x9 run side by side
      (whole host frame): median 2.79 -> 2.82 ms, p90 3.46 -> 3.66, max 4.01 -> 4.61.
    - **Shield, city, x3 vs x9 A/B (2026-12-21, armv7 builds of 37be6cd, same input.txt, nosave, fixedrtc;
      26 race windows):** peaks match the host per window (deterministic). Game frame (emulation + handoff)
      median 22.55 -> 22.91 ms, max 25.52 -> 27.70; emulation 18.96 -> 19.43; latch 1.79 -> 2.24 (max 3.43 ->
      6.75). **x9 is not the problem: city is ~19 ms of emulation even at x3** (Turbine Loop ~13-14), also in
      windows with < 700 polygons in view: the game submits the whole model (~21k polygons) every frame and gx
      transforms/clips all of it. Audio underruns grow throughout (already at x3).
      Profile (sprof, armv7): gx ~45%, sasr_video_line 11%.
    - **Fixed at the source (2026-12-21): spatial chunks + M&M's fog/view.** Submitted polygons per frame, host, city with
      the same (old) walls so the player drives the same way: 19,454 -> 7,328. Peak list 14591 -> 8837. **Shield** (same APK
      a74657f5, frames 10200-15600, 3 baseline runs): game frame median 23.3-24.0 -> 18.4 ms, max ~27 -> 22.7; emulation
      19.7 -> 15.5; audio underruns down 70%. City is still above 16.7 ms. The app's data folder there is
      `/sdcard/games/sasr/` (mods, input.txt, saves), not `Android/data`.
    - Check: every face of the old packs is in the new ones (city, forest, nascar); 0 RAM-full drops on all 11.
  - **Walls (2026-12-21, user saw karts drive through scenery).** Test: host `-mmlog -1` logs every racer each update; count
    path segments that cross an M&M wall at the route's height, ~8900 updates. City before: 342 crossings (player 204). After:
    0 on city, forest, arctic, collos, vulcanoes, alien_c; abstract 3, farm 4, alien 5, nascar 11 (small pit obstacles),
    choco 29 (thin lane dividers inside the road). The outer walls hold; the player crossed none except 2 on choco.
  - A throttle-only player parks against a wall on city and collos, so timing runs need steering or a wall-less test pack.
  - Texture translation is ignored; jumps/slides/slowdowns are plain floor.
  - The start line is assumed at control line 0 (check per track).
  - All 11 tracks race on the host (19000 frames, throttle only). M&M's moving gates and hazards are not converted.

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

### Geometry budget and detail for ported tracks (from the high fidelity research, AGENT_LOG "Next up 0")
- The DS draws a track as chunks `Track1..N` gated by sections (`se`): the camera's section (collision `surf` low byte
  under it) picks a chunk mask, and `lN` stand-ins replace hidden chunks. A converted track can start with **one section,
  always drawn**. Measured peaks: SASR tracks 1600-1900 polygons per list at level 0, 2461-3532 with every section
  drawn (fidelity level 1, gx budget x3). MKDS draws its whole course inside the same DS limit (2048 polygons), so a
  converted MKDS course drawn whole should fit, but SASR's racers and props cost more than MKDS's (to measure; M&M
  meshes are unknown).
- If it does not fit, the converter can **split a donor course into sections by nav distance** (the nav `dist` field
  orders it) with a mask table that draws the current, next and previous chunks; fidelity level 1 draws everything
  anyway, and level 0 (DS budget) keeps working. `lN` stand-ins are optional (simplified hulls or none).
- Object draw cuts (item boxes, pads, props) are 1600-3800 world units in SASR vs ~9300 for the track; racer LODs switch
  at 90/290. Pick the per-pack world scale (Plan step 4) so donor objects land in those ranges, or ported item boxes
  pop in late.
- The hooks that implement level 1 (`runtime/src/hle/fidelity.c`) work on any registered track, expansions included.

## Menus: room for a page 2 (checked 2026-12-19)

The front end is **compiled Sumo scripts**: `FrontEnd/FrontEndScripts.sbn` (`smospkg2`, 79 `smosbin` modules, one per
screen: `FE_Track_select_new`, `FE_char_select`, `FE_Grand_Prix*`, `FE_Shop_Stages`, ...). The VM is DS-only (the
Android port has a different front end), started by `F_0204B6FC("front_main")` on the context at 0x02117CB0 and stepped by
`F_02049354`. Identifiers in the bytecode are lookup2 hashes (seed 0x04C11DB7), not the STHash of plain names. **The VM is decoded
(2026-12-19): `docs/SMOS_FORMAT.md`, `scripts/ui/smos.py` (disassemble, edit, rebuild; byte-exact round trip).**
- **Track select**: Siff scene `TrackSel` = a fixed 6x4 grid (24 icon slots, lock overlay per slot, 24 cursor keyframes
  `PULSE_01..24`). The script holds the slot list (`SeasideHill_Easy` ... `Jetset_Hard`), the picture prefixes
  (`tracksel_trackimage_topscrn_`, `Topbox_TrackMap_`) and `g_SelectedTrackIndex`.
- **Racer select**: Siff scene `charselect` = a 5-wide grid with `UNLOCKED/LOCKED/USED` states per slot. The script
  holds the roster (Sonic ... Opa) and loads `Charsel_TopboxChar_<name>`.
- So neither screen can take more entries without new slots. Two ways to add a page 2:
  1. **Native page (recommended, no VM work):** the renderer already tracks these screens' cursors (the picture the
     script loads on each cursor move, `pick` rules) and draws native panels over them (`ui_panels.c`). A page toggle
     (L/R, or a tab drawn in the 16:9 side space) draws page 2's icons over the same 24 slots. On confirm, the chosen slot
     calls the race setup with the expansion's registry name (`Race_SetTrack`, see "Expansion packs"), so the race loads
     `Tracks/<pack>/Track.pkg`. Lock state, time records and the course map panel would come from our own data.
     For racers it is the same idea, once characters exist.
  2. **Script-level:** the bytecode is now decoded and editable (`smos.py`), so slot lists, the slot → registry
     table (`SetupInGameData` k1) and button targets can be changed in the scripts. More slots still need new Siff
     grid objects (`siff.py pack`) and script code for a page switch.
- Grand Prix cups: `FE_Grand_Prix` reads the 4 courses per cup from SSRT `GPCups` (`FrontEnd/FrontEndParams.dat`). Expansion cups fit the native-page approach too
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
   source (KCL face normals, M&M floats), not the quantized mesh.**
3. ~~**Registry override** + edited `en` (item boxes)~~ **done 2026-12-19**: see "Expansion packs" (alias hash-identical,
   moved item boxes collected in race).
4. **Converter `scripts/trackpack/`**: M&M first (**nascar races end to end 2026-12-21**, see "M&M converter") (float meshes, waypoints → nav, control lines → widths), then MKDS
   (KCL → tc, EPOI/EPAT → nav + links, OBJI → Pickup/Trap, KTPC → JumpLauncher, NSBMD → tNd/tNm/tt).
   A per-pack world scale is needed (calibrate on kart size and jump arcs).
5. **Native page 2** for track select (above), then cups, music from the donor SDAT.
6. Path-following gimmick type for moving MKDS objects; then characters.

Risks: physics tuning (gaps and ramps built for the donor's speeds); the polygon budget at 16:9 (MKDS draws the whole
course; one section or split by nav distance); offroad/slowdown semantics (the `tc` high-byte flags are not tested yet);
item and AI behaviour on branching routes.
