# AGENT_LOG_ADDENDUM — archived / superseded log entries


## Archived 2026-12-17: superseded bring-up notes and initial plan
## In-progress / partial work
- **Host bring-up runs** (`scripts\build_host.bat`, or `build_host_trace.bat` for the `SASR_TRACE` function-entry ring buffer; `build\host*\sasr_host.exe <rom> [-v] [-frames N]`). Every 60 frames it prints the poll-site profile, i.e. where guest time is spent.
- State 2026-12-17: boots crt0 → OS_Init → PXI handshake → RTC → threads → first GX commands plus 1 swap. It then waits after a **PXI FS (tag 11) request with the err bit** (data 0). Next: find out what the ARM9 FS code expects from the ARM7 (likely "is ARM7 FS ready / CARD lock"). Poll profile top: 0x020D845C.
- Runtime layout: `runtime/src/`:
  - `cpu.c`: banking, CP15, `sasr_call`, BIOS-style IRQ frame.
  - `sched.c`: video timing events.
  - `io.c`: timers, div/sqrt, DMA, IPC.
  - `mem.c`: VRAM bank page table.
  - `card.c`: B7 reads from the ROM.
  - `swi.c`, `boot.c`, `log.c`.
  - `coro.c`: Win32 fibers. **No Android backend yet: `#error`**.
  - `threads.c`: guest threads = coroutines; resume tokens 0xFFFE0000+16k (save) / +8 (IRQ).
  - `arm7hle.c`: PXI sync handshake, callback-ready mask at 0x027FFF8C, RTC.
  - `gx.c`: stub that only unpacks and counts.
  - `hle/nitro_os.c`: OS_SaveContext/LoadContext overrides.
- Recompiler conventions added this session (all in `emit.py` / `cpu.h`):
  - `Cpu.ret` = C-level return target. Calls set it to lr; tail jumps pass the caller's. This is needed because OS_IrqHandler sets lr=ThreadSwitch and then jumps to the handler.
  - `subs pc`/`ldm^` = exception return via `sasr_exception_return`.
  - `ldm/stm ^` use the user bank (`sasr_ureg`).
  - Call sites of `setjmp`-flagged overrides get a CRT `setjmp`. **Not `__builtin_setjmp`**: on Win64 it mis-restores the frame pointer.
  - `RT_POLL(c, pc)` is a countdown budget that also samples the pc.
  - Cross-function branch targets become secondary entries (soft-float dadd/dsub jump into each other).
- The difftest still passes 44,553/44,553 after these changes.


## Next up
1. Host runtime (`runtime/src/`, C, platform-neutral), Windows build first (CMake + zig/clang):
   - memory map plus slow-path I/O register file;
   - `sasr_call` via binary search of `g_sasr_functable`;
   - CPSR/mode banking, CP15 (TCM setup, cache ops = no-ops), SWI HLE (div/sqrt/CpuSet/LZ77...).
   - Boot: copy arm9 image, run autoload (ITCM/DTCM), call F_02000800.
   - Goal: run until the first unhandled I/O and log it.
2. Name the SDK clusters (OS/IRQ/VBlank wait, SwapBuffers, DMA, VRAM, CARD, PXI, FS, SND) → `overrides.txt` HLE list. Threads → coroutines.
3. (user, GUI) Run dsd-ghidra `SyncDsd` against `config/arm9/config.yaml`.
4. GX command-stream decoder, then the GLES2/Vulkan renderer (`platform/android/`).
5. (optional, high value) DS↔.so function matching via the 267 shared strings → name the game-layer functions (plan in `docs/ANDROID_APK_NOTES.md`). Also import `extract/apk/lib/armeabi/libssasrsa.so` into Ghidra as a named reference.
6. Still open: bottom-screen content in race; the 3D renderer's dispatch tables (Sumo .stdl vs NNS G3D).


