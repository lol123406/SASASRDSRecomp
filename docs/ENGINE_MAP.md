# Engine map (ARM9, CS3E): what lives where

First pass, 2026-12-17. Built from dsd `config/` with `scripts/analysis/*.py`. Names are **ours**: confirm in Ghidra before relying on them.
Tools:
- `calltree.py <addr|name> [depth]`: call tree down
- `callers.py <addr> [depth]`: caller tree up
- `mmio_census.py [subsystem]`: functions by the I/O registers in their literal pools. It is noisy: data constants in the 0x04xxxxxx range show up as "dsi"/"other-io"; trust only plausible registers.
- `module_summary.py <lo> <hi>`: functions in a range

## Layout
| Range | Contents (confidence) |
|---|---|
| 0x02000000–0x02000B88 | crt0 (`_start` at 0x02000800), BIOS decompression helpers (named by dsd), `BuildInfo` |
| 0x02003000–~0x020C0000 | Game/engine code (Sumo "ST" engine), mostly Thumb |
| 0x0205F424–0x02060C58 | **Mobiclip glue** (ARM, string-free), called from the intro sequence (high) |
| ~0x02061000–0x0206A000 | **3D model/material renderer** (ARM). It writes G3 commands to GXFIFO while recording display lists; entry points are reached via function-pointer tables (medium) |
| ~0x0209B000–0x020C0000 | **DWC/GameSpy/Wi-Fi** (e.g. 0x020B0128 NAT negotiation): online, to be stubbed (medium) |
| ~0x020C0000–0x020EA6C8 | **NitroSDK libraries**: GX/G3 0x020C2–0x020CE, CARD 0x020C9, CP/math 0x020CD, VRAM banks 0x020CF, DMA 0x020D4, OS (IRQ/tick/alarm) 0x020D6–0x020D8, PXI/IPC 0x020D88, mwcc runtime 0x020E7–0x020EA (high for the cluster, per-function names TBD) |
| 0x020EA6C8 | C++ throw stub (never returns) |
| 0x020EA700–0x020EC248 | `.init` static constructors (65) |
| **0x020ED000–0x020FA000** (in `.rodata`) | **Mobiclip video decoder** (ARM, hand-written; dsd treats it as data) |
| 0x01FF8000–0x01FFFF10 (ITCM) | Hot engine code: render path `func_01fff010` (called from the frame tick with the step count), GX DMA send `func_01fffa40`, memory copy/fill `func_01fff9a8`, IRQ/PXI `func_01fffc70`/`func_01fffc9c`, card read `func_01fffe3c`. *Not* Mobiclip. |

## Boot and the frame loop
- `main` (0x0203xxxx, named by dsd) runs SDK init: `func_020ce220` (display/VRAM/POWCNT), timers, PXI, card. Then `func_02016760` → **`func_02016788` = the per-frame tick**, called repeatedly.
- **Frame tick `func_02016788`:**
  1. If the last measured frame time exceeds **15,000 µs** (pool constant 0x3A98) for 2 consecutive frames, it sets a "behind" flag and runs **2 logic steps per frame**; otherwise 1.
  2. Each logic step:
     - `func_02067990`
     - input: `func_02036fdc` reads KEYINPUT (0x04000130) and DSi regs 0x04004008/10
     - step counter `[0x021141D4 + 0x14]++`
     - game update: `func_0203b248`, `func_0200f69c`, `func_020316f4` (the big one: voices, HUD, objects)
  3. Measures the update time with `OS_GetTick` (`func_020d7dc4`, 90 callers, TM0/TM1) → µs = `ticks*64000/33514` (`func_020e8154` = signed divide).
  4. `func_0205eb78` (**sound update**, arg = elapsed ms), `func_020430ec` (drains a message queue: game state changes), `func_02039290` (→ `func_020ce8e0`: waits for GXSTAT, resets the geometry engine), **`func_01fff010(…, steps)`** (ITCM render), `func_020392a0` (reads RAM_COUNT 0x04000604, **writes SWAP_BUFFERS** 0x04000540, waits for the VBlank). Details: FRAME_INTERPOLATION.md.
  - **Conclusion:** the game logic is a **fixed 60 Hz step**. Rendering is 60 fps, or 30 fps with 2 steps/frame when the DS is overloaded. On our targets: 1 step per frame at 60 Hz. **120 fps = render interpolated frames between 60 Hz logic steps**; the update/render split already exists in the loop.
  - VBlank wait and SwapBuffers: both in `func_020392a0` at the end of the tick; `func_0203ace8` at the top is timing only.

