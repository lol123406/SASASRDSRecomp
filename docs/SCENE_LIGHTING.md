# Scene lighting (every course with lamps; 2026-12-23)

Related: shadows and reflections are separate settings, `docs/SHINY_MODE.md`.

Optional coloured lights on top of the DS's baked colours. Off by default, visual only.
User's art direction: it must fit the low-fidelity DS picture and **not** look like the PS2 Virtua Racing port
(glossy, smooth light on flat polygons). That look may come later as a separate, optional graphics mode.

## Use
- In the game: OPTIONS > VIDEO SETTINGS > LIGHTING = OFF / LOW / HIGH (`video.lighting`, portcfg id 6, default OFF). Second row: it was the 7th, below the 5 visible rows, and the user never found it (2026-12-22); lists now scroll one row early (`optlist.smh`).
  LOW = light worked out at 1/16 of the pixels, HIGH = at every pixel; both 4 lights (user decision 2026-12-22).
- Host: `-light 0-2`, F8 cycles (and re-reads the data file), `-lightdir DIR`, `-dbgtrack ff_easy` = always Turbine Loop.
- Android: `debug.sasr.light=1|2` overrides the setting. Data: `<ROM folder>/lights/<track>.txt` if present, else the APK's
  (`assets/lights`, packed from `data/lights`).
- Works on the DS tracks and on the official APK's track models (since 2026-12-23).

## How it works
- `data/lights/<track folder, lower case>.txt`: format in `runtime/include/sasr/scene_light.h`. Not in the mod folder: files
  *added* there turn on the expansion heap (`sasr_romfs_mods_added`), which changes game state.
- Game side `runtime/src/hle/scene_light.c`: track listener, parser, animation clock (logic steps, stops when paused), one
  `SASR_GXN_CAMERA` native per list; `sasr_light_latch` picks the nearest lights (distance / radius) and fades the last ranks.
