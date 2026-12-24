# 120 fps by frame interpolation (built 2026-12-23)

Goal (AGENTS.md): 120 fps on the Ayn Thor and Odin 3. The game logic is a fixed 60 Hz step and stays one; in
races the port draws the pictures between two logic steps, each for the moment its display refresh shows. VIDEO SETTINGS > FRAME RATE 30 / 60 / 120 FPS
(`video.fps` 0 / 1 / 2, portcfg id 13, default 120; files with the older `video.fps120` are read; does nothing on a display below 100 Hz, so the Shield is unchanged).

## How it works
The first plan (last section but one) ran the game's render pass twice. Built instead: **the geometry command
stream is replayed**, no game code runs twice and the game cannot notice it.
1. `runtime/src/gx.c` records the decoded GX commands of each 3D list plus the events of the HLE hooks (instance
   key, tag, mesh, native track markers) while it draws the list as always (`REC()`, `record()`).
2. At the end of the list `runtime/src/gx_interp.c build_mid()` pairs each model with the same one in the previous
   list (key = instance address + occurrence; without a key: texture, vertex count, commands, nearest position),
   puts every matrix at a fraction t between the two and replays the stream into an extra list (up to 3 per step). GX state is saved and restored around it.
3. Which t: `g_sasr_interp_plan`, called when a list is complete. Host: 0 and 0.5 (picture 0 = the older list itself,
   pixel for pixel the 60 fps picture). Android `plan_refreshes()`: **the logic runs at the DS rate (59.83 Hz) on every
   device**; each step owns the refreshes in the 16.7 ms that begin half a step after its start, and each refresh gets
   the picture of its own time. A step has 2 pictures, now and then 1 (Thor, 118.5 Hz) or 3 (Odin, 120.9 Hz).
   - Until 2026-12-23 (evening) a step was locked to two refreshes with t = 0 / 0.5. All three devices report 120.00 Hz
     but the Thor runs at 118.5, the Odin at 120.9, the RG Slide at 120.0: races ran at 59.27 / 60.45 / 60.01 steps
     per second. Do not go back to locking.
   - Refresh time and phase are measured from AChoreographer (dlsym). `ANativeWindow_setFrameRate(120)` on API 30+.
4. `platform/gl/gl_renderer.c`: `sasr_glr_latch` draws the pictures in between while the game is stopped, except the last
   (drawn in its turn, `sasr_glr_issue_second`). With the Android plan the game's own list is not drawn at all; when
   there is nothing in between (camera cut, `g_sasr_glr_late`), the new list is shown directly, one step early.
   - Behind schedule (> half a refresh): no pictures in between, so a slow GPU costs pictures, not game speed.

Rules in `build_mid`:
- Camera: eye and rotation apart, translation rebuilt from both. Cut = eye > 25 or > ~30 degrees: no halfway camera.
- Models: load matrix -> world space -> halfway -> halfway camera. Static models get exactly the camera.
  A jump > 12.5 in one step is a teleport (freed instance addresses are used again): drawn at the current position.
- Texture matrices: steps > 8 texels are flipbooks, not halved. CPU-built vertices (snow, trails): halved per vertex.
- No partner: drawn at the current position, seen by the halfway camera.
- APK track animation: `SasrGxNative.anim_frac`.

## 30 fps (built 2026-12-24): half the pictures, 60 Hz steps and input
For weak devices and battery. The game has this mode itself: when the DS is behind it runs two logic steps and one render
pass, which gets the step count (animations keep their speed). The port keeps **one step per VBlank, each with fresh input**,
and leaves the render pass out of every second tick (`runtime/src/hle/frame_tick.c`):
- Skipped in such a tick, by return address: `F_02039290` (geometry reset), `F_0203B2A0` (state draw: HUD minimap dots),
  `F_01FFF010` (scene; its steps are added to the next pass), the swap in `F_020392A0` (its VBlank wait stays).