## How the 3D hardware is fed (answers the RESEARCH §6 question)
All three paths end in the geometry command stream:
1. **CPU stores of packed commands to GXFIFO 0x04000400.** `func_020691c4` (ARM, 0x648 bytes) writes `POLYGON_ATTR (0x29)`, `TEXIMAGE_PARAM (0x2A)`, `PLTT_BASE (0x2B)`… to the FIFO **and records the same words into a buffer** (display-list building while drawing). Also `func_0206983c`, `func_020c603c` (10 callers), `func_020c6110`, `func_020ce7ec/800`.
2. **DMA of display lists to GXFIFO.** `func_01fffa40` (ITCM; DMA0 regs 0x040000B0 + GXFIFO) is called from `func_0206980c`, `func_0200fa28`, `func_0203c608`. This is the MI_SendGXCommand pattern.
3. **Direct command-port stores (0x04000440–0x040005FF).** `func_01fff480` (ITCM: TEXIMAGE_PARAM 0x040004A8, END_VTXS 0x04000504), `func_0203bb9c`, `func_02033668` (BEGIN/END_VTXS, POLYGON_ATTR, MTX_*), SDK G3 wrappers `func_020c27bc` (MTX_PUSH 0x0444), `func_020c2824` (MTX_POP 0x0448), `func_020c2e3c`, `func_020c3010`.

**Design consequence:** one **GX command-stream decoder** in the runtime, fed by stores to 0x04000400–0x040005FF and by DMA whose destination is GXFIFO. Packed-FIFO parsing follows GBATEK (a command word with 4 opcodes, then their parameters). Stores into that range should be emitted by the recompiler as direct `gx_*` calls (statically known addresses from literal pools), not the generic MMIO path.

## SDK naming status
- dsd has no NitroSDK signatures. Named so far by behaviour: `OS_GetTick` = `func_020d7dc4`; `_s32_div`-like = `func_020e8154`; GX DMA send = `func_01fffa40`.
- Clusters to name next (see `mmio_census.py`):
  - VRAM bank setters `func_020cf678…func_020cfd38` (GX_SetBank*/GX_DisableBank*)
  - DMA `func_020d4a34…func_020d4d4c` (MI_DmaCopy/Fill/Send)
  - CARD `func_020c9edc…func_020ca1cc`
  - div/sqrt `func_020cd8ec…` (CP_*)
  - PXI `func_020d87b0/88c8/8930`
  - timers `func_020d7d34…func_020d80a4`
  - 3D control `func_020ce828…func_020cea48` (G3X_*/GX_*)
- Input: `func_02036fdc` (frame tick), `func_0202c660`, `func_0204104c`, `func_0208d714`, `func_020d863c` (likely PAD_Read).

## Open
- Bottom-screen content in race (engine B regs are touched by `func_02006ad4…`, `func_0200780c`, `func_0203c34c`). Needs a runtime capture or Ghidra work.
- The DSi register reads in the input path (0x04004008/0x04004010, SCFG): probably a DSi-mode check. HLE them to "not DSi".
- The 3D model renderer's dispatch tables (callers=0 entry points `func_02066a18`, `func_020617b8`, `func_020663f4`). Is this the Sumo .stdl renderer or NNS G3D?