- Renderer (`gl_renderer.c`): view position rebuilt from the clip position in the vertex shader, flat polygon normals
  (`light_normals`, draw thread) in a second vertex buffer.
  - HIGH: `LV_PIXEL` variants of the 3D programs. The cost is multiplied by the overdraw (3-4 screens).
  - LOW: `light_buffer` draws the opaque list into a 1/4 x 1/4 target (`LV_BUFFER`: light / 4, alpha = how much applies);
    the opaque scene is drawn by the plain programs; `light_apply` lights the picture in one full-screen pass
    (`NV_` / `EXT_shader_framebuffer_fetch`, else a picture copy; exp 0x8000000 forces the copy); translucent polygons get
    their light per vertex (`LV_SAMPLE`; until 2026-12-23 they read the buffer, which left the casino's glass roads unlit). The formula is shared (`FS_RELIGHT`) and stays inside lowp range on purpose (Tegra 4 speed).
- Look: wrapped matte light, no highlights, quantised (`steps`), added into the room below white. Bright pixels keep their
  baked colour. Not lit: screen-space 2D, translucent A3I5/A5I3 effects.
- APK track models (`hq_draw.c`, `HqdLight`): the same shader text in LIT / LBUF / LSAMP variants of its program, in the same
  passes. The files have no normals: smooth world-space ones are worked out once per model into a static buffer.
  Multiplied and added parts (shadows, glows) are never lit.
- Tracks: `ff_easy` = Turbine Loop, `ff_medium` = Dark Arsenal, `ff_hard` = Thunder Deck (placed by hand); all three Casino Park
  courses, the House of the Dead courses and arena, `jsrf_hard`, `bh_hard`; `bh_easy` (ice cave), `sda_easy` (TV studio) and
  `ssh_easy` (under water) only in those parts: ambient 1 1 1, so their sunny parts stay as they are.
- **Courses in open daylight** have no mood tint (tried 2026-12-23: a duller picture). Those with lamps have a file with ambient 1 1 1; no file:
  `bh_medium`, `smb_easy`, `smb_hard`, `monkey_arena`, `seasidehill_arena` (nothing on them glows). By daylight lights over 5 radii away are
  dropped (`DAY_REACH`), and a frame that no light reaches is drawn without lighting, at no cost.
- Lightning (`flash R G B TICKS`, Thunder Deck): added to the ambient when the **game's own** lightning strikes. In world 5
  `FUN_020316F4` rolls 1 in 500 every logic step, then starts a white screen fade from strength 15 and plays `LIGHTNING`.
  `watch_lightning` only reads the fader (`*0x02114A04`: +0x14 colour, +0x1C strength, +0x20 target); every other white
  fade starts at 31, so 0 -> 15 is lightning. All three tracks have the game's white flash; only Thunder Deck's lights react.
- Colours: amber and pale light turn the blue karts and road pinkish / beige, strong red turns blue road magenta. Keep
  amber near `0.85 0.40 0.05`, red near `0.9-1.05 0.07 0.03` with gain 2.1; check red at the top of its beat.
- Placing lights: `-lightpick "FRAME:X,Y;..."` (picture fractions; FRAME `-N` = every N frames) logs world positions (needs
  `-light 1`, a data file and `-noapk`).
- First draft of a file: `scripts/scene_lights.py` (moods and palettes per track are in it) puts lights along the racing line
  where the scenery shows a strong colour of the palette. **It overwrites**: hand edits go into its `hand` list, or stop using it.

## Checked (host, Turbine Loop, one autopilot lap)
- Off = pixel-identical to the build before (23 pictures); state hashes identical off / low / high (49 samples).
- No light pops while driving: steady lights vs. a tint-only control, 3 windows of 64 pictures.
- LOW vs HIGH: mean difference 0.34 of 255 over a lap, differences only along edges.
- CPU on the host: 3D build about +0.05-0.1 ms.

- Dark Arsenal, Thunder Deck (62 pictures and 55 state hashes per lap): off = pixel-identical on all three tracks; states
  identical off / low / high; LOW vs HIGH mean 0.79 and 0.31 of 255; popping check, 3 windows each: the jumps are scenery and items.
- Lights behind the camera now rank gradually lower (they were dropped at once, which could make the others jump).

## Device measurements (2026-12-22, Turbine Loop, DS detail, autopilot)
3D pass in ms including GPU, the same frames at each level (`debug.sasr.lightbench=1`; `=2` leaves HIGH out: use that on the Shield):

| | off | LOW | HIGH |
|---|---|---|---|
| Thor 1080p | 1.42 | 1.94 | 1.99 |
| Shield 720p | 7.3 | 10.9 | 28.8 (older per-pixel shader, 380 frames) |

- Normal play, mean frame time: Shield off 17.2 ms (58 fps), **LOW 18.1 ms (55 fps)**, HIGH about 27 fps (slow motion). Thor 16.7 at all levels.
- LOW's own passes on the Shield: light buffer ~3.8 ms (incl. vertex upload and normals), applying it ~1.3 ms.
- **Dark Arsenal / Thunder Deck** (same day, DS detail, about one lap of normal play, levels taking turns every 300 frames):

| | 3D pass off / LOW / HIGH (ms) | normal play off / LOW / HIGH (ms per frame) |
|---|---|---|
| Shield, Dark Arsenal | 8.09 / 11.36 / - | 17.43 / 18.90 / - (57.4 / 52.9 fps) |
| Shield, Thunder Deck | 9.13 / 12.90 / - | 17.29 / 18.46 / - (57.8 / 54.2 fps) |
| Thor, Dark Arsenal | 1.45 / 2.08 / 2.08 | 16.71 / 16.72 / 16.71 |
| Thor, Thunder Deck | 1.40 / 2.03 / 2.15 | 16.71 / 16.71 / 16.72 |

- Frames over 25 ms in those: Shield 10 -> 21 and 8 -> 25 of about 3240, Thor 0. No GPU timeouts. The Shield's 3D pass numbers
  cover only the start of the lap (820 frames). It misses 60 fps with lighting off, too.
- **Making LOW cheaper on the Shield** (evening of 2026-12-22, `lightbench=3`: the same frames drawn each way, then 1 s turns in normal play).
  All rows but off use LOW; "old" is what the tables above measured.

| | 3D pass, Dark Arsenal / Thunder Deck (ms) | normal play (ms per frame) |
|---|---|---|
| off | 7.47 / 8.37 | 17.44 / 17.16 |
| 1/4 old | 10.76 / 12.00 | 18.63 / 18.34 |
| **1/4, solid surfaces merged (now used)** | 9.64 / 10.76 | 17.86 / 17.42 |
| 1/6 | 9.40 / 10.42 | 17.93 / 17.45 |
| 1/8 | 9.33 / 10.27 | 17.96 / 17.37 |

  - `lb_draw`: surfaces without see-through texels use a program without a texture (`k_fs_lb_solid`), merged across textures, all of
    them before the ones with holes. Same picture to the pixel. **Switching programs is slow on Tegra 4**: mixed order took 1.9 ms of CPU for 25 calls.
  - A smaller buffer (`debug.sasr.lightdiv` / host `-lightdiv`, 6 or 8) looks nearly the same, but gains nothing in normal play: kept at 1/4.
- Not measured: fidelity 1 (RACE DETAIL HIGH), 120 fps, Odin 3, RG Slide.
- An early benchmark with 8 lights per pixel hung the Shield's GPU ("Submit exceeded threshold 10000ms"). Not seen again
  with LOW (one full benchmark lap plus normal play, two builds). Cause unknown.
- `debug.sasr.drive=1` = autopilot on Android. `build/ref/drive_fast.txt` = input script that skips the intro film (A at frames 120-780,
  user tip 2026-12-22): race at frame ~4100 instead of ~10350 with `drive_in.txt`; also for `-input` on the host. The race differs
  (other start frame), so compare only runs made with the same script.

## Shield: extensions it reports (adb, 2026-12-22) and what they would allow
- Shadows: `EXT_shadow_samplers`, `OES_depth_texture`, `OES_depth24` = hardware-compared shadow map. The list
  only holds polygons in the camera's view, so casters off screen are missing: start with racers only.
- Post-processing: `EXT_color_buffer_half_float`, `OES_texture_half_float_linear`, `EXT_packed_float` (HDR glow at 1/4 size),
  `NV_shader_framebuffer_fetch` (grading without an extra pass), `NV_framebuffer_blit`, `NV_draw_buffers`.
- Measuring: `NV_timer_query` = GPU time per pass, without glFinish.
- Use them as optional paths; Adreno/Mali equivalents exist for most (ES 3 core, `EXT_shader_framebuffer_fetch`).

## Lamps and item boxes (2026-12-23, user request: whatever glows gives light)
- **Item boxes** (`read_boxes`): warm light, a row shares one, only while the box is there (object +0x84 = steps until it is back, +0x74 = base
  position, vtable 0x02104010, update 0x02019090; read only). Known from their first draw on, so a box beside the camera still lights the
  road. They share the two moving lights with the boost flames, and keep their own colours (`GXP_GLOW`). Every track, packs too.
- **Lamps**: `scripts/glow_audit.py OUT all` draws every track's textures, brightest first (props: rest pose from the matrix commands, stored at
  1/8 scale). `scripts/track_lamps.py all --write` has the table of what glows (`GLOWS`, all 27 DS courses and the 32 Mario Kart ones looked at;
  `--tracks DIR` = a pack's Tracks folder) and writes one light per lamp between marker lines. Draft lights from the racing line give way to
  the nearest lamp of their colour, which takes over their reach (`#- light` lines). Files placed by hand (`ff_*`) only gain lamps.
- Pitfalls: big surfaces (lava) need many lights, not one in the middle; pale light bleaches the blue karts: own colours are saturated and
  long neon strips weak (0.45). Compare brightness with `-light 2 -night` at 640x360: smaller windows only show a corner.
- **Moving objects of the Mario Kart courses** (fire bars, fireballs, burners, embers, lava splashes, Desert Hills' sun, chandelier, pinball bumpers
  and flippers): `object HASH N X Y Z RADIUS R G B` lines, a light on the Nth piece that uses that texture. `sasr_track_objects` reports each
  piece as it writes it (`sasr_light_piece`), so the light is where the fire is and gone when it is. The table is `OBJECTS` in `track_lamps.py`.
  They share the two moving lights with flames and boxes.
- A texture with lamps in one part only: `NAME@20-60` (rows) or `NAME@x62-118` (columns). Lava and slime below the road get their light above it.
- **After a pack is converted again** run `track_lamps.py` and `shiny_sun.py` with `--tracks build/mkds_packs/mkds/Tracks`. The log line "N of M object
  lights found" tells whether the lines still match. The custom courses (CTGP packs) have no lamps yet, only item boxes and flames.
- The dark Mario Kart courses need `gain 1.8`, or their lamps are lost in the night.
- Not lights: thrown items, boost pads.
- Checked on host: lighting off pixel-identical and states identical (3 DS tracks, all 32 Mario Kart courses), no popping at box rows, object lights seen in
  place on all 8 courses that have them, with a green test file.
- **Devices** (autopilot, frames 4800-7200, DS detail, no errors): Shield, Seaside Hill medium (daylight, item boxes only): off 56.4 / 56.9 fps,
  LOW 55.4 / 54.4 (two runs). Curien Mansion medium (one run): off 58.0, LOW 57.3, LOW + NIGHT + BLOOM 54.9. Thor and Odin 3 with everything on,
  incl. two Mario Kart courses on the Odin: 59.8. Not measured: Mario Kart courses on the Shield (no pack on it).

## The official APK's track models (2026-12-23, user request)

- While the APK model of a course is drawn (`sasr_hqtrack_on`), `apk_<track>.txt` replaces `<track>.txt`, also when the setting changes during a race.
  A course without one uses the DS file (13 have one; Icicle Valley and Ocean Ruin need none, the 2 Monkey Ball courses and 2 arenas have no lamps at all).
- Made by `track_lamps.py all --write --tracks extract/files/Tracks --apk extract/apk_pack/tracks`, never by hand: lamps from the model's own glowing
  textures (`GLOWS` by name in any case, plus `APK_GLOWS`); a hand-placed DS light stays only where the model has surfaces of its colour (boost pads always).
  Turbine Loop's cyan gate and signal lamps and Lava Lair's torches do not exist there. `APK_HEAD` has their moods.
- `keep R G B`: what bright texels keep. Turbine Loop's and Lava Lair's APK skies are bright day clouds: dimmed / tinted to dusk (lava is red, so it stays).
- Materials: nearly all are plain white, the look is texture x vertex colour, so the relighting is right for them as it is. The "self-illuminated"
  flag does not mark glowing things.

## Boost flames, night, bloom (2026-12-23, user request)
- **Boost flames are lights** (`read_flames` in `hle/scene_light.c`, every track, whenever LIGHTING is on). The game's `0x0202D9C8` (racer) sets
  the flame from the drift charge racer+0x85C against Boost Time 1..3 (+0x720/724/728) and the boost state +0x814: size +0x77C (fx32; 1 and 2
  blue, 4 amber, 6 red), colour +0x796 (BGR555, eased). Racers: pointers from `0x027E0074`, count race+0x774, vtable 0x0210592C. Read only.
  At most 2 of the 4 lights are flames; a lamp fades out before a flame takes its place (`share_flames`, 6 ticks each way).
- **MOOD NIGHT** (`video.mood`, host `-night`, `debug.sasr.night=1`; needs LIGHTING): ambient at 0.24 in the track's tint, lamps x1.45 (warm ones
  x1.1 and paler). **Not on courses in open daylight** (user, 2026-12-23: bright painted clouds and light shafts over a black road, and
  bloom picked them up): courses without a file and those with ambient 1 1 1 stay as they are, at no cost. `night 0|1` in a file overrides that;
  `mk_*.txt` = dark Mario Kart DS courses that only say `night 1` (moonlight 0.42, pale surfaces at half: `keep`).