- `g_sasr_frame_skip` until that tick's VBlank: ds2d draws no lines, the platform shows nothing but still paces and reads input.
- The renderer shows a list at the VBlank it is ready (`s_direct`), not one picture later: that would be two more steps
  of delay. The 2D layers are then one step (minimap dots, clock: two) older than the 3D.
- Races only (`g_sasr_half_rate`). Dual-screen 3D in menus needs every pass; the test for it is the capture bit (DISPCAPCNT
  bit 31) at the tick's start. The byte 0x0211480C looks like a dual-3D flag but is always 1.
- Even times on 120 Hz displays: `present_at_step()` in android_main.c gives each picture a time on the steps' clock
  (eglPresentationTimeANDROID). Refreshes per picture without / with it, of 126: RG Slide 98 / 119 at 4, Thor 115 / 121, Odin 121 / 121
  (the rest is 59.83 / 2 against 118.5-120.9 / 4). Costs 3 to 4 ms. `debug.sasr.presofs` 0 = off, N = fixed tenths of a ms.
- Host `-fps30`, Android `debug.sasr.fps` 30. Checked: Turbine Loop and Icicle Valley with random 1-9 frame steering taps,
  60 against 30: all RAM equal at frame 12500 except time counters, matrix scratch and the music's card buffers; 3D pictures equal.

## Not at 120
Menus, the 2D HUD, the minimap and flat (orthographic) 3D-engine HUD parts stay at 60 Hz; so do real 60 Hz
effects such as the karts' engine shake (up/down every step: the halfway picture shows the mean).

## Tools
- Host: `-fps120` / `-fps60`; `-dump` writes `frame_N_gl.bmp` and `_gl2.bmp` (second picture); `-interplog N`
  (N > 2: statistics every N lists; 1: each model without partner; 2: position of each keyed model).
- `scripts/frame_log.py` + `debug.sasr.framelog=N`: every frame's times, steps/s, pictures per step.
- `-interptest`: rebuilds the *known* list N-1 from N-2 and N; `scripts/interp_check.py` compares it with the real
  one (rms, `--sheet`). A collision (velocity changes within one step) scores badly by nature: mk_beach 11801.
- Android: `debug.sasr.fps` 30 / 60 / 120, `debug.sasr.interplog`; log line `120 fps: N of 600 frames with a second picture`.
- `debug.sasr.latelog` 1: every frame more than 20 ms behind, with the time spent in the latch and in GL.
- `scripts/frame_times.py`: how long each picture stayed on screen, from `dumpsys SurfaceFlinger --latency`.

## Checked after the change to real refresh times (2026-12-23, Turbine Loop, DS graphics)
- Thor, Odin, RG Slide: 59.83 steps/s each, no late step in 2100 frames, every sampled picture on screen for exactly 1 refresh
  (118.5 / 120.9 / 120.0 pictures/s, 125 of 125 each).
- Host: 58 state hashes equal between 60 and 120 fps up to frame 11600, 8 of 8 first pictures identical;
  `-interpat T` puts the second picture at T: its difference to the first grows evenly (0.2: 10-11, 0.8: 19-22, one step 21-24).

## Checked with the earlier fixed half steps (2026-12-23)
- Host, 60 against 120, fixed RTC: all state hashes equal and first pictures pixel-identical on Final Fortress easy
  (also a whole race with results and back to the menu), BH easy and the MKDS pack's mk_beach. (Do not compare
  the turning course model in the course menu: it follows the PC's clock, two 60 fps runs differ too.)
- `-interptest` on 4 DS courses + 2 MKDS, with APK tracks / HIGH / shiny / lighting / bloom: rms 2-11 against 13-43 for
  one whole step of motion.
- Devices, ff_easy (Odin also BH easy + hard), **every picture on screen for exactly 1 refresh** (125 of 125 sampled), also
  with HIGH + shiny 15 + lighting HIGH + bloom:

