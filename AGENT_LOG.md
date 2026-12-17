# AGENT_LOG: current state (keep short; move stale items to AGENT_LOG_ADDENDUM.md)

## Snapshot (2026-12-17)
- Phase: **0, tooling.** Research is done, the tools are installed, and git is initialised. **Blocked:** `dsd init` (see In-progress).
- Read first: `docs/RESEARCH.md` (ROM, devices, architecture, dsd status §3a), then `docs/ANDROID_PLATFORM_NOTES.md` (measured Android/GPU facts from the sibling ports MC3PSPPort / Sa2Recomp / MCLA360Port).
- ROM: `Game/Sonic and Sega All Stars Racing.nds`, **CS3E (USA)**, NitroSDK 5.3. ARM9 **uncompressed, no overlays**, mostly Thumb, ~8,449 functions. ITCM 0x7F20 / DTCM 0x60 autoloads. Empty C++ `.exceptix`.
- `.rel` = UI resource containers (data, **not** code). `.dss` = SDAT archives. Intro = Mobiclip `.mods`.

## Environment facts
- The tools live in `toolchains/` (AGENTS.md says `tools/`). NDK r25c (armeabi-v7a/API19) + r27d (arm64), SDK platform 35, build-tools 35, JDK17 + **JDK21**, ninja, adb, zig 0.17.1. Host also has MSVC Build Tools 2022/2026.
- `toolchains/dsd/dsd.exe` = ds-decomp v0.12.1 release.
- Ghidra 11.2.1 + dsd-ghidra v0.7.0: launch only through `scripts\ghidra.bat` / `scripts\ghidra_headless.bat`. They put JDK21 on PATH; the system has no java on PATH.
- `.venv` (Py 3.13): pillow, capstone. Run scripts with `.\.venv\Scripts\python.exe -I`. `scripts/research/dis_at.py <arm|thumb> <addr> [n]` disassembles `extract/arm9/arm9.bin`.
- adb serials: shield=051341380375210595F2, thor=a2daa9ff, odin=2cace07c, rgslide=RGSLD005312080 (Mali).
- git: local repo config user `lol123406` / `6173559+lol123406@users.noreply.github.com`, branch `main`. ROM, `extract/`, `ghidra/`, `gen/`, `toolchains/` and `.venv/` are git-ignored.
- `observations.txt` does not exist yet.

## In-progress / partial work
- **dsd init blocked** by upstream bug (fixed in unmerged ds-decomp PR #81). The source is cloned at `toolchains/src/ds-decomp` (@e157f32).
  - Building it needs a Rust toolchain. A portable install into `toolchains/rust` (RUSTUP_HOME/CARGO_HOME there, msvc host, minimal profile) was **blocked by the auto-mode permission check**; it is waiting for the user's approval.
  - rustup-init is already downloaded: `toolchains/downloads/rustup-init-x86_64-pc-windows-gnu.exe`.
  - Once built, run: `<built dsd> init --rom-config extract/config.yaml --output-path config --build-path build`, then commit `config/`.
- `extract/` is already populated by `dsd rom extract` (re-run it if missing).

## Next up
1. (after approval) Build dsd PR #81, run `dsd init`, then check the remaining `Stc` parse failures at 0x0209c9f4 / 0x020bfa44 and the 6 mid-function call targets.
2. `dsd sig` SDK naming pass. Import into Ghidra via dsd-ghidra. Label OS/FS/GX/G3/SND/CARD/PAD/TP.
3. Answer: how is G3 fed (direct FIFO stores vs display lists)? Is the logic tick 30 or 60 Hz? What does the bottom screen show in-race?
4. Repo skeleton (`recomp/`, `runtime/`, `platform/android/`) following the GLES2+Vulkan seam design in ANDROID_PLATFORM_NOTES.md.