- **Boost flames keep their own colours** (LOW and HIGH), so bloom picks them up: the two flame objects of a racer (+0x774, +0x778; placed by
  `0x0202B8AC`) own scene instances (inst+0x20 = object + 4), whose polygons get the tag `GXP_GLOW` (`sasr_light_inst_begin`).
- **BLOOM** (`video.bloom`, host `-bloom PERCENT`, `debug.sasr.bloom`; also works with LIGHTING OFF): `platform/gl/bloom_draw.c`. Bright pass to a
  picture ~180 lines high (same glow width at every resolution), blurred, and once more at 1/4 of that; one full-screen pass adds both. Strength 80,
  down to 45 % of that by daylight.
  - Prototype problems, both solved at the cause: *shimmer around upright lamps* = the wide picture was reduced with a vertical blur only, reading one
    column in four; now whole aligned blocks (frame-to-frame jitter within 3 % of a 2560x1440 reference, prototype 40 % above it).
    *Popups, pause menu, item warnings glowed* = they are GXP_SCREEN polygons the game sends first; `build_3d` moves them behind the scene's
    translucent ones when bloom is on, and the glow goes in between.
- Checked on host: options off = pixel-identical (DS and APK models), state hashes the same in every mode, LOW vs HIGH mean 0.1-0.8 of 255, with
  the shiny mode, menu rows. Flame stages seen with shortened Boost Times (test build). Installed on Shield, Thor, Odin.