| | pictures/s | building the halfway list | GL thread per step, all options (game stopped / after) |
|---|---|---|---|
| Thor | 118.5 | 0.8-1.1 ms | 1.4 / 3.9 ms |
| Odin | 120.9 | 0.4-0.6 ms | 0.6 / 2.5 ms |
| RG Slide (Mali) | 120.0 | 0.9-1.1 ms | 2.6 / 13.0 ms (mostly waiting for the display) |

- No sound underruns while racing. The first race after an install loses 80-160 ms of sound at the start with all options
  on (at 60 fps too): the driver compiles the shaders; gone from the second start on.
- **Not checked:** the Shield in a race (its lid was closed; app installed, reports 60.00 Hz, so interpolation is off) and
  anybody's eyes on the moving picture.
## The game's frame tick (reverse engineering notes, still valid)
- Logic: `F_0203ACE8` (top, VBlank/timing), per step `F_02067990`, `F_02036FDC` (input), `F_0203C908`,
  `F_0203C918`, `F_0203B248`, `F_0200F69C`, `F_020316F4` (objects, HUD, voices).
- Between the two, once per tick, **never in the extra pass**: `F_0205EB78` = **sound update** (below) and
  `F_020430EC(queue, 0, 0x0203FF20)` = drains a message queue and changes game state.
