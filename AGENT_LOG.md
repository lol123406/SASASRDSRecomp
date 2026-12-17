# AGENT_LOG: current state (keep short; move stale items to AGENT_LOG_ADDENDUM.md)

## Snapshot (2026-12-17)
- Phase: **2 (runtime bring-up).** Recompiler done (`recomp/recomp.py` → `gen/`, 8,496 functions, difftest passes 44,640 instructions). Boots, renders and plays up to the tutorial race on host and all 4 devices. **Latest stage (2026-12-17, 3rd session): single-screen 16:9 title and menus (UI layout: per-polygon data rules, scenes from ROM file reads), on all 4 devices at 60 fps.** Before that: native dual-screen 3D, ds2d fast paths, Tegra sync fixes.
- Read first: `docs/RESEARCH.md` (ROM, devices, architecture, **dsd status §3a**), then `docs/ANDROID_PLATFORM_NOTES.md` (measured Android/GPU facts from the sibling ports MC3PSPPort / Sa2Recomp / MCLA360Port).
- ROM: `Game/Sonic and Sega All Stars Racing.nds`, **CS3E (USA)**, NitroSDK 5.3. ARM9 uncompressed, no overlays. 8,204 Thumb + 265 ARM functions in main, 27 in ITCM. Empty C++ `.exceptix`.
- **ARM code lives inside `.rodata` (≈0x020ED000–0x020FA000): the Mobiclip video decoder** (3 entry calls from the intro glue at 0x0205F424–0x02060C58). dsd treats it as data. Now recompiled through `recomp/code_regions.txt` (see below).
- **Online is stripped** from the port, at least initially (user decision 2026-12-17). The DWC/GameSpy code (~0x0209B000–0x020C0000) gets stubbed.
- **`docs/ENGINE_MAP.md`**: code layout, the frame tick `func_02016788` (**fixed 60 Hz logic step**, 2 steps/frame when behind → the update/render split exists, so 120 fps = interpolated rendering), the three ways 3D commands reach the GX FIFO (→ one runtime command-stream decoder), and SDK clusters.
- **Official Android APK analysed → `docs/ANDROID_APK_NOTES.md`.** It is Sumo's port of the DS codebase: same tracks, fx32 logic, same SSRT params and iSAL audio, new renderer. `libssasrsa.so` exports **8,363 named C++ symbols** (naming reference for the DS `ST*` game layer). SSRT tuning format plus hash cracked (lookup2, seed 0x04C11DB7): `scripts/analysis/ssrt_dump.py`. The APK has a **16:9 H.264 copy of the intro** (480×270, `res/raw/intro_full.m4v`), so playing it via MediaCodec avoids Mobiclip. **DS rumble layer found** via the Android presets: `F_02037304` = Vibrate(4 ints), presets at `F_02037364/78/88/98` (Long/Big/Medium/Small). Plan: native override of `F_02037304` → Android Vibrator, bypassing the Rumble Pak/CTRDG code (user-endorsed). `CalcTiltSteer` = Sumo's analog steering reference.
- `.rel` = UI resource containers (data, **not** code). `.dss` = SDAT archives. Intro = Mobiclip `.mods`.

