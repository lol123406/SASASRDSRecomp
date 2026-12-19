# Siff UI files (menus, HUD): format and tools

Every DS menu screen and the race HUD is a Sumo **Siff** scene file: the same UI runtime the
Android port uses (`.star` packs; its `.so` names the classes: `SceneManager`, `CObjectEntry`,
`CGroupObject`, `CTextureObject`, `CTextObject`, `CGouraudObject`, `CScissorObject`,
`Siff::KeyFrame::KeyFrameData`, `FontManager`, `SiffTextManager`). Status: **fully decoded**.
All 196 files round-trip byte-identical (decompressed `.dat` and `.rel`), and edited files were
checked in game (title screen: moved logo, recoloured text, new string).

## Tools (`scripts/ui/`)
| Command | What it does |
|---|---|
| `siff.py unpack [src] [--out extract\ui]` | Every Siff pair → `extract/ui/<Screen>/siff.json` + `textures/*.png` (+ `*.dsraw` sidecars) + `outline.txt` (scene tree with types, textures, strings, positions, key states). Default source = all of `extract/files`. |
| `siff.py pack <dir...> [--out build\ui_mod]` | JSON + PNG → `<out>/<NitroFS path>.dat/.rel` (LZ10, VRAM-safe). |
| `siff.py verify [--lz] [--reencode]` | In-memory decode → encode of every file; must stay 0 failures. |
| `siff.py hash NAME` | Sumo hash of a name. |
| `siff_crack.py` | Dictionary attack for unnamed hashes; plausible results go into `siff_names.txt`. |
| `rom_patch.py in.nds out.nds <mod dir>` | Copy of the ROM with files replaced by NitroFS path (in place if it fits, else appended). Only needed outside this port: the runtime has a mod folder (below). |

Run all with `.venv\Scripts\python.exe -I scripts\ui\<tool>.py`.

## Mod folder (runtime)
Files placed at `<mods>/<NitroFS path>` replace the ROM's files at startup
(`sasr_romfs_apply_overrides`, runtime/src/romfs.c), for any file type, not only UI:
- host: `<ROM folder>/mods` by default, `-mods DIR` to pick another, `-nomods` to disable;
- Android: `/sdcard/games/sasr/mods` (next to the ROM; older setups: `/sdcard/Android/data/com.sasr.recomp/files/mods`), `setprop debug.sasr.nomods 1` to disable.

`siff.py pack` writes exactly this layout, so `siff.py pack extract\ui\title --out <mods>` is a working mod.
The ROM image is patched in memory before boot: a file is written in place when it fits before the
next used region, else appended (its FAT entry moved); the game's own FS layer then loads it. Each
replaced file is logged (`mods: /path (N bytes, in place|appended)`). Larger files take longer to
read over the emulated card, so a screen can settle a few frames later than with the original.

Editing notes:
- Hash fields accept a name (hashed when packing) or `"0x%08x"`. New objects can just be given new names.
- Textures: if the PNG's pixels are unchanged, the raw DS data (`.dsraw`) is reused (bit-exact). Otherwise
  the PNG is re-encoded in the texture's DS format: indexed (`P`) PNGs keep their indices and palette;
  RGBA PNGs are mapped to an exact palette when they fit, otherwise median-cut quantised. The size may change
  (power of two, 8..1024); set `image_size` for the visible part.
- Keyframe `x`/`y`/`width`/`height` are DS pixels on a 256x192 screen; children are relative to their group.
- Strings live in the language files (`<Screen>_EN/_US/_FR/_GE/_IT/_SP`); the layout references them by `string` id.
- The game's loader needs **LZ10 without displacement-1 copies** (it decompresses with 16-bit writes). A repack
  with disp-1 copies decompresses fine on a PC but breaks the screen in game. `siff.py` never emits them.

## Files
- `Resource/SumoToolResources/Assets/<Screen>[_<LANG>].dat/.rel` (27 screens), `FrontEnd/HUD2/HUD[_<LANG>].dat/.rel`.
  Base file: INFO PTEX KFRM OBJS SCNE FONT. Language file: TEXT (a few also PTEX/FONT: HUD, TutorialHud, bootseq).
- `.dat` = LZ10 (`0x10`, 24-bit size) of a chunk stream. Decompressed size is padded to 512 bytes.
- Chunk: `char tag[4]; u32 size (16 + payload, padded to 64); u32 used (payload bytes); u32 0x44332211;` payload.
- `.rel`: same chunk framing, tag `RELO`, one block per `.dat` chunk in the same order. Payload: `char tag[4]`,
  then `{u32 kind = 1, u32 offset}` pairs ended by `{0, 0}`. Each offset is a u32 in that chunk's payload that
  holds a payload-relative pointer (the loader adds the payload base). No cross-chunk pointers.
- Names are Sumo lookup2 hashes (Bob Jenkins lookup2, seed 0x04C11DB7). `0x10601BEC` = hash of "".
- Every table indexed by hash is **sorted by hash** (binary search); the data it points to is in authoring
  order. The encoder writes data in JSON order and sorts the indices.