- Render: `F_02039290` (waits for the geometry engine, resets the matrix stacks), `F_0203B2A0(obj, 1)`
  (current state's draw method), `F_01FFF010(steps)` (scene render loop, see hle/fidelity.c).
  `F_02043120`, `F_0203C90C`, `F_0203C91C` are empty.
- End of tick: `F_020392A0` writes **SWAP_BUFFERS** (0x04000540 = 3), waits for the VBlank
  (`F_020D8474`), then runs `F_02043074`. The extra pass ends its own list and skips this call.
- Every 3D model is a scene instance (one class, 0x88 bytes) drawn by vtable slot 2 (`FUN_020395e0`,
  hooked: `hle_inst_draw`), from the 4 bins of `FUN_01fff010`. Camera: NNS glb matrix 0x027E00F0.

## Measured (2026-12-21, frame tick hook `hle_frame_tick` + `hle_render_begin`, `-ticklog N` /
## `debug.sasr.ticklog=N`; Turbine Loop tutorial race, fixed RTC)
Host time per tick, idle (sasr_idle: VBlank waits, platform handoff) excluded:

| | logic (tick entry to F_0205EB78) | render (F_0205EB78 to tick end) | of which scene loop F_01FFF010 | emulated frame total |
|---|---|---|---|---|
| Thor (racing) | 0.32 ms (F_0200F69C 0.23, F_020316F4 0.05) | 0.86-0.91 ms, worst 1.84 | 0.59-0.66 ms | 1.53 ms of 16.7 |
| Thor (hint box) | 0.04 ms | 1.01 ms (F_0203B2A0 0.21: the pause state) | 0.61 ms | 1.33 ms |
| host (racing) | ~0.10 ms | ~0.55 ms | ~0.46 ms | |

- An extra render pass costs about 1 ms on the Thor (+ the memory snapshot/restore): the emulated
  part of a logic step goes from ~1.5 to ~2.5-3 ms. The Thor's GL thread needs ~1.1 ms per present
  (no official APK on that device: DS renderer only). Ample headroom: the approach is viable.
- The Thor's display already runs at 120 Hz (Android 13, min = peak refresh = 120): today every game
  frame is shown twice.
- Other guest threads: only the OS idle thread (0x020D6F58, an endless halt loop); all game work is
  on the main thread, inside the tick. Nothing runs between ticks.
- `F_0203B2A0(obj, flag)` calls obj+8 vtable[4] = `F_0204AF7C` -> `F_02049384(*0x02117CB0)`: camera /
  view setup (`MTX_LookAt` 0x020CD078, `F_02039220`) + one virtual; 0.003 ms while racing, 0.21 ms
  in the hint box.
- The "render" column includes `F_0205EB78` (0.11 ms racing), which the extra pass does not run.

## `F_0205EB78(obj, elapsed ms)` = per-frame sound update (2026-12-21)
Sets two volumes from the settings bytes 0x027E0064 -> +0x11E / +0x11F (0-10), runs the voice queue
`F_0205F250(obj + 0xC)` (open, read and close a file, load it, play it, free it), updates the sound
system (`F_0205DEE8`: *(0x021183B4 + 4) vtable +8 with the elapsed ms), counts one timer, and steps the
music fade `F_0205F094` (counter +1 per call, done at 0x50). Repeating it would run those counters and the
elapsed time twice as fast.
Host test (Turbine Loop race, fixed RTC, from tick 5800 = about frame 11850 to 13000), against a run that
is identical when repeated: skipping the call, or calling it twice, leaves VRAM, palette, OAM, IO and WRAM
hashes equal in all samples and 5 of 5 dumped frames pixel-identical; only main RAM (not traced to addresses) and the
sound output differ. No voice line or fade was checked separately in that run.

## First plan: a second render pass (NOT built)
Kept for its facts. Its reason: two finished polygon lists cannot be matched (clipping, culling, LOD). The command
stream before clipping can.
1. HLE the frame tick: after the logic steps, when interpolation is on, run an **extra render pass**
   (`F_02039290`, `F_0203B2A0`, `F_01FFF010` with steps = 0) before the real one, after `F_020430EC`:
   - snapshot guest memory (main RAM + expansion RAM when mapped, DTCM, IO, VRAM, OAM, palettes),
   - substitute interpolated inputs: camera = lerp(previous, current); each instance's world matrix
     = lerp(previous, current) keyed by instance address (translation lerp, rotation nlerp or
     re-orthonormalised); skeletal animation time = current - 0.5 frame where NNS allows fractions,
   - capture its GX list as a separate frame (force-close it at the end of the pass),
   - restore the snapshot. The logic never sees the pass: state hashes must stay identical (testable
     with the existing fixed-RTC hash runs).
   The real render pass then records each instance's matrix and the camera as "previous" for the next.
2. HLE side effects of a render pass must be pass-aware: hq_track prop measuring and retagging,
   fidelity stats, anything that writes host-side state (audio triggers, if any).
3. GL: the handoff carries two 3D lists (interpolated + current) and two 2D snapshots (2D = the
   current one for both: HUD at 60 Hz). The GL thread presents interpolated, then current, half a
   logic period apart. Latency +1/2 logic frame (8.3 ms).
4. APK track animation: `SasrGxNative.anim_ticks` + frac 0.5 in the interpolated list
   (`sasr_forest_pose`/`sasr_forest_uv` already take frac).
5. Android display: request 120 Hz (`ANativeWindow_setFrameRate`, API 30, or the display mode via
   JNI); pace the pair of presents with the swap (two vsyncs per logic step); decide between DS rate
   (59.83 Hz, a repeated frame every few seconds) and locking logic to 60.0 Hz (audio resampler
   follows the output clock already). Setting: interpolation on/off, auto by display refresh; Shield
   stays at 60 (no extra pass).
6. Host first (dump both frames per step: `-dump`), then Thor/Odin.

## Other facts
- Instance transform (decompiled `FUN_020395e0`): pointers, not values: +0x20 -> translation (3 words),
  +0x24 -> 3x3 rotation, +0x28 -> scale (3 words). Slot 2 reads them at draw time, so the pass must
  interpolate the pointed-to data. Not checked: whether instances share it, and who writes it.
- Camera: scene object (*0x027E0188) +0x2038 eye, +0x2044 target, +0x2050 up. In normal mode
  (+0x205C == 0) `FUN_02039c84` copies them each render from +0x2060 / +0x206C / +0x2078, so the pass
  interpolates that source; field of view (`F_02039220`, *0x027E0098 +8) separately.
- Open: NNS animation frame fields and what advances them (draw's `steps` argument?).