- Normal play, Turbine Loop, DS detail, frames 4200-7800 (`build/light/play.sh`, `playsum.py`): **Shield** off 58.7 fps, LOW 58.8, LOW + NIGHT 57.7,
  LOW + NIGHT + BLOOM **55.9** (48.5 before the change below). **Thor** 59.8 (its cap) at off, LOW and HIGH + NIGHT + BLOOM. Odin not measured.
- **Bloom made cheaper on the Shield (2026-12-23)**, GPU ms per step at 1280x720: bright pass 3.9 -> 1.0 (same 16 texels, but their places come from the
  vertex shader: *Tegra 4 reads computed coordinates about four times slower*); full-screen pass 1.3 -> 0.45-0.75 (both glows are put together in the small
  picture first, pixels without glow discarded; blending is most of the rest). Same picture (at most 1 of 255), same jitter. Not worth it: 4 or 8 averaged
  reads in the bright pass (0.35-0.41 ms) would bring the shimmer back in part. Left: ~2.3 ms (sum of the steps, estimated); adding the glow in the present pass would save ~0.5 more.

## Next
1. Measure the 12 new tracks and lit APK models on Shield and Thor. 2. Lights from thrown items;
lamps on the CTGP courses. 3. Shield: indexed vertices for the second pass (a smaller light buffer was tried: no gain).
