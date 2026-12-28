# Android platform notes (carried over from sibling projects)

Distilled on 2026-12-17 from the user's other ports, which were measured on **the same physical devices**:
`G:\codexslop\MC3PSPPort` (PSP → Android, most mature, GLES2 renderer tuned on the Shield),
`G:\codexslop\Sa2Recomp` (Dreamcast → Android, device probes) and
`G:\codexslop\MCLA360Port` (Xbox 360 → Android, Vulkan/Thor second-screen research).
Each section names its source doc, so details can be checked there before relying on them.

## Devices (confirmed again here via adb on 2026-12-17)
| Nick | Serial | Notes |
|---|---|---|
| shield | 051341380375210595F2 | SHIELD Portable (`roth`), Tegra 4, GLES 2.0 driver 17.01214, API 19, armeabi-v7a only, 1280×720@60, 1.9 GB |
| thor | a2daa9ff | AYN Thor, Adreno 740, API 33, arm64+v7a, 1080p 60/120 Hz + bottom screen 1080×1240@60 |
| odin | 2cace07c | AYN Odin 3, Adreno 830, API 35, **arm64 only**, 1080p 60/120 Hz |
| rgslide | RGSLD005312080 | Anbernic RG Slide, Mali-G57, API 33, arm64+v7a, 1280×960 (4:3) 60/90/120 Hz. Used as the Mali test device in MC3PSPPort |

