# 120 Hz rendering by frame interpolation (plan, 2026-12-21; measured, not built)

Goal (AGENTS.md): 120 fps on the Ayn Thor and Odin 3. The game logic is a fixed 60 Hz step and stays
one; the port shows an extra rendered frame between two logic steps. Today every logic step is rendered
and presented once (Android pacing = DS rate 59.83 Hz, swap interval 1).

## Why game-side, not in the GL renderer
`runtime/src/gx.c` runs the DS geometry engine on the CPU: the renderer only gets clipped clip-space
polygons. Two frames' lists differ in polygon counts and order (clipping, culling, LOD), so they cannot be
matched and blended. Instead the game's own render pass runs a second time with interpolated inputs.

## The split already exists in the frame tick (`func_02016788`)
- Logic: `F_0203ACE8` (top, VBlank/timing), per step `F_02067990`, `F_02036FDC` (input), `F_0203C908`,
  `F_0203C918`, `F_0203B248`, `F_0200F69C`, `F_020316F4` (objects, HUD, voices).
- Render: `F_0205EB78`, `F_020430EC`, `F_02043120`, `F_02039290` (DISP3DCNT/GXSTAT), `F_0203C90C`,
  `F_0203B2A0`, `F_01FFF010(steps)` (scene render loop, see hle/fidelity.c), `F_0203C91C`.
- Every 3D model is a scene instance (one class, 0x88 bytes) drawn by vtable slot 2 (`FUN_020395e0`,
  hooked: `hle_inst_draw`), from the 4 bins of `FUN_01fff010`. Camera: NNS glb matrix 0x027E00F0.

## Design
1. HLE the frame tick: after the logic steps, when interpolation is on, run an **extra render pass**
   (the render functions above, steps = 0) before the real one:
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
  in the hint box. `F_0205EB78` (0.11 ms racing) is not classified yet (logic or render: decide
  before the extra pass may re-run it).

## Known limits / unknowns to measure
- Not interpolated: whatever the game draws outside scene instances (particles, skid marks, shadows,
  3D HUD bits) and anything the render pass advances itself; it shows at the current step's position.
- Cost: measured above (Thor ~1 ms per extra pass); Odin 3 not measured (faster SoC).
- Where the instance world matrix lives (slot 2 reads it: RE `FUN_020395e0`), where the camera is
  set (`FUN_02039c84` camera update: logic or render?), NNS animation frame fields.
- Where SWAP_BUFFERS is issued in the tick (`F_02039290`?) relative to the scene loop.