## Archived 2026-12-17 (2nd session): device timings before native dual-screen 3D / ds2d fast paths / Tegra sync fixes
### Device performance (2026-12-17, ms per frame; emulation = game thread incl. software 2D/3D, GL = glue-thread issue)
| Device | Logos | Movie | Menus (dual-screen 3D) | Tutorial race |
|---|---|---|---|---|
| Thor (Adreno 740, 1080p, 3D 1280x960) | 2.5 + 0.9 | 2.8 + 0.4 | 2.6 + 2.2 | 3.7 + 0.75 |
| Odin 3 (Adreno 830) | 2.4 | 2.4-2.8 | – | – |
| RG Slide (Mali-G57) | 5.3 | 5.5 | – | – |
| **Shield (Tegra 4, 720p, 3D 768x576; wide race 1024x576)** | 16 + 3.5 (after the layout rewrite) | 13 + 0.6 | **26 + 10** | **17 + 2.3 (≈52 fps)**; earlier 16.1 later in the race; -fno-strict-aliasing cost not measured separately |
Shield: the race needs ~20% more; menus/logos need the most work (software 3D + capture path for dual-screen 3D, and heavy GL issue: per-frame texture re-decode suspected). Fixes in order: overlap GL with emulation, dual-screen 3D → GPU (item 3), emitter flag liveness (item 7).