## Environment facts
- The tools live in `toolchains/` (AGENTS.md says `tools/`). NDK r25c (armeabi-v7a/API19) + r27d (arm64), SDK platform 35, build-tools 35, JDK17 + JDK21, ninja, adb, zig 0.17.1, MSVC Build Tools on the host.
- **dsd: use `toolchains/dsd/dsd-pr81.exe`** (built from ds-decomp PR #81, source in `toolchains/src/ds-decomp`). `dsd.exe` = the v0.12.1 release, which fails on this ROM.
  - Regenerate: `rom extract --rom <nds> --output-path extract`, then `init --allow-unknown-function-calls --rom-config extract/config.yaml --output-path config --build-path build`.
- Portable Rust: `toolchains/rust/{rustup,cargo}`. Set `RUSTUP_HOME`/`CARGO_HOME` to those; nothing is on the system PATH.
- Ghidra 11.2.1 + dsd-ghidra v0.7.0: launch only through `scripts\ghidra.bat` / `scripts\ghidra_headless.bat` (they put JDK21 on PATH). Project in `ghidra/` (git-ignored). When calling from Bash, quote via PowerShell `& cmd /c '...'`; Git Bash → cmd quoting breaks on the ROM path's spaces.
- `.venv` (Py 3.13): pillow, capstone, unicorn 2.1.4. `scripts/research/`: `dis_at.py`, `code_density.py`, `xref_region.py`, `nds_info.py`.
- adb serials: shield=051341380375210595F2, thor=a2daa9ff, odin=2cace07c, rgslide=RGSLD005312080 (Mali).
- git: local config user `lol123406` / `6173559+lol123406@users.noreply.github.com`, branch `main`.
- `observations.txt`: user wishlist; re-check it each session. It includes rumble, 16:9, better/analog controls, Thor bottom-screen support, and **importing Mario Kart DS / other kart racer tracks** (→ keep the track/asset loading path data-driven and moddable).

## In-progress / partial work
- **Android app layer (2026-12-17) runs on all 4 devices** (boot → logos → movie → title → menus → race). `platform/android/android_main.c`: NativeActivity, no Java/Gradle. Build: `.venv\Scripts\python.exe -I scripts\build_android.py [--abi arm64-v8a|armeabi-v7a] [--debug] [--install shield,thor,odin,rgslide] [--clean]` → `build/android/sasr.apk` (aapt2 + zipalign + apksigner, debug keystore in build/android; unstripped .so under `build/android/symbols/<abi>/`). r25c builds v7a/API19, r27d builds arm64/API21.
  - ROM: `adb push <nds> /sdcard/Android/data/com.sasr.recomp/files/sasr.nds` (Git Bash: `MSYS_NO_PATHCONV=1`). **`input.txt` in the same dir = frame-timed input script** (`sasr/inscript.h`, same syntax as host `-input`; delete it for normal play). `scripts/race_input.txt` = the tutorial-race script (holds gas to ~16000).
  - Threads: glue thread = EGL + input + GL; game pthread blocks at each VBlank only while `sasr_glr_frame` reads guest state (compose + next 3D), then runs on while the glue thread does `sasr_glr_present` (window blit) + `eglSwapBuffers`; paces to 59.8261 Hz. Immersive mode: `ANativeActivity_onCreate` wraps the glue's (compiled as `sasr_glue_onCreate`) and sets system-UI flags through JNI on the UI thread, again on each focus gain.
  - logcat tag `sasr` prints every 600 frames: emulation / handoff+pacing / "GL issue while stopped" (the part the game waits for) / present+swap ms, plus renderer lines "GL work per frame" (texture decodes, hash-verified unchanged textures, polys, draws, 2D uploads) and "GL ms per frame" (section CPU times). Properties: `debug.sasr.scale` (3D multiplier; default surface_h/192), `debug.sasr.log`, `debug.sasr.exp` (renderer experiments: bit0 glFinish per section, bit1 skip 3D draws, bit2 skip split composites).
- **16:9 single-screen layouts (2026-12-17), spec + status in `docs/UI_16x9.md`** (from the user's templates `docs/crudetemplate*.png`). `platform/gl/gl_renderer.c` chooses a layout per frame (`g_sasr_layout` params):
  - `race` (engine A shows 3D directly): 3D widened to the output aspect at the source (gx.c `g_sasr_gx_wide` narrows perspective projection loads; `SasrGxFrame.xscale`), HUD OBJ groups anchored left/centre/right (ds2d `group_objs`, split layers `front[3]` + `fx`), minimap = engine B with BG0|BG1 hidden + transparent backdrop as a bottom-left overlay. Works on all 4 devices. Grand Prix HUD checked on host (Chao Cup round 1): POS/LAP top right, TIME/BEST left above the minimap, countdown centred.
  - `movie` (intro): top screen alone, cropped to the 16:9 band. Detected via overrides on the Mobiclip decoder entries (`hle/movie.c`, `g_sasr_movie_calls`).
  - `ui` (title + menus, 2026-12-17): each 3D target keeps a snapshot of the list it was built from (vertices + per-polygon record: DS-pixel bbox, w, textured); both screens' lists are re-drawn straight into the output (present FBOs have depth) with a transform per polygon from **data rules** (`platform/gl/ui_layout.c`, syntax in `ui_layout.h`). Scene = last UI file the game read (`runtime/src/romfs.c` maps card reads to NitroFS paths → `g_sasr_romfs_on_read`; `Assets/title.dat` → title, other `Assets/*.dat` → menu, `/Tracks/*` + `TutorialHud*` → none). Title: top screen only, sky stretched, "PRESS A" moved under the logo. Menus: template gradient, backgrounds (w 4096) hidden, screens side by side, prompt strip (y >= 150) to the corners at 1.35x, untextured full-screen quads fill the output. Vertices snapped to the DS pixel grid (truncated) in this pass. Touch: `sasr_glr_touch` (both platforms). In UI layout the target draw is skipped (Shield: GPU-bound otherwise, 10+ ms). Falls back to `dual` when a list is missing or 2D layers sit next to the 3D ("shown dual" log). Details: docs/UI_16x9.md.
  - `dual` (everything else, e.g. the logos): both screens side by side, bottom left.
- **arm64 divergence fixed: `-fno-strict-aliasing` everywhere (CMake).** With TBAA, clang -O3 on aarch64 made the game diverge from the host by frame 60 (black title/menus, white race). Found with the determinism tools below; now host = Shield = Odin byte-identical.
- **Debug tools** (keep using them for device-only bugs):
  - Host `-fixedrtc -hash N` / Android `debug.sasr.fixedrtc=1`, `debug.sasr.hash=N`: per-region state hashes every N frames (`debugstate.c`); the same script gives identical logs on host and device → diff them.
  - `-statedump F` / `debug.sasr.statedump=F`: raw main RAM + VRAM at frame F (host `build/state_host.bin`, device `<files>/state.bin`).
  - `-divlog N` / `debug.sasr.divlog=N`: log divider operations. `debug.sasr.probe=1`: GL composite/3D pixel probe in split frames.
  - Host `-regsrange A:B` logs display registers (DISPCNT, CAPCNT, POWCNT, VRAMCNT, BGCNT, BLD) every frame in [A,B]; `-dumppolys N` logs the first N polygons of the list at each dump (implies `-dump3d`). `scripts/glsheet.py <out.png> <dir> [cols] [tile_w]` = contact sheet of `*_gl.bmp` composites.
  - **Always compare runs with `-fixedrtc`** (and `debug.sasr.fixedrtc=1`): the RTC seeds game randomness (e.g. Sonic's idle pose in the race). **State hashes include VRAM**: GPU-owned capture banks are not written in GL mode, so compare host `-glhidden` with devices, not the software host path.
  - Write watch: CMake `-DSASR_TRACE=ON -DSASR_WATCH=0xADDR` (host: separate build dir; Android: `build_android.py --variant watch --define SASR_TRACE=ON --define SASR_WATCH=0x...`) logs writes to one guest word with the last function entries.
  - Measurements: see "Device performance" below.
- **Video bring-up (2026-12-17): everything up to and including racing renders and plays** in headless dumps (logos, movie, title, license creation, portrait, tutorial race with 3D/HUD/minimap, driving works). Drive it with `build\host\sasr_host.exe <rom> -frames N -dump F1,F2 | -dumpevery N [-dumpdir D] -input F:KEY[:DUR],... [-regs]` (KEY = A B SELECT START RIGHT LEFT UP DOWN R L X Y or `Tx.y` touch). Then `.venv\Scripts\python.exe scripts\sheet.py <out.png> [dir] [cols] [scale]` makes a labelled contact sheet you can view. Timeline (no input): logos ~100-1000, movie ~1100-6750, title from ~7000 ("PRESS THE A BUTTON"). **Script to the tutorial race (fresh save):** `-input 7200:A,7400:A,7700:DOWN,7720:DOWN,7740:DOWN,7760:DOWN,7780:RIGHT,7800:RIGHT,7830:A,8100:A,8400:A,9700:A,9900:A,10000:A:1000,10300:LEFT:40` (title, new license, name DONE, portrait, tutorial YES, confirm hints, hold gas). The race is visible from ~9000. `-dump3d` also writes the raw 3D buffer (`_3d.bmp`, magenta = empty) and logs polygon/pixel stats plus the polygon that wrote a probe pixel. Every 60 frames the log prints 3D list stats (submitted/clipped/culled).
- **GPU renderer (2026-12-17) works**: `platform/gl/` (GLES2 feature level, own function loader `sasr_gl.h`, GLSL ES 1.00 + desktop 1.20 preamble) draws the polygon list at 256*scale x 192*scale (default 3) and composites the 2D. Host: `-window` (live, throttled to 59.83 Hz; keys X=A Z=B S=X A=Y Q=L W=R Enter=Start Backspace=Select, arrows, mouse on bottom screen = touch, Tab = fast, Esc = quit) or `-glhidden` (offscreen; dumps also write `frame_N_gl.bmp`, the 1280x720 GPU composite). Preview layout: top screen 4:3 left, bottom screen in a right column.
  - Texture cache: keyed by TEXIMAGE_PARAM (minus wrap bits) and PLTT_BASE. A VRAM page write generation change (`sasr_vram_tex_gen` / `_texpal_gen`) is only a hint: `sasr_tex_hash` (texture.c, raw image + palette bytes) decides whether to decode/upload. The menus rewrite ~18 unchanged textures every frame; decodes are now ~0.
  - Split frames (`g_sasr_video_gpu3d`), per engine (`sasr_video_split(e, ...)`): the engine outputs back / fx / anchored front RGBA layers around a **GPU layer** whose pixels carry the V3D flag. Sources (`vsrc`): live 3D (engine A BG0, normal display), or a GPU-owned VRAM bank (engine A VRAM display = whole screen, a direct-colour bitmap BG, or bitmap OBJs that map 1:1 onto the bank). Alpha rule `valpha`: 3D / binary (captured bitmap) / opaque.
  - **W-buffered lists** (SWAP_BUFFERS bit 1; the menus use it): clip z = w − 2·wmin, so depth is monotonic in w (z/w ordering was wrong: menu text vanished behind backgrounds). Tegra rasterizes W≠1 depth at ~fp16 (platform notes): watch for z-fighting there.
  - Resource rings (Tegra stalls otherwise; docs/ANDROID_PLATFORM_NOTES.md): 3 VBOs for 3D vertices, client arrays for quads, 3-deep rings for every streamed 2D texture and for the present target; 3D targets each have their own depth buffer; toon table uploaded only on change. Split shader takes all texture coordinates from the vertex shader (no dependent reads).
  - GPU gaps: fog, edge marking, shadow polygons (mode 3), wireframe, polygon-ID translucency rules, 3D alpha blend formula (uses SRC_ALPHA/ONE_MINUS for alpha too).
- Video architecture:
  - `video/ds2d.c`: both 2D engines, rendered per scanline from `sched.c`. Also display capture and VRAM display mode. It is the reference path; the native path will composite layers on the GPU. Fast paths (bit-exact, verified with fixed-RTC dumps): per-line layer order + window mask in `compose_line`, one VRAM lookup per tile row in text BGs (`sasr_vram_ptr_fast`, exported page table `g_sasr_vram_page`), layers hidden by the layout are not rendered. Host: 2D cost in the race 3.3 → 1.5 ms/frame.
  - `gx.c`: the geometry engine. It produces the backend-neutral **clip-space polygon list** in `sasr/gx.h` (resolution independent: the GPU renderer consumes the same list). SWAP_BUFFERS closes the frame immediately (triple-buffered), because the stream never stalls.
  - `video/raster3d.c`: software reference rasterizer at 256x192, **lazy**: a swapped-in list is rasterized at the first `g_sasr_line3d` request (registers latched at swap). ds2d only requests lines where 3D is shown or captured at DS resolution, so in GL mode it normally never runs. Missing: fog, edge marking, AA, shadow polygons, rear-plane bitmap.
- **Dual-screen 3D (logos/title/menus) is native (2026-12-17).** Measured with `-regsrange`: even frames engine A is on top, shows bank D in VRAM display mode and captures 3D into D (CAPCNT 0x01330010 + enable); engine B (bottom) shows bank C as a mode-5 direct-colour BG2. Odd frames swap: A on the bottom with bank C; engine B shows bank D (mapped as sub-OBJ VRAM) **through a grid of 64x64 bitmap OBJs** (DISPCNT B 0x00011025).
  - ds2d: a full-size capture of 3D alone (source A = 3D, no blending) is taken on the GPU, and the bank becomes GPU-owned (`gpu_bank_claim`; page write generations end the ownership if anything else writes it). `sasr_video_gpu_capture()` reports the bank. gl_renderer keeps a pool of 4 3D targets; `s_bank_t3d[bank]` = the target with that frame's 3D. Displays of the bank sample it.
  - Each screen still changes every other frame (game logic). The GPU path shows a capture one frame earlier than the DS (same cadence). A one-frame "GPU layer source changes mid-frame" warning at the logos→movie switch (~frame 1100) is harmless. `video: capture reads a GPU-owned bank` would mean a capture/blend effect needs the bank's pixels (not seen yet).
- Save memory (`g_sasr_save`, 64 KB EEPROM) is served to CARD requests but not loaded or persisted by the host. The NVRAM firmware image (`arm7hle.c`, DWC writes its user data at 0x3FA00) is memory-only too.
- Runtime (`runtime/src/`):
  - `cpu.c`: banking, CP15, `sasr_call`, BIOS-style IRQ frame, poll profiler.
  - `sched.c`: events (video, timers, `EV_SND_ALARM`).
  - `io.c`: timers, div/sqrt, DMA, IPC.
  - `mem.c`, `card.c`, `swi.c`, `boot.c`, `log.c`.
  - `coro.c`: Win32 fibers (host) / hand-written register swap for armv7 + aarch64 on mmap'd stacks with a guard page (Android). Other ABIs `#error`.
  - `threads.c`: guest threads = coroutines; resume tokens 0xFFFE0000+16k (save) / +8 (IRQ).
  - `hle/nitro_os.c`: OS_Save/LoadContext.
- **ARM7 HLE (`arm7hle.c`, NitroSDK PXI; word = tag | err<<5 | data<<6):**
  - Sync handshake; callback-ready mask 0x027FFF8C.
  - RTC (tag 5).
  - CARD backup (tag 11): CARDiCommandArg at +0 result, +4 type, +8 id, +0C src, +10 dst, +14 len; reply `tag|0x20|req<<6`.
  - TOUCHPANEL (tag 6): sample at 0x027FFFAA; auto mode notifies cmd 0x10 each vblank. EXTKEYIN copy at 0x027FFFA8.
  - SOUND (tag 7): command lists; finishCommandTag++ at shared work 0x02129400. **Alarms:** SETUP_ALARM 18 plus START/STOP_TIMER 12/13 alarm mask; ticks = 64 bus cycles; each period the ARM7 sends `alarmNo | id<<8` → SNDi_CallAlarmHandler 0x020D97B8. The movie player's audio clock depends on these.
- **Recompiler conventions** (`cfg.py` / `emit.py` / `cpu.h`):
  - `Cpu.ret` = C-level return target. Calls set it to lr; tail jumps pass the caller's. Exception return via `sasr_exception_return`; `ldm/stm ^` use the user bank.
  - Call sites of `setjmp`-flagged overrides get a CRT `setjmp` (**not** `__builtin_setjmp`, which mis-restores the frame pointer on Win64).
  - Cross-function branch targets become secondary entries.
  - Thumb `bl` into the function's own interior = mwcc far branch → `lr=ret; goto` ("local calls"); its return addresses are local dispatch targets.
  - Jump-table bound = the cmp whose flags the dispatch branch actually consumes.
- **Code regions (`recomp/code_regions.txt`):** hand-written ARM that dsd sees as data (Mobiclip, 0x020ED000–0x021028B4).
  - Seeds plus bl/branch discovery → `code_<addr>` functions. Each spans the whole region (`FuncCode.lo` = region start, so tables may point below the entry, and the emitter then starts with `goto L_entry`).
  - Patterns handled:
    - ARM ADR code labels (`add/sub rX, pc, #k`, also long `+ add rX, rX, #k2`);
    - relative offset tables (`adr rB; ldr rX, [rB, rI(, lsl #2)]; add pc, rX, rB`, or the split form `add rT, rB, rX; ... mov pc, rT`). These are read while entries point at code; 0 = unused slot.
  - 19 harmless "undecodable" reports remain: table walks that hit data words; they fault only if reached.

- Difftest: `.venv\Scripts\python.exe -I tests\difftest\difftest.py [--rounds 8] [--no-build]`. It builds `build/difftest/dt.dll`. The harness forces aligned EAs because Unicorn's unaligned semantics ≠ ARM946E-S.
- Ghidra project **`ghidra/SASASR.gpr`** holds `CS3E.nds` (a space-free ROM copy in `ghidra/`). It was imported with the dsd-ghidra loader (ARM9) and auto-analysed (209 s). dsd symbols are **not synced yet**: run `SyncDsd` from the GUI.
  - The loader pops a **GUI dialog asking ARM7 or ARM9 even in headless mode**. Pick ARM9.
  - One decompiler warning: pcode error at 0x0206B8B4 in `func_0206b4c0` (the emitter also reports a dead end there: the code falls off at 0x0206B8B4).

## Device performance (2026-12-17; ms per frame: game-thread emulation + GL while the game waits; present+swap overlaps emulation)
Menus with the UI layout (main menu, 167 polygons / 63 draws per frame): Shield 9.0–9.3 + 1.0–1.2, Thor 1.34 + 0.40, Odin 1.0 + 0.13, RG Slide 3.25 + 0.48. The table's menu column is the older dual layout.
| Device | Logos | Menus (dual-screen 3D) | Tutorial race |
|---|---|---|---|
| Thor (Adreno 740, 1080p, 3D 1280x960) | 1.3 + 0.35 | 1.35 + 0.45 | 2.4 + 0.5 |
| Odin 3 (Adreno 830) | 1.0 + 0.1 | 1.0 + 0.13 | 2.3 + 0.12 |
| RG Slide (Mali-G57) | 5.2 + 0.6 | 4.2 + 0.8 | 5.2 + 1.1 |
| **Shield (Tegra 4, 720p, 3D 768x576; wide race 1024x576)** | 9.1 + 1.3 | **8.2–8.7 + 1.4–1.9** (was 26 + 10) | **12.4 + 1.2** (was 17 + 2.3) → 60 fps |
Shield remaining: race emulation 12.4 ms. Host timing puts roughly half of the game thread in ds2d (compose ~0.43 ms/engine, finish ~0.15 on host). Shield present+swap still reaches ~11 ms in dual layouts (GPU busy or vsync phase), but it now overlaps emulation.

## Next up
1. Quick checks still open: shadow polygons (the karts' drop shadows: mode 3 is skipped), fog, edge marking. Also the main menu and Grand Prix flow beyond the tutorial (`-input` further). Face culling convention (front = CCW in NDC, y up) verified in-race.
2. **UI layout follow-ups:** walk the menus not seen yet (Multiplayer, WFC, Shopping, Options, Records, Credits, Missions, race results) and add rules where the generic ones fall short; user review of the title/menu look on device; load a rule file override from the files dir (`ui_layout_load`) for mods/tuning; the item slot HUD position in a race with items.
3. **Android follow-ups:** save persistence to the external files dir, controller remap/UI, audio.
4. Intro on device: play the APK's 16:9 `res/raw/intro_full.m4v` via MediaCodec. The recompiled Mobiclip path stays as the host/fallback.
5. Native sound: SSEQ/SBNK/SWAR sequencer + mixer from the SND command stream (OpenSL ES on 4.4, AAudio on 13+).
6. Save persistence (`g_sasr_save` + the NVRAM image), host and Android.
7. Performance (Shield race headroom, Thor 120 Hz): 2D on the GPU (ds2d layers as GPU passes) or more CPU fast paths (`compose_line`, `finish_line`, render_affine via tile pointers); then emitter flag liveness / register locals in `emit.py`. 120 fps = interpolated rendering on top of the fixed 60 Hz logic tick (docs/ENGINE_MAP.md).
8. (optional) DS↔.so function matching via shared strings; dsd-ghidra `SyncDsd` (user, GUI).
