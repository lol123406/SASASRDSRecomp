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