## Playtest fixes 2026-12-17 (moved from AGENT_LOG Next up item 0; all confirmed on device by the user)
0. **User Odin 3 playtest bugs (2026-12-17, `observations.txt` "encountered bugs").** Items, map holes and boost HUD jump fixed (uncommitted until the user says so); the rest are first hypotheses:
   - **FIXED (host-verified, device test pending): race HUD (POS/LAP, item slot) jumped sideways while boosting.** The boost speed streaks are double-size semi-transparent affine OBJs; one touching POS/LAP merged into its group (x 121..254 > 128 px wide → centre anchor) for a frame. `group_objs` now only merges affine OBJs with affine OBJs. Repro: GP script + `,10990:R:120,10990:LEFT:120` (drift boost ~11110-11190). Debug tool: host `-oamlog F` logs engine A's visible OBJs with box, group and anchor (the grouping of the next rendered frame) and engine B's raw OAM at frame F. Race engine B: OBJs 0-39 = TIME/BEST strip (palettes 0-2), 40+ = racer icons; DISPCNT B mode 4, BG0 frame prio 0, BG2 affine track line prio 1, BG1 checkered prio 2.
   - **FIXED (host-verified, device test pending): holes in track geometry.** Cause: gx.c capped vertex RAM at 6144 *submitted* vertices per frame; the race submits ~2600 polys/frame, most clipped/culled, so ~1700-2600 vertices/frame were dropped (= whatever the game drew last: backgrounds, arch surroundings, far platforms). Now counted like the hardware in `emit_polygon`: only stored polygons, clipped polygons count their clipped vertices, strip polygons add 1 (tri) / 2 (quad) when the previous strip polygon was stored unclipped; a polygon that doesn't fit is dropped. RAM_COUNT (0x04000604, read by the game at 0x020392A0 before each swap) now reports that count. Host log line "3D: ..." has a `vtx-cap drops` column (0 in Treetops now). Busiest race lists went 1455 → ~1640 polys (wide view ~1680, under the 2048 polygon RAM cap; watch other tracks, as the 16:9 view lets more polygons survive clipping than on the DS). Shield race cost with the extra polygons not measured yet. Old note: the user described it as LOD/streaming (parts of the map stay unloaded until you drive up to them, and geometry "corrects itself" as you get closer) → look at the track's visibility/LOD selection (distance or portal-based chunk lists) against the widened 16:9 view; also check the game's own 4:3 frustum/chunk culling vs. the widened projection (`g_sasr_gx_wide`), DS polygon/vertex RAM overflow handling in gx.c, and the near-plane depth clamp.
   - **FIXED (host-verified, device test pending): item box "?" / lap-time popup drawn behind map geometry** (observations: Shibuya item boxes, Whale Lagoon lap timer behind the waterfall). Same cause: the DS decides opaque vs translucent **per pixel** (final alpha 31 = opaque pixel, depth always written; raster3d.c already did this), the GL path used the polygon class, so A3I5/A5I3 polygons with alpha 31 and no translucent-depth-update bit (the "?" = poly fmt 1 tex 64EF0; the lap digits = fmt 1, screen-space, submitted first in a manual-sort list) wrote no depth and later translucent map polygons painted over them. `render_3d` now gives such batches `ZW_OPAQUE_PIXELS`: `draw_batch` draws their fully opaque pixels with depth first (u_cfg.w = 0.996 min alpha), then the rest without. Also fixes the lap digits' outlines cutting into the previous digit. A/B: `-exp 32`. Shibuya single race repro: `build/course_input.txt` up to 9400 + `,9500:DOWN,9600:DOWN,9650:DOWN,9700:RIGHT,9750:RIGHT,9800:RIGHT,9900:A,10100:A,10300:A,10500:A,10700:A:30000` (item boxes ~10960-11020, lap popup ~12980-13020). Whale Lagoon can't be driven by holding gas (falls off).
   - **DONE (host-verified): TIME/BEST moved to the top centre** (see the `race` layout note above). Results panel no longer split + results bars' edge gap fixed (host-verified, installed on all 4 devices, device check pending).
   - Race end screen: 1px gap at top and left of the fake letterbox → rounding in the layout/bar quads.
   - **FIXED (host-verified, installed on all 4 devices, device check pending): DS dual layout flashes** after the movie, after A on the title, menu→race, race→results. See "Transitions" under the 16:9 layouts. Not yet walked: Grand Prix between-race screens, Multiplayer/WFC/Options/Records/Missions; grep `layout: .* -> dual` in their logs.
   - **FIXED (host-verified, device test pending): items couldn't be used / fired only after a hit.** Cause: `arm7hle.c` `tp_store_sample` wrote pen-up as validity 0 → the game's pad manager (0x020371B4) stored touch (0,0) every frame → the item fire input (pad button OR touch x,y >= 0, human controller 0x0201AFF0) was held forever, and press-to-fire items need a 0→1 edge (racer+0x870 now / +0x87D previous; a hit resets the controls). Pen-up now = validity INVALID_XY (3<<25). Item button = **L** (or a tap on the touch screen). Map of the item code: racer SetControls 0x02027294 (6th bool = fire → +0x870), UpdateItems 0x0202999C (inlined CanFireWeapon at 0x02029C04, FireOnButtonDown 0x020189CC), SetItem 0x020296B0 (item at racer+0x938), projectile pool spawn 0x0201F328, pad manager object = *0x02114758 (per-button hold counters, touch x/y at +0x3C/+0x40, -1 = none). GP race script: `build/course_input.txt` + `,9900:A,10100:A,10300:A,10500:A,10700:A:1300` (Treetops, first item ~11300, roulette settles ~11400).
   - Racer drop shadow clips through geometry → shadow decal depth (mode 3 shadow polygons are skipped; also depth precision).
   - Boot splash letterbox bezel should match the splash colours.


## Moved from AGENT_LOG.md 2026-12-27 (multiplayer bullet, superseded by docs/LOCAL_MULTIPLAYER.md)

- **Multiplayer: crash only when leaving a lobby** (user, 2026-12-18; entering the menu is fine). **LOW PRIORITY (user 2026-12-18): bugfixes and QoL first.** User wants the whole Multiplayer menu refactored for local multiplayer across Android devices (observations.txt wishlist: 4 devices in proximity), so the crash gets fixed as part of that, not patched alone. Known so far (ROM strings): FE scripts FE_NetworkJoin / FE_NetworkLobby / FE_NetworkLobby_Server / FE_NetworkSingleCardLobby (download play) / FE_WFC_JoinCreate / FE_WFC_LobbyServer, "CREATE WIRELESS RACE". Wireless (WM) lives in the non-recompiled ARM7 (docs/RESEARCH.md). Plan: RE the game's own network layer (session, lobby, per-frame race packets) and put a native transport under it (UDP on the LAN: discovery broadcast + session; Android Wi-Fi/NSD, no Google services needed on the Shield's Android 4.4), keeping the game's race sync logic; single-card/WFC entries become a host/join flow.
