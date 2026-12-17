# Research Baseline — Sonic & SEGA All-Stars Racing (DS) → Android static recompilation

Research date: 2026-12-17. Unless marked *(unverified)*, every fact here was measured from the ROM or read from the connected devices.
Scripts that reproduce the ROM facts are in `scripts/research/`. They run with `.\.venv\Scripts\python.exe -I <script> "Game\Sonic and Sega All Stars Racing.nds"`.

---

## 1. The ROM

| Field | Value |
|---|---|
| File | `Game/Sonic and Sega All Stars Racing.nds` (64 MiB, 0x3E9BE20 bytes used) |
| Header title / code | `SEGA RACING` / **CS3E** (USA), maker `8P` (SEGA), rev 0 |
| Unit code | 0 = plain NDS (not DSi-enhanced) |
| Developer / engine | Sumo Digital, in-house engine (`ST*` classes, "SumoTool" resources) |
| SDK | NitroSDK/TWL-SDK **5.3** (sdkver `0x05037533`), built with Metrowerks mwcc (inferred from SDK version) |
| Middleware tags | `Mobiclip SDK V1.0.1`, `DWC5.3 (TWLDWC_5_3_PATCH1)`, `WiFi3.3`, `UBIQUITOUS:CPS/SSL`, `NINTENDO:BACKUP`; NNS sound (`NNS_SndArc*`) |

### ARM9 (all game code)
- ROM offset 0x4000. Loaded at **0x02000000**, size 0x11B998, entry 0x02000800.
- **Uncompressed.** Module params sit at +0xB88 and give `compressed_end = 0`.
- **No overlays.** ARM9 and ARM7 overlay tables are both empty, so all game code lives in this one binary. That removes the overlay-ambiguity problem that other DS recomps had to solve.
- BSS: 0x02113A00–0x0212C6A0.
- Autoloads (copied by crt0 at boot):
  - **ITCM** dest 0x01FF8000, size **0x7F20** (~32 KB, nearly full), bss 0x80. Probably the hot code: Mobiclip decoder, math, render inner loops *(to confirm)*.
  - **DTCM** dest 0x027E0000, size 0x60, bss 0x140. The IRQ vector lives at DTCM+0x3FFC.
- **Mostly Thumb.** A heuristic call census finds ~5,800 distinct Thumb BL/BLX targets, 3,219 ARM `BLX imm` (calls into Thumb) and ~115 ARM BL targets. Expect roughly 6–9k functions.
- Entry (0x02000800) is the standard NitroSDK crt0: IME off, wait VBlank, set up IRQ and SVC stacks.

### ARM7
- ROM offset 0x11FA00, loaded at 0x02380000, size 0x23708. This is the stock Nintendo ARM7 component (sound driver, touch/RTC/SPI, wireless). It is **not recompiled**: its PXI-facing services are reimplemented natively, the same approach as Egg of Time.

### Filesystem: 6,003 files, ~62.5 MB
Full listing: `docs/rom_filelist.txt` (rom offset, size, path).

| Dir | Bytes | Notes |
|---|---|---|
| /Audio | 40.8 MB | `ssr.sdat` (3 MB, main SDAT: SSEQ/SBNK/SWAR); `wav/**/*.dss` (21 files, 30.8 MB), which are **SDAT archives** (magic `SDAT`) for per-character/credits music streams; 837 `.dsw` = raw **SWAV** voice clips |
| /Tracks | 8.5 MB | `Track.pkg`, `.stdl` (3D model), `.sttex`, `.stmap`, `.stanim2`, `SECTION.BIN` (`SCTS`) per track variant |
| /Movie | 4.1 MB | `DSintro.mods`, an **Actimagine Mobiclip** video (`MODSN3`) |
| /Characters | 3.7 MB | Per-racer `Player.pkg` + models/anims |
| /Resource/SumoToolResources | 2.9 MB | UI resources: `.rel` (`RELO` container: `INFO`/`PTEX` chunks plus pointer fixups; per-language `_EN/_FR/...` variants). **This is data, not code.** |
| /FrontEnd | 0.6 MB | `FrontEndScripts.sbn` (`smospkg2` container; front-end script bytecode for an embedded evaluator: "cannot evaluate %s%s") |
| /dwc | 0.9 MB | `utility.bin`, the Nintendo WFC utility (not needed) |
| others | | /BG, /Sprites, /Traps, /PowerUps, /Ghosts (`.gst` ghost replays, 2,056 B each), /Params, /Effects, /Common |