## Toolchain / APK
*(Sa2Recomp docs/RESEARCH.md §5; MC3PSPPort docs/packaged-apk.md)*
- NDK **r25c** for armeabi-v7a/API 19; **r27d** (min API 21) for arm64. r27d marks `ALooper_pollAll` unavailable, so use `ALooper_pollOnce`.
- **targetSdk 28.** Android 14+ refuses targetSdk < 24 (`INSTALL_FAILED_DEPRECATED_SDK_VERSION`). With 28, legacy shared storage still works on Android 13 after the runtime permission grant.
- **No Gradle.** Build the NativeActivity APK with CMake + Ninja + aapt2 + zipalign + apksigner, driven by a Python script.
- Ship a stripped `.so` (the Shield's `/data` is small). Keep unstripped copies keyed by build-id for symbolizing crashes with `llvm-addr2line` from the NDK.
- Modern big cores may lack AArch32: Snapdragon 8 Gen 2's X3/A715 still have it, 8 Gen 3+ do not, and the Odin 3 has no 32-bit userspace at all. **The arm64 build is mandatory.** This game's guest memory is a flat array indexed by guest address, so it has no 32/64-bit pointer-layout problem (unlike Sa2Recomp's decomp).
- `configChanges` should include `keyboard|navigation|screenLayout|smallestScreenSize|uiMode|density|orientation|screenSize`, and `launchMode="singleTask"`. Otherwise connecting a controller recreates the Activity and kills the game.
- Frontend launchers (Cocoon, Console Launcher) pick one activity per package (`CATEGORY_INFO` first).

## Storage layout convention used across the user's ports
*(MC3 packaged-apk.md, MCLA ANDROID_PORT_PLAN.md, Sa2 ARCHITECTURE.md)*
- User-visible root `<volume>/games/<game>/` on internal storage **or** an SD card, holding the game files (here: the `.nds`), `saves/`, `mods/`, and logs if wanted.
- Config, shader caches and crash logs go in app-private storage (`getExternalFilesDir`).
- API 19–22: permissions are granted at install. API 23+: ask at runtime. API 30+: fall back to MANAGE_EXTERNAL_STORAGE ("All files access") if legacy access is refused.
- Number the session logs. **The Shield's clock can read 2000-01-01**, so retention must not rely on the time.
- Verify the ROM by hash on first run (CS3E). The dsd extract makes the SHA-1 easy to record.
- **SASR (2026-12-19):** follows this with `/sdcard/games/sasr/{saves,logs,mods}` (crash and session logs in the user-visible `logs/` so testers can send them); ROM picked by header game code CS3E, not hash. No Java: permission request, `shouldShowRequestPermissionRationale`, settings intents, AlertDialogs and media scans are JNI calls from the UI-thread activity callbacks (`platform/android/storage.c`).

## Shield (Tegra 4) facts
*(MC3 tegra-extension-research.md, gpu-profiles.md, learnings.md; Sa2 RESEARCH.md, device_probes/shield_fps.md)*
- EGL gives RGBA8 + D24 + S8. **Fragment highp is unsupported**: mediump is FP20 (13-bit mantissa), so do UV/fog/lighting setup in the vertex shader (vertex = fp32).
- **No `GL_OES_element_index_uint`**: 16-bit indices only, so split batches at 65,535 vertices.
- Limits: 280 vertex uniform vec4s, 1024 fragment, **11 varyings**, 16 attribs, 16 texture units, max texture 4096. Lit vertex shaders are limited to ~256 instructions.
- Tegra 4 rasterizes W≠1 depth at about **fp16 precision**. That matters for DS w-buffered polygons; Mali and Adreno are exact.
- Tegra 4 **clips vertices that lie exactly on the near plane (clip z == -w), depending on w**. Observed 2026-12-17 (SASR): the W-buffer mapping put each list's nearest polygon at z = -w, and "SELECT COURSE" (w 3936/4096) vanished while BACK/OK prompts (w 4000) survived. Keep NDC depth ≥ -1 + 2^-10 (a couple of fp16 ulps); a global depth rescale also worked but flipped depth ties elsewhere.
- **What costs CPU:** program changes (~5–6 µs each), blend changes (blend lives in the fragment program on Tegra), and texture binds (~1.4 µs). Issuing draws costs more than drawing them. Design for few programs, with blend and texture as data.
- **`GL_NV_texture_array` works** (max 64 layers/array): it turns texture changes into a per-vertex layer index. A good fit for DS textures (small, power-of-two sizes); bucket by size.
- `GL_EXT_separate_shader_objects` is advertised but **broken**. **Never use `GL_NV_draw_texture`** (60–90 µs each). `GL_KHR_debug` reports nothing.
- `glBufferSubData` forces driver flushes on Tegra (−8–12%). The mapped append path (`GL_NV_map_buffer_range`) won +6.4%. Pool textures by size: re-specifying a texture at a new size allocs/frees driver memory. On non-Tegra GPUs mapped/SubData appends **lose** 30–90%, so use per-upload `glBufferData` there.
- Consumer-side `eglCreateSyncKHR` spins ~4 ms. `glFinish` after swap is cheap (~20 µs).
- **Frame pacing:** a near-idle frame parks the SoC on the **LP companion core (102–324 MHz)** and drops EMC, so a bare clear+swap shows 50–55 fps. That's an artifact, not a GPU limit. About 10 ms of real CPU work per frame (or a second genuinely busy thread, such as a render thread) holds 59.9 fps. **Do not** use busy-spin threads (rejected as a cheap workaround). Light scenes (menus, loading) are the risk: use a separate render thread and timestamp-aware pacing (`eglPresentationTimeANDROID`, API 18+).
- Clocks can be read without root (`/sys/kernel/debug/clock/{cpu_g,cpu_lp,3d,emc}/rate`), so a perf HUD can show them. API 19 has no app API to pin clocks.
- **Measured here (2026-12-17): reusing a resource the previous frame still reads stalls the CPU for a frame-sized time.** This covers re-specifying one VBO per frame, `glTexSubImage` into a texture the last frame sampled, and rendering into the one present target whose blit to the window is queued behind the swap. Frame N then waits for frame N−1 to reach the display: 5–14 ms "GL issue" in the menus, wandering with the vsync phase. Rings of 3 (VBOs, streamed 2D textures, present targets) took menu GL-while-the-game-waits from 7.5 ms to ~1.5 ms. Adreno and Mali never showed it.
- **Measured here (2026-12-18): even with the rings, a frame's first GL command blocks until an earlier frame has gone through the display chain** (it showed up as the present target's bind+clear taking 3.5–4.5 ms in the menus). Issue that first command right after `eglSwapBuffers` on the GL thread (SASR `sasr_glr_begin`: bind + clear the next present target) and the wait overlaps emulation: menu GL-while-the-game-waits 4.8 → 1.0–1.5 ms.
- **Per-pixel shader cost matters in full-screen UI scenes:** a uniform-branching fragment shader with a dependent toon-table read for every polygon kept the GPU governor at 528–672 MHz in the menus; a branchless modulate/decal variant (untextured = 1x1 white texture; toon/highlight keep their own program) let it settle at ~420 MHz. The program switch is paid only when the polygon class changes. A/B in SASR: `debug.sasr.exp` bit 9.
- `glFinish` around sections for GPU-time attribution is **unreliable on Tegra**: each finish carries a large fixed cost. Use on/off experiments instead (`debug.sasr.exp` bits 1/2 skip the 3D draws / split composites).
- API 19 adb has no `exec-out`. For binary dumps, write to `externalDataPath` and `adb pull`. Git Bash needs `MSYS_NO_PATHCONV=1` for `/sdcard` paths.

### Shield CPU facts (measured 2026-12-23)
- **The kernel runs the game on one core unless about 1.75 threads want to run on average** (Tegra `cpuquiet`, `runnable`
  governor; it drops back below about 1.25). A game thread and a GL thread that overlap give about 1.2, so
  `/sys/devices/system/cpu/online` said `0` in races and the GL work ran after the emulation instead of beside it. No app
  interface asks for cores. `core_keeper` (android_main.c; only where `/sys/devices/system/cpu/cpuquiet` exists;
  `debug.sasr.keepcore=0` = off) is a nice-19 thread that counts as the missing one: 1 ms of `isb`, then 1 ms of sleep
  once a second core is up.
- A plain busy loop there takes the clock from 1.8 to 1.5 GHz (CPU and GPU share one power budget); `isb` does not.
- **Never use `wfe` in an app thread on this kernel:** other threads' FP registers got corrupted (NaN in the GL thread within seconds).
- **Code size costs speed.** The game is 35 MB of Thumb code against 32 KB of instruction cache: the same build with
  `-marm` (52 MB) was 9% slower. The NDK's armv7-a flags leave out the A15's hardware divide (`SASR_ARM32_FLAGS`).
- **Profile-guided layout (`scripts/pgo/armeabi-v7a.profdata`, used automatically by CMake) took race emulation from 14.3 to
  11.5 ms.** Code without a match in the profile still builds, only slower: refresh it after `recomp.py` changes or large
  runtime changes. (1) `build_android.py --abi armeabi-v7a --variant pgogen --define SASR_PGO=gen`; (2) install it with
  `adb install -r -g --abi armeabi-v7a` on the Thor or RG Slide (they run 32-bit apps and are faster; without `--abi` the
  APK's 64-bit half runs and nothing is counted); (3) play or script races with `debug.sasr.pgo=FRAME`, which writes
  `<files>/sasr.profraw`; (4) `llvm-profdata merge -sparse -o scripts/pgo/armeabi-v7a.profdata *.profraw` with NDK r25c's tool.
  No arm64 profile yet (arm64 emulation is 3-6 ms).
- 64-bit divisions are library calls on 32-bit ARM: keep them out of per-sample and per-vertex code.

## Adreno / Mali facts
*(MC3 gpu-profiles.md, learnings.md; MCLA ANDROID_PORT_PLAN.md; Sa2 ARCHITECTURE.md)*
- ES 3.2, fragment highp, 32-bit indices, `GL_EXT_shader_framebuffer_fetch`. The unchanged armeabi-v7a GLES2 APK runs on Mali-G57 and Adreno 740.
- Adreno reserves `layout` as an identifier in GLSL ES 1.00.
- MSAA: `GL_EXT_multisampled_render_to_texture` on Adreno and Mali (up to 4x, resolved in tile memory). After changing a renderbuffer's sample count attach it again: the Adreno 740 otherwise
  reports 0x8D56 (incomplete multisample). Tegra 4: only `GL_NV_framebuffer_multisample` + `_blit`, and its GPU has no room for it at 720p; its anisotropic limit is 8x.
- 3D resolution (VIDEO SETTINGS, `video.res3d`, `debug.sasr.res3d` 1/2/4): full = the window height, half, quarter, never below the DS 192 lines. Old GPUs on 1440p screens
  need it: Adreno 330 (LG G3) spends 28-31 ms per race frame at 2560x1440, 15-20 ms at half. Changing it remakes the 3D targets at the next list (no blank frame).
- `adb install -g` fails on the Shield (Android 4.4: "Unknown option: -g"): install there without it, and check the result line.
- Choose feature defaults per **GPU family from GL_VENDOR/GL_RENDERER**, never by device name. Keep a `debug.<proj>.*` system-property override per feature. Families: tegra / mali / adreno / powervr / generic.
- A separate GL submission thread gained +24% (Shield), +19% (Adreno 740) and +54% (Mali-G57) in MC3.
- A fenced upload pool was a big Adreno win (Adreno 830 35 → 60 lists/s).
- **Vulkan:** Thor's swapchain has no PQ format (FP16 scRGB only); the Odin has all. Turnip on Adreno 7xx needs `TU_DEBUG=noubwc`, and Turnip GMEM rendering hangs under SurfaceFlinger preemption on the Thor. Use the Qualcomm driver by default. Load `libvulkan.so` via `dlopen`, so the API 19 armv7 build still runs and can still use Vulkan on newer devices.
- Sa2Recomp's chosen design (2026-12-15): **GLES2 baseline + Vulkan backend behind one interface**. The seam is above the API, with shared batching/sorting/texture conversion, one shader source (GLSL 450 → SPIR-V via the NDK's `glslc`, then GLSL ES 1.00 mediump), and frame-dump parity tests. This is the model to follow here.

## Display / pacing
- 120 Hz panels: pace the game at its own rate independent of the display (swap interval 2, `ANativeWindow_setFrameRate` on API 30+, vblank from `AChoreographer`). Never assume vsync = 60 Hz.
- On-screen nav bars need immersive sticky re-applied **on every focus gain**.
- The guest should run exactly while the window is resumed + focused + has a surface. Recompute after every lifecycle command (MC3 had a freeze bug when relaunching from the launcher).

## Audio / threads
- OpenSL ES on every device (API 19). AAudio is optional on 26+. AudioFlinger frees track names asynchronously, so retry OpenSL player creation briefly. Size the PCM queue from the measured producer absence.
- SCHED_FIFO is denied to apps. Use `nice -16`-style priority for the audio thread.
- **Calling Java from a coroutine stack aborts** (Egg of Time). If guest threads become coroutines, keep JNI calls on real threads.

## Thor bottom screen (optional future feature)
*(MCLA RESEARCH_thor_second_screen.md)*
- It's a Presentation display (`DisplayManager.DISPLAY_CATEGORY_PRESENTATION`). Skip your own display id; never hard-code its id. AYN's Cocoon launcher lives there.
- Use `FLAG_NOT_FOCUSABLE` (touch still arrives). The panel is 60 Hz while the main one is 120 Hz: it must never pace the main present. Draw only when dirty.
- Test off-device with `adb shell settings put global overlay_display_devices 1080x1240/320`.
- For this game, the DS bottom screen (map/HUD/touch menus) could optionally go there. The default remains single-screen 16:9 per AGENTS.md.

## Crash / diagnostics conventions worth copying
- Signal handler (SEGV/BUS/ILL/FPE/ABRT/SYS/TRAP) on an alternate stack: dump host regs, guest regs and the guest call chain, then chain to the previous handler so a tombstone is still written.
- Unknown HLE call, unhandled SWI or bad guest memory access = a **strict fault stop** with a full report, not a silent continue.