- Loader in the DS ARM9: `func_02065854` registers chunk handlers in a `std::map<tag, handler>` (KFRM SCNE OBJS
  FONT TEXT PTEX; vtables at 0x0210A474/4AC/490/458/4C8/798).

## Chunks (offsets in bytes, payload-relative, little-endian)
**INFO**: `u32 1`.

**PTEX** (textures): `u32 0, 0, count`; `count` × 0x30 entries:
`u32 hash; u8 fmt, color0_transparent, log2(w)-3, log2(h)-3; u16 image_w, image_h; ptr pal; u32 pal_bytes; u32 0,0;
ptr texels; u32 texel_bytes; u32 flag (1 mostly, 0 for 94); u32 0,0`. Formats are DS TEXIMAGE formats; only
1 (A3I5), 2 (4-colour), 3 (16), 4 (256), 6 (A5I3) occur. Palettes BGR555, may be shorter than the format allows.
Data: palette then texels per texture, each 16-aligned, starting 16-aligned after the index.

**OBJS** (object definitions): `u32 0, 0, count`; index `count` × `{u32 hash; char type[4]; ptr record; u32 0}`;
records back to back. Types and record layouts (u32 words; unlisted words are 0 in all files, kept as `uXX`):
| Type | Size | Fields |
|---|---|---|
| GROP group | 0x24 + 4n | +00 name, +10 layer, +1C child count n, +20 ptr → n child hashes (inline after the record) |
| TXTR sprite | 0x3C | +00 texture (PTEX hash), +04 palette name (hash of ""), +08 name, +0C pointer (PNTR), +28 1, +30 layer, +34/+38 unknown (HUD only) |
| TEXT label | 0x44 | +00 font, +04 string id, +08 name, +0C pointer (PNTR), +10 scissor (SCIS), +28 flags (low byte = alignment 0/1/2, bit16 with scissor, bit24 seen once), +2C unknown (0x640 mostly), +38 layer |
| GORD gouraud quad | 0x28 | +00 name, +1C layer (corner colours are in the keyframes) |
| SCIS scissor/clip | 0x10 | +00 name |
| PNTR anchor | 0x14 | +00 name, +08 layer |
Also known to the engine (not used by DS data): SCIS MSGB PART HELP GNRC.
`layer` = draw priority (0x64..0xC9 seen; higher draws on top is not yet confirmed).

**KFRM** (animation): `u32 count`; index `count` × `{u32 object; ptr keys; u16 key_count; u16 flags; fx width; fx height}`
(width/height = the object's base size); keys back to back. Key (0x28, or 0x38 when flags bit 1 = GORD):
`u32 state name; u32 frame; u32 colour (bytes R,G,B,A); fx x; fx y; fx12 scale_x; fx12 scale_y; u32 flags (0x10000 or 0);
fx12 rotation (radians); u32 0; [4 × corner colour]`. Positions/sizes are fx12 fractions of the screen
(x: 0x1000 = 256 px, y: 0x1000 = 192 px). Frames ascend within a track. Key state names: `KEYFRAME_n`, `ON`/`OFF`,
`ANIM_START`/`ANIM_END`/`ANIM_STOP`, `LOOP_START`/`LOOP_END`, `SCROLL_START`/`SCROLL_END`, ... The game switches
states by hash (`SetObjectKeyframeByHash`).

**SCNE** (scenes): `u32 count`; `count` × `{u32 name; u32 root_count; u32 0; ptr roots; fx12 width; fx12 height}`;
root hash lists. Scene names: `<SCREEN>_TOP` / `<SCREEN>_BOT` (`TITLE_TOP`, `MAIN_MENU_BOT`, `HUD_TOP`, ...).
Size 256x192, except `Common_text` (341.33x192 = 16:9).

**FONT**: `u32 0, 0, count`; `count` × 32 B `{u32 name; u16 glyph_count; u16 kern_count; ptr glyphs; ptr kerning;
u32 0; u32 metrics[3]}`, 16-aligned; all glyph tables; 16-aligned; all kerning tables (the used size ends at the
glyphs when no font has kerning). Glyph (24 B): `u32 texture; u16 char; u16 x, y, w, h; u16 0; s16 advance; s16 baseline;
u32 1`. Kerning: `{u16 left, u16 right, s32 adjust}`. Fonts: e.g. `Global\Sumopixel_8` on texture `Sumopixel_8__Ds_0.bmp`.

**TEXT** (strings): `u32 0, 0, count`; index `{u32 id; ptr string}`; 16-aligned; UTF-8 NUL-terminated strings.

## Open questions
- TEXT +2C, TXTR +34/+38, KFRM key flags, PTEX entry flag: meaning not confirmed (values are preserved).
- How the object anchor works for TEXT (track size is the full screen) and how `layer` orders drawing.
- ~6,000 hashes are still unnamed (object names mostly). Add names to `scripts/ui/siff_names.txt`.