Other formats: Nitro 2D `NCGR/NCLR/NCER/NSCR/NANR` (115/82/82/87/27); `.ntft/.ntfp` texture/palette pairs (227); `.xml` game data (cars, tracks, missions, sfx, collision); `.pkg` packages (291); many unnamed files with LZ10/LZ11-style headers (`0x10`/`0x11`).
Asset paths are built at runtime from strings such as `Tracks/%s/Track.pkg`, `Characters/%s/Player.pkg` and `Audio/wav/chvo/%s/%s_%s_%i.dsw`. They are useful anchors for naming functions.

---

## 2. Target devices (queried over adb on 2026-12-17)

Measured Android/GPU knowledge carried over from the user's other ports (same devices) is in **`docs/ANDROID_PLATFORM_NOTES.md`**. Read it before platform or renderer work.

| Name (AGENTS.md) | adb product / serial | SoC / GPU | Android / API | ABI | Panel | RAM |
|---|---|---|---|---|---|---|
| **shield** | `thor` / 051341380375210595F2 (SHIELD Portable, device `roth`) | Tegra 4, quad A15 (NEON, vfpv4, idiv), **GLES 2.0 only** (driver 17.01214) | **4.4.2 / 19** | **armeabi-v7a only** | 1280×720 @60 | 1.9 GB |
| **thor** | `kalama` / a2daa9ff (AYN Thor) | Snapdragon 8 Gen 2, **Adreno 740**, GLES 3.2, Vulkan | 13 / 33 | arm64-v8a (+v7a) | 1080×1920 panel (landscape 1920×1080), 60/120 Hz; **2nd screen 1080×1240** | 16 GB |
| **odin** | `sun` / 2cace07c (AYN Odin 3) | Snapdragon 8 Elite, **Adreno 830**, GLES 3.2, Vulkan | 15 / 35 | **arm64-v8a only** | 1080×1920 (landscape 1920×1080), 60/120 Hz | 16 GB |
| (extra) RG Slide | `ums9620_2h10_native` / RGSLD005312080 | Unisoc T820, **Mali-G57**, GLES 3.2 | 13 / 33 | arm64-v8a (+v7a) | 1280×960 (4:3), 60/90/120 Hz | 8 GB |

The RG Slide is a free **Mali** test target and covers the AGENTS.md requirement to stay compatible with Mali.

Consequences:
- **Two ABIs and two NDKs.** armeabi-v7a with minSdk 19 needs **NDK r25c**, because r26+ dropped API < 21. arm64-v8a can use **r27d**. The code has to stay C11/C++17 portable and avoid any newer NDK-only features in the shared code.
- **The renderer baseline is GLES 2.0 on Tegra 4.** The Shield does expose useful extensions: `OES_depth_texture`, `OES_vertex_array_object`, `NV_texture_array`, `NV_shader_framebuffer_fetch`, `OES_texture_half_float`, `EXT_texture_rg`, `NV_draw_buffers`, `NV_framebuffer_blit`, `EXT_texture_compression_s3tc`, `OES_standard_derivatives`. Tegra 4 fragment shaders are **fp20 (no true highp)**: keep fragment math tolerant (depth and w-buffer comparison in the vertex stage or via the depth buffer, never via fragment highp).
- Adreno and Mali get a GLES 3.x path (or Vulkan later). One renderer core with two backends.
- Android 4.4 audio means **OpenSL ES**. AAudio (API 26+) is optional on the newer devices. Oboe would cover both but needs API 16+/NDK compatibility checks.
- The panels are natively portrait. Force the landscape sensor orientation and use immersive mode. On API 19, immersive sticky is available (added in 4.4).
- Thor's second screen is not a target (single-screen 16:9 per AGENTS.md). It could later hold an optional map/touch panel via the Presentation API.

---

## 3. Tools: what's here, what's missing

