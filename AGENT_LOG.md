# AGENT_LOG: current state (keep short; move stale items to AGENT_LOG_ADDENDUM.md)

## Snapshot (2026-12-17)
- Phase: **0 → 1.** Tooling is done and the `dsd` config is generated (`config/`, committed). Next is analysis in Ghidra.
- Read first: `docs/RESEARCH.md` (ROM, devices, architecture, **dsd status §3a**), then `docs/ANDROID_PLATFORM_NOTES.md` (measured Android/GPU facts from the sibling ports MC3PSPPort / Sa2Recomp / MCLA360Port).
- ROM: `Game/Sonic and Sega All Stars Racing.nds`, **CS3E (USA)**, NitroSDK 5.3. ARM9 uncompressed, no overlays. 8,204 Thumb + 265 ARM functions in main, 27 in ITCM. Empty C++ `.exceptix`.
- **ARM code lives inside `.rodata` (≈0x020ED000–0x020FA000): the Mobiclip video decoder** (3 entry calls from the intro glue at 0x0205F424–0x02060C58). dsd treats it as data. First boot target: skip the intro. Later: recompile it or use FFmpeg's mobiclip decoder.
- **Online is stripped** from the port, at least initially (user decision 2026-12-17). The DWC/GameSpy code (~0x0209B000–0x020C0000) gets stubbed.
- **`docs/ENGINE_MAP.md`**: code layout, the frame tick `func_02016788` (**fixed 60 Hz logic step**, 2 steps/frame when behind → the update/render split exists, so 120 fps = interpolated rendering), the three ways 3D commands reach the GX FIFO (→ one runtime command-stream decoder), and SDK clusters.
- `.rel` = UI resource containers (data, **not** code). `.dss` = SDAT archives. Intro = Mobiclip `.mods`.

## Environment facts
- The tools live in `toolchains/` (AGENTS.md says `tools/`). NDK r25c (armeabi-v7a/API19) + r27d (arm64), SDK platform 35, build-tools 35, JDK17 + JDK21, ninja, adb, zig 0.17.1, MSVC Build Tools on the host.
- **dsd: use `toolchains/dsd/dsd-pr81.exe`** (built from ds-decomp PR #81, source in `toolchains/src/ds-decomp`). `dsd.exe` = the v0.12.1 release, which fails on this ROM.
  - Regenerate: `rom extract --rom <nds> --output-path extract`, then `init --allow-unknown-function-calls --rom-config extract/config.yaml --output-path config --build-path build`.
- Portable Rust: `toolchains/rust/{rustup,cargo}`. Set `RUSTUP_HOME`/`CARGO_HOME` to those; nothing is on the system PATH.
- Ghidra 11.2.1 + dsd-ghidra v0.7.0: launch only through `scripts\ghidra.bat` / `scripts\ghidra_headless.bat` (they put JDK21 on PATH). Project in `ghidra/` (git-ignored). When calling from Bash, quote via PowerShell `& cmd /c '...'`; Git Bash → cmd quoting breaks on the ROM path's spaces.
- `.venv` (Py 3.13): pillow, capstone. `scripts/research/`: `dis_at.py`, `code_density.py`, `xref_region.py`, `nds_info.py`.
- adb serials: shield=051341380375210595F2, thor=a2daa9ff, odin=2cace07c, rgslide=RGSLD005312080 (Mali).
- git: local config user `lol123406` / `6173559+lol123406@users.noreply.github.com`, branch `main`.
- `observations.txt` exists (created by the user 2026-12-17), currently empty. Re-check it each session.

## In-progress / partial work
- (none)
- Ghidra project **`ghidra/SASASR.gpr`** holds `CS3E.nds` (a space-free ROM copy in `ghidra/`). It was imported with the dsd-ghidra loader (ARM9) and auto-analysed (209 s). dsd symbols are **not synced yet**: run `SyncDsd` from the GUI.
  - The loader pops a **GUI dialog asking ARM7 or ARM9 even in headless mode**. Pick ARM9.
  - One decompiler warning: pcode error at 0x0206B8B4 in `func_0206b4c0` (to inspect).

## Next up
1. (user, GUI) Run dsd-ghidra's `SyncDsd` against `config/arm9/config.yaml`.
2. Name the SDK clusters listed in ENGINE_MAP.md (OS/IRQ/VBlank wait, SwapBuffers, DMA, VRAM, CARD, PXI, FS, SND). These become the HLE override list.
3. Repo skeleton (`recomp/`, `runtime/`, `platform/android/`) following the GLES2+Vulkan seam design in ANDROID_PLATFORM_NOTES.md.
4. Recompiler MVP: dsd symbols → C for all ARM9 functions (with secondary entry points for the ~47 mid-function call targets); host (Windows) build first.
5. Still open: bottom-screen content in race; the 3D renderer's dispatch tables (Sumo .stdl vs NNS G3D).