Present (`toolchains/`; AGENTS.md says `.\tools\`, but the folder is actually named **`toolchains`**):
- `android-sdk/android-ndk-r25c` (25.2.9519653) and `android-ndk-r27d` (27.3.13750724)
- `android-sdk/platforms/android-35`, `build-tools/35.0.0` (aapt2, d8, apksigner, zipalign)
- `java/jdk17.0.21.1-win_x64` (and i686)
- `ninja/ninja.exe`, `platform-tools` (adb, fastboot), `zig-x86_64-windows-0.17.1` (portable clang/cc for host-side tools/tests)
- On the host: CMake, Git, Python 3.11/3.13, Visual Studio Build Tools 2022/2026 (MSVC)
- **Created 2026-12-17:** `.venv` (Python 3.13) with Pillow 13.0 and capstone 5.0.7
- **Installed 2026-12-17** (archives kept in `toolchains/downloads/`):
  - `toolchains/dsd/dsd.exe`: ds-decomp **v0.12.1** release
  - `toolchains/ghidra_11.2.1_PUBLIC/`: Ghidra **11.2.1** (sha256 `ce4db511…c461c`) with **dsd-ghidra v0.7.0** in `Ghidra/Extensions/dsd-ghidra` (built for exactly 11.2.1)
  - `toolchains/java/jdk21.0.13.1-win_x64/`: Temurin 21.0.13.1+2 (sha256 matched Adoptium). Ghidra 11.2 needs JDK 21. `support/launch.properties` sets `JAVA_HOME_OVERRIDE` to it. The folder was renamed from `jdk-21.0.13.1+2` because the `+` broke Ghidra's batch launcher.
  - Launch Ghidra with `scripts\ghidra.bat` (GUI) or `scripts\ghidra_headless.bat <projdir> <name> ...`. These put JDK 21 on PATH for that process only (Ghidra's launcher needs `java` on PATH to bootstrap). Headless heap raised to 4G.
  - `toolchains/src/ds-decomp/`: source of upstream PR #81 (`7ucina:fix-thumb-ambiguous-branch` @ `e157f32`). **Not built yet** (see §3a).

### 3a. dsd init status on this ROM (2026-12-17)
- `dsd rom extract` works and writes `extract/` (git-ignored): `arm9/arm9.bin`, `itcm.bin` (0x7F20), `dtcm.bin` (0x60), `arm7/arm7.bin`, `files/`.
- `dsd init` **fails** on v0.12.1: `Local function call from 0x0204f346 in ARM9 main to 0x0206135c leads to no function`.
  - Cause: the upstream bug fixed by the unmerged **PR #81**. A 4-aligned Thumb function whose 2nd instruction is `b` (`f8b5 1ae0` = `push {r3-r7,lr}; b`) reads as an ARM AL-condition word, so dsd parses it as ARM, fails, and drops it.
  - The same failure hits candidates `0x020631c0` and `0x020661e0`. The two ARM-parse failures at `0x0209c9f4`/`0x020bfa44` (`Stc`) still need checking.
  - Fix path: build dsd from the PR #81 branch (needs a Rust toolchain; MSVC Build Tools are present). Alternative: wait for an upstream release.
- What the debug pass already shows (`dsd -d init ... --dry`):
  - **~8,449 functions** (8,376 in `.text` 0x02003000–0x020EA6C8, 65 in `.init`/ctors 0x020EA700–0x020EC248, 8 in crt0)
  - two inline jump tables (0x020E8D1C, 0x020E9170)
  - `__FindExceptionTable` at 0x020EA674 with an **empty** `.exceptix` (0x020EA700..0x020EA700), so there is no C++ exception unwinding to support
  - **6 calls into the middle of functions** (e.g. 0x020198EA → 0x0201A3EC). The recompiler needs secondary entry points, as Egg of Time does.

Missing / to acquire:
| Need | Recommended tool | Why |
|---|---|---|
| Function discovery, symbols, jump tables, delinking | **ds-decomp (`dsd`)**, MIT, Rust, prebuilt releases on GitHub. *Installed; needs a PR #81 build for this ROM (§3a)* | Writes `symbols.txt`/`relocs.txt` with ARM/Thumb function bounds, constant pools and jump tables. It is the source of truth that Egg of Time feeds into its recompiler. `dsd sig` can name SDK functions by signature. |
| Interactive RE | **Ghidra** + **dsd-ghidra** (or NTRGhidra). *Installed (11.2.1 + v0.7.0)* | Naming the engine (ST*), renderer and GX usage, and finding SDK functions that signatures miss |
| Reference DS behaviour | **GBATEK** (docs), **melonDS** source (GPL; use as reference only, do not copy) | GX/G3 command semantics, 2D engine, SDAT sequencer |
| Asset viewing | Tinke / NitroPaint *(optional)* | Checking NCGR/NSCR, SDAT and texture decoding |
| Mobiclip | FFmpeg has a `mobiclip` decoder and a `mods` demuxer *(unverified version details)*; alternatively run the game's own recompiled ITCM decoder | Intro movie |
| Android build glue | Gradle is optional. The APK can be built with CMake + aapt2 + d8 + apksigner, all present | Keeps the build reproducible offline |
| Rust toolchain | only if building dsd from source | Prebuilt dsd avoids this |

---

## 4. Prior art

- **Egg of Time** (power-pudu/egg-of-time, MIT) is a static recompilation of *Chrono Trigger DS*: dsd output, then a Python + Capstone recompiler, then C (one C function per guest function, `CPU*` register struct, gotos, switch for jump tables, `rt_call` for indirect calls), then clang. The C11 runtime HLEs ARM7 via PXI, the SND driver, FS and BIOS SWIs. Game threads are coroutines (minicoro) replacing `OS_SaveContext/LoadContext`. Its pitfalls apply directly here:
  - The **Mobiclip decoder in ITCM** returns via `mov pc, r6`; it needed special unwind handling.
  - Tiny C compilers blow the stack on that decoder. Clang is fine.
  - **Calling Java from a coroutine stack aborts on Android.** Keep JNI on real threads.
  - The game runs at 59.83 Hz, so 60 Hz displays stutter every ~5.8 s unless frame pacing is decoupled.
  - Its **3D is minimal** (textures not drawn, no lighting/fog/toon). This game is a 3D racer, so the GX layer is where this project carries the most new work.
- N64Recomp, XenonRecomp and the GBA recomps (MinishCapRecomp, kh-recomp) show the same pattern: a lifted C core plus a hand-written native platform layer.

---

## 5. Recommended architecture

```
ROM ──dsd──► symbols/relocs ──recomp (Python+capstone)──► gen/*.c  (ARMv5TE ARM+Thumb → C)
                                                            │
             overrides.toml (function → native impl)  ──────┤
                                                            ▼
  ┌────────────── libsasrcore (C, portable, no Android deps) ──────────────┐
  │ guest memory (main RAM 4 MB, ITCM 32K, DTCM 16K, VRAM banks)           │
  │ HLE layer @ SDK boundary: OS (threads→coroutines, IRQ/VBlank, alarms), │
  │   FS (ROM FAT/FNT, mod overlay dir), CARD backup→save file, PAD/TP,    │
  │   MI DMA/copy, SND/NNS_Snd → native SDAT sequencer+mixer, PXI stubs,   │
  │   DWC/WM/MB → stubs (servers dead; local MP = future)                  │
  │ GX: MMIO + G3 FIFO capture → per-frame command list                    │
  └──────────────────────────────┬──────────────────────────────────────────┘
                                 ▼
  ┌──────── renderer (backends: GLES2 [Tegra4], GLES3 [Adreno/Mali], later Vulkan) ────────┐
  │ 3D: replay G3 lists at native res (720p/1080p), no 2048-poly cap, real depth, MSAA opt. │
  │ 2D: BG/OBJ engines composed per-layer at native res, not 256×192 blits                 │
  │ Layout: single 16:9 screen, with top-screen 3D widened plus bottom-screen elements      │
  │   (map/HUD) recomposited as overlays                                                   │
  └────────────────────────────────────────────────────────────────────────────────────────┘
  platform/android: NativeActivity (or thin Java Activity) + EGL, OpenSL ES/AAudio, input, storage
```

Key decisions and reasons:
1. **Lift to C with a flat guest memory**, not an interpreter. ARMv5TE details to model: ARM/Thumb interworking (`BX`, `BLX`, `POP {pc}`), `LDRD/STRD`, `CLZ`, `QADD/QSUB`, `SMULxy/SMLAxy/SMULWy`, and ARM9's rotated unaligned `LDR` semantics. Lazy-evaluate flags so the compiler can drop dead ones. Fold literal pools to constants.
2. **HLE at the SDK function boundary** (identified via `dsd sig` plus strings), not at the register level. The exception is **G3 geometry commands**, which mwcc inlines as raw stores to 0x04000400–0x040005FF. That range must be captured as MMIO, ideally detected statically by the recompiler and emitted as direct `gx_cmd()` calls instead of going through the slow memory path.
3. **The renderer is a translator, not an emulated DS GPU.** It records matrices, vertices, polygon attributes and textures from VRAM, then emits GPU draws. Texture formats (A3I5, A5I3, 4×4 compressed, palettes) are decoded once and cached by VRAM-hash. This is what makes 1080p/120 possible.
4. **Frame rate.** Measure first whether the game logic runs at 60 or 30 Hz on DS. 120 fps on the Odin needs logic/render decoupling with interpolation of the captured transforms, or a doubled tick if the physics allows it. That needs investigation, not a speed hack.
5. **Widescreen.** Widen the 3D projection at the `G3_Perspective`/projection-matrix source in game code, and relocate HUD/2D elements. Both screens' content is merged onto one 16:9 screen (the touch-screen menus become pointer/controller navigable).
6. **Modding/portability.** Keep `libsasrcore` free of Android dependencies. FS lookups go through an override directory first. Overrides are data-driven (TOML), so they can be listed per function.

---

## 6. Risks / open questions
- **G3 usage pattern.** Direct FIFO stores, display lists via DMA (`G3_BeginMakeDL`/`MI_SendGXCommand`), or both? This decides where capture happens. *First thing to establish in Ghidra.*
- **Polygon budget tricks.** If the engine relies on DS-specific behaviour (translucent-poly ID sorting, edge marking, toon/highlight shading, fog table, `SwapBuffers` sort modes, 1-dot polygon culling, w-buffering), each one needs an explicit implementation.
- **Bottom screen.** Work out what it shows in-race (map, item, positions?) and whether the 3D engine is ever swapped to the bottom screen (menus).
- **Front-end script VM** (`smospkg2`/`.sbn`). It's interpreted data, so it just runs, but UI layout changes for 16:9 may need script-level patches.
- **Mobiclip:** recompile the game's ITCM decoder (accurate, ~free) or swap in FFmpeg. Recompiling is the first choice.
- **Tegra 4 limits.** fp20 fragment precision, GLES2 only, 1.9 GB RAM, 32-bit. Keep the GLES2 shader set minimal; avoid float render targets.
- **Saves.** Find the backup type/size via CARD calls; map it to an app-private file.
- **Online (DWC/GameSpy):** servers are gone. Stub to "no connection". Local wireless multiplayer is out of scope for now (wishlist).
- `observations.txt` (referenced in AGENTS.md) **does not exist yet**.

---

## 7. Proposed phase plan
0. **Tooling** (next): fetch the dsd release and Ghidra (+dsd-ghidra). Run `dsd rom extract` and `dsd init`. Commit the config/symbols baseline. Add the repo skeleton and initialise git.
1. **Analysis:** SDK signature pass. Label OS/FS/GX/G3/SND/CARD/PAD/TP entry points. Find the main loop, frame tick and G3 emission sites. Document them in `docs/`.
2. **Recompiler MVP:** lift all ARM9 functions to C. Build for **Windows host** first (zig/clang) with a headless runtime for fast iteration, reaching boot through crt0, the OS init and the first `FS_` reads.
3. **Runtime HLE:** OS/IRQ/VBlank, FS, PAD, CARD, SND→SDAT player. Reach the menus with 2D output.
4. **3D translator:** G3 capture, then a GLES renderer that draws the races at native res.
5. **Android:** two-ABI APK, EGL, OpenSL ES, input. Profile on the Shield first (worst case).
6. **Native enhancements:** 16:9 projection and HUD relayout, single-screen merge, 120 Hz decoupling, mod-folder overrides.
