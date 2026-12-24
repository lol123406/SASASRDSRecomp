# APK Forest models (.sif / .sig): format and how they map onto the DS game

The official Android release (`com.sega.ssasrsa`, Sumo) keeps its 3D models in `assets/packres.png`, a stored D0 pack
(`runtime/src/apk.c` indexes it; `scripts/analysis/apk_packres.py list|extract` from Python). It holds
`tracks/<theme>_<course>[_low].sif|sig` and `racers/<name>.sif|sig`. These are **Sumo Forest** files, the format of
the renderer the Android port added. Everything below was decompiled from `libssasrsa.so` (GLES1, soft-float, with
symbols) and checked on the files.

Tools:
- `scripts/apkgfx/forest.py info <sif>` prints a report. `obj <sif> <outdir> [--tree N] [--lod K] [--all-lods] [--skip NAME]`
  exports OBJ/MTL with PNG textures.
- `scripts/apkgfx/preview.py <obj> <png> [--views K --size N --yaw --pitch]` is a Pillow-only textured
  software render, for checking an export without a 3D viewer.
- Ghidra: project `ghidra/SSASRSA` (the .so imported with `-loader ElfLoader`). `scripts/ghidra/Decomp.java <out> <addr...>`
  decompiles by address. Ghidra address = `extract/apk_analysis/symbols.txt` address + 0x10000.
  `scripts/ghidra/DecompByName.java <out> <substr|=Name...>` decompiles by name.

## Files
- **.sif** is the structure. It may be wrapped as `'COMP' u32 size` + a zlib stream (all tracks are). After that it is a
  Siff chunk stream: `{char tag[4]; u32 size; u32 used; u32 0x44332211}` with the payload at +16.
  - `FORE` is `Siff::Forest::Header {u32 count; {u32 hash, names*, forest*, sig_off}[count]}`. `RELO` relocates
    only those pointers (payload-relative).
  - Tracks also have `PVD4`: the visibility lists (see Visibility).
- **.sig** holds raw GPU data: u16 index buffers, vertex buffers and DDS textures. Forest *i*'s GPU offsets
  count from `sig + sig_off[i]`.
- **Every pointer inside a forest is an offset from that forest's start.** The game relocates them while loading; the tools
  just add the base.

## Structures (offsets in bytes)
**SuRenderForest:** `+0` nTrees, `+4` trees[] · `+8` nTexRes, `+0xC` texres[] · `+0x10/+0x14` 12-byte entries
(pointer at +8) · `+0x18/+0x1C` textures · `+0x20` **blind data** (see Tracks).

**SuRenderTree:**
- Pose and branches: `+0` blind · `+8` nBranches, `+0xC` branches[] · default pose `+0x10` T[], `+0x14` R[]
  (quaternion xyzw), `+0x18` S[] (one vec4 each per branch); local = T·R·S, world = parent·local.
- Animation and attachments: `+0x1C` nTexTransforms · `+0x20/+0x24` collision meshes · `+0x28/+0x2C` lights ·
  `+0x30` u16 cameras, `+0x32` u16 flags (1 = has LODs), `+0x34` cameras · `+0x38/+0x3C` emitters ·
  `+0x40/+0x44` curves · `+0x48` default texture transforms (20 bytes each, see Animation) · `+0x4C/+0x50` anims {anim* (forest-relative), ptr,
  name hash} · `+0x54/+0x58` float properties (count P, used by the anim flag area below).

## Animation (decoded 2026-12-21; reference `scripts/apkgfx/anim.py`, runtime `forest.c`)
- Who plays what: `VisManager::CreateInstances` gives every tree that has an anim with hash **0xF7050A5B** an
  `SuInstanceAnimator` playing it at speed 1, looping. `SuInstanceAnimator::Update(dt)`: time += dt·speed,
  time -= numFrames when past the end. dt = the unpaused logic updates since the last render
  (`update()` → `SuApplication::PreRender` → `STRacing::PreRender` → `STTrack::PreRenderTrack` →
  `VisManager::UpdateInstances`); logic runs at a fixed **60 Hz** (`calcLogicUpdateFraction`: 60.0). So: one anim
  frame per 60 Hz logic tick, pauses not counted, from track load.
- Track trees use only type **1 SuCubicAnimation16** (130 anims) and **4 SuCubicAnimation16Reduced2** (76).
  Header (the file memory is the object; word 0 = type until the ctor writes the vtable): `+4` numFrames,
  `+8` nBones (= branch count), `+0xC` nTex (animated texture transforms), `+0x14` coefficient block
  (forest-relative). Many type-1 anims move no bone, only texture transforms (UV scrolling: not decoded yet).
- Flags: one nibble per bone, bit 0 T, 1 R, 2 S, 3 a stream without coefficients (visibility, not used for the
  pose); then one nibble per texture transform (bit 0 offset, 1 angle, 2 scale). Flag words: type 1 after a per-bone
  table {u32 stream offset, u32 coefficient index (16-byte units)} at `+0x18`; type 4 directly at `+0x18`. Streams
  follow the flag area of `(P + (nTex + nBones)·4 + 31) / 32` words.
- Order (`HandleGetPose`, both types): every bone's streams (T R S V) and coefficients (T R S) in sequence, then every
  texture transform's (T R S). The type-1 table is for random access and agrees with that walk (checked at load).
- Stream: u16 loop length, u16 n, u16 keys[n] (segment end frames). Frame f = int(time) mod loop; segment i from
  `CommonFindFrameIndex<u16>`: n <= 4 the first key > f (else n-1); n > 4 a guess g = f·n / key[n-1], then a scan
  forward from g (f >= key[g]: first key > f, else n-1) or back (first i <= g, going down, with key[i-1] <= f,
  else 0). Same as the first key > f when keys ascend, but some texture channels repeat their keys (Turbine Loop:
  1000 1006 1000 1006 …): only the exact search reads them as the game does. prev = key[i-1] or 0,
  u = (f - prev + frac(time)) / (key[i] - prev).
- Type 1: per segment and component 4 floats a b c d, v = a·u³ + b·u² + c·u + d; T and S 48 bytes per segment,
  R 64. A bone's channels are consecutive (T, R, S) in both the streams and the coefficients.
- Type 4: no table, bones packed in order. Per channel n segments of [d, c, b] plus one end point:
  v = d + c·u + b·u² + (next d - d - c - b)·u³ (T/S 3 floats each = n·36+12 bytes, R 4 = (3n+1)·16 bytes).
- Rotations are quaternions (xyzw), normalised after evaluation (`SuQuaternion::Normalise`). Unanimated channels
  take the tree's default pose.
- **Texture transforms** (SuTextureTransform, 20 bytes: u, v offset, angle (radians), u, v scale; tree `+0x1C` count,
  `+0x48` defaults; anim nTex = the tree's count). Channels T = u v (2 floats), R = angle (1), S = u v scale (2);
  type 1: 32/16/32 bytes per segment, type 4: (3n+1)·8/4/8 bytes. `SuRenderTree::CalculateTextureTransforms` makes a
  column-major GL texture matrix (c, s = cos, sin angle): m0 = su·c, m1 = -su·s, m4 = sv·s, m5 = sv·c,
  m12 = 0.5 + c(u-0.5) - s(v-0.5) - sv·s, m13 = 0.5 - s(u-0.5) - c(v-0.5) - sv·c, m10 = m15 = 1 (at rest u' = u + u0,
  v' = v - v0). `SuRenderMaterial::Set` loads matrix [primitive `+0x60` byte 0] into GL_TEXTURE (0xFF = identity).
  Instances without an animation use the defaults (some are fixed offsets). Seen: UV scrolling (water, conveyor and
  screen strips) and stepped atlas flipbooks (Jet Set Radio: v steps of 0.25 held for 20 frames); offset only. Checked: every channel continuous across its keys (one deliberate jump in Whale
  Lagoon's splash at the loop end); C and Python poses agree to float precision.

**SuBranch:** u16 parent (0xFFFF = root), first child, next sibling, flags · `+8` hash · `+0xC` name* · `+0x10` blind.
- **Flag 8 = mesh branch**, with `+0x14` mesh*.
- **Flag 0x10 = LOD branch**, with `+0x14` count and `+0x18` entries `{f32 max distance, mesh* or 0, u16 subtree root or 0xFFFF}`.
  The game picks by camera distance to the branch OBB (`SuLodBranch::GetCurrentLod`); the last entry's distance
  is FLT_MAX.
- **Flag 0x20 = LOD subtree root.** It is outside the child/sibling chain and is drawn only when a LOD entry picks it
  (Sonic: `wheels_HD` at LOD 0; `SO_CAR_LD2` and `SO_CAR_LD3` = whole far cars). `forest.py --lod K` applies this.

**SuRenderMesh:** `+0x10` nPrims, `+0x14` prims[] · skin: `+0x18` nBones, `+0x1C` bone → branch map, `+0x20`
inverse bind matrices.

**SuRenderPrimitive:** OBB (matrix +0, centre +0x40, extents +0x50) · `+0x60` properties · `+0x88` material ·
`+0x8C` index count · `+0x90` u16 indices (sig) · `+0x98` vertex stream. Drawn as GL_TRIANGLES, GL_UNSIGNED_SHORT.

**SuRenderVertexStream:** `+8` u16 stride · `+0xC` count · `+0x10` data (sig) · `+0x2C` flags.
- Layout is float3 position, then float3 normal (flag 2), RGBA8 colour (flag 8), float2 UV (flag 0x10).
- **0x200 = skinned.** Positions (and normals) are in the .sif at `+0x14` with stride 0x10 (0x20 with normals). Weights
  are at `+0x18` and bone indices at `+0x1C`. The sig buffer then holds only colour and UV, and the CPU skins it
  (`compute_skinning_p_ref`). The bind pose is the stored positions as they are (verified on Sonic and Super Sonic).
- Seen: 0x13 (stride 32), 0x1B (36), 0x21B (12).

**SuRenderMaterial** (`SuRenderMaterial::Set`, Ghidra 0x1aff0c; `forest.py` Material):
- `+4` flags: 0x10 = **self-illuminated** (lighting off; colour = material colour × vertex colour). Otherwise it is lit
  with the fixed-function lights (`SuRenderPrimitive::SetupHWLights`); tracks are drawn unlit, see "Camera facing and lit materials".
- `+0x10` mode:
  - 0 opaque.
  - 1 alpha test ≥ 0.5.
  - 2 blend (SRC_ALPHA, ONE_MINUS_SRC_ALPHA).
  - 3 multiply (DST_COLOR, ZERO).
  - 4 additive (SRC_ALPHA, ONE).
- Modes 2-4 turn depth writes off and alpha-test at `+0x14` (float, 0.04 in every file seen). A vertex stream with
  flag 0x100 turns mode 0 into 2. The instance render state (+0x70 bits 4-6) can override the mode (fades).
- `+0x18` == 2: **no face culling**.
- `+0x1C` colour 0xRRGGBBAA; alpha is also multiplied by the instance alpha (+0x70 bits 7-14, 128 = 1.0).
- `+0x20` nTextures, `+0x24` SuRenderTexture[] `{u8 flags (bits 0-1 S wrap, bits 2-3 T wrap: 0 clamp, 1 repeat;
  seen 0x85 both repeat, 0x84 S clamp + T repeat = road strips, 0x80 both clamp), …, +4 resource*}`.
  Only the first texture is bound (GLES1, one unit).
- Primitive `+0x60` (PrimitiveProperties) byte 0: texture matrix index into the instance's texture matrices
  (0xFF = identity; see Animation, texture transforms).
- Seen: Icicle Valley 123 opaque, 50 blend, 2 alpha test, 23 two-sided; Sonic's car body is two-sided.

**SuRenderTextureResource (0x14):** {name*, GL id, w/h bitfield, size, DDS* (sig)}.
- The DDS is uncompressed: magic, then a 124-byte header (height +0xC, width +0x10, mips +0x1C, bpp +0x58).
- **The bytes are RGBA in memory order**: the game uploads them as GL_RGBA (or GL_RGB for 24 bpp). The DDS channel
  masks claim BGRA and are wrong; ignore them. Full mip chains are stored.

## Racers
- `racers/<name>.sif` has three trees: 0 = kart + driver (`lod_static` car, `lod_skin` driver with about 13 bones,
  wheels), 1 = the driver standing (Super Sonic etc., about 21 bones), 2 = an effect (star flash).
- Sonic: LOD 0/1/2 = 930/506/369 triangles; textures up to 256².
- Animation: the DS joints drive the APK mesh (see "Runtime: racers").

## Tracks
**Coordinates are DS world space.** APK render vertices are DS fx32 world positions / 4096, with no transform. About
half the DS collision vertices (`tc`, the rest are walls with no render mesh) sit within 0.5 units of an APK render
vertex on 18 of 19 tracks. Check: `scripts/apkgfx/colcmp.py [name...]`.

The forest blind data (forest `+0x20`) is `{u32 n; {u32 hash, u32 hash, u32 offset}[n]}`, offsets from the forest
start. It holds the **same nav block** as the DS `tc` (header word 0 = 24), a collision grid (48x48, the
same cells; `STTrack::Create`, `TrackCollisionFixup`) and a third blob. Blob order varies per file.

**APK → DS track map** (nav point count; the 5 marked ≈ differ by 1-5 points but the geometry still matches):

| APK | DS | | APK | DS |
|---|---|---|---|---|
| billyhatcher_iciclevalley | BH_easy | | jetsetradio_shibuyadowntown | JSRF_easy |
| billyhatcher_lavalair ≈ | BH_Hard | | jetsetradio_highwayzero | JSRF_hard |
| casinopark_bingoparty ≈ | CP_Hard | | samba_sunshinetour | SDA_easy |
| finalfortress_turbineloop | ff_easy | | samba_jumpparade | SDA_medium |
| finalfortress_thunderdeck | FF_hard | | samba_rockycoaster | SDA_hard |
| houseofthedead_sewerscrapes ≈ | HOTD_Medium | | seasidehill_oceanruin ≈ | SSH_easy |
| houseofthedead_deadlyroute | HOTD_hard | | seasidehill_whalelagoon | SSH_medium (*) |
| supermonkeyball_treetops | SMB_easy | | supermonkeyball_monkeytarget ≈ | SMB_hard |
| arena_houseofthedead | HOTD_arena | | arena_seasidehill | SeasideHill_arena |
| arena_supermonkeyball | Monkey_Arena | | | |

- **The APK has no models for 8 DS courses:** BH_medium, CP_easy, CP_Medium (Roulette Road), FF_medium, HOTD_Easy,
  JSRF_medium, SMB_medium, SSH_Hard. Those stay DS.
- (*) In Whale Lagoon, part of the root mesh sits about (−7.7, −5.4, −3.9) from the DS collision; the rest matches exactly.
  Sumo nudged geometry there, so expect a few units of float or sink on that part with DS physics.
- **Deadly Route (HOTD_hard) uses `houseofthedead_deadlyroute_low`** (2026-12-23). Sumo reshaped the full model's course:
  from the start line to the stairs its road climbs an 86 unit hill that is flat on the DS, and its own nav line does the
  same (y 82 against 0). It is a real layout difference, not a parse, animation or LOD fault. DS cars drove under it (ground
  over the car, then the lab below seen through back faces). The `_low` model keeps the DS road height all lap.
- Road height check: `scripts/apkgfx/roadcmp.py <apk> <DS> [v]`. **Sewer Scrapes (HOTD_Medium) uses `_low` too**:
  the full model is up to about 40 units off the DS road, `_low` nowhere. **Sunshine Tour (SDA_easy) uses `_low` too**: the full
  piano road (nav 117-125) buries the car. All three stay wrong with their full models even with the visibility lists
  (checked). **Whale Lagoon** (SSH_medium) hid the car in the whale corkscrew with both models: not a layout difference but
  the coarse copy of the road drawn over the detailed one, fixed by the visibility lists (below), full model kept.
  **Monkey Target** is fine, its offsets are false (blended road). Pictures: `build/apkgfx/low_compare`. Ocean Ruin, Bingo Party and Highway Zero also report big offsets, not examined.
- `_low` variants are the Android low-spec set. They match the same DS track, with smaller textures and simpler meshes.
- A track has about 3 section trees (`g_section*`, `lodGroup*` LOD branches, props such as `SNOWY*`). The root
  `g_track_root_0` holds the sky dome and sea. Icicle Valley = 15k triangles (25k vertices) across the 3 trees.
  DS sections (`se`, chunk visibility per collision section) are another split; mapping DS section → APK branch
  is still to do (by bounds, or the PVD4 chunk).

## Visibility (PVD4, decoded 2026-12-23; reference `scripts/apkgfx/pvs.py`)
Course pieces exist **twice** in the model: detailed, and a coarse copy for seeing them from far away. The PVD4 chunk says
what is drawn from where; drawing everything puts coarse copies over the detailed road (Whale Lagoon's corkscrew, dark
slabs on Treetops, a wall in front of Shibuya's shops). From `VisManager` (Ghidra 0x168958-0x16ae08), `RenderPVSInstance`.
- Header (offsets from the chunk data): u32 nstatic, nskip, nanim, ninst · `+0x10` lists · `+0x14` instance trees (hash
  of the tree's first branch) · `+0x18` nvol, `+0x1C` volumes · `+0x20/+0x24` item volumes (count, offset; not used here).
  Empty in Bingo Party, Rocky Coaster, Ocean Ruin, Monkey Target (both versions): everything is drawn.
- Volume, 0x50 bytes: 4x4 matrix (columns = axes, centre at +0x30), half extents +0x40. Inside: |axis . (p - centre)| <= extent.
- Lists: 4 u32 per volume, entry 0 = no volume. `[0]` course: s16 instance step (-0x8000 ends), then for each of its mesh
  branches s16 primitive steps ending with -0x8000. Steps go **both ways** (drawing order). `[2]` animated trees: u16
  pairs (hidden, drawn), 0xFFFF ends. nskip = sky dome, drawn apart; instances after nanim are always drawn.
- Choice (`STRacing::PreRender`): the volume the camera is in, searched outwards from the last one; else the player's; else
  the last one stays.
- Runtime: `forest.c` `parse_pvs` (one bit set per volume) and `sasr_forest_volume`; `hq_track.c` `pick_volume` (falls back
  to the camera's target instead of the player) -> `SasrGxNative.volume`; `hq_draw.c` skips the rest. Debug `-exp
  0x40000000` (decimal 1073741824) = draw everything.

## Runtime (tracks done 2026-12-21)
1. Loader: `runtime/src/forest.c` (`sasr/forest.h`) on `sasr_apk_pack_find` + `runtime/src/inflate.c`. Vertices baked to
   world space (default pose), primitives keep material state, LOD switches keep their per-entry distances.
2. Track: `runtime/src/hle/hq_track.c`. When `hq.tracks` is on and `/Tracks/<dir>/` has an APK match, the chunk instances
   (`FUN_020395e0` via the scene loop `FUN_01fff010`, `runtime/src/hle/fidelity.c`) still run (game-visible GX state is
   unchanged) but their polygons are tagged `GXP_REPLACED`; one `SasrGxNative` marker carries the camera
   (NNS glb camera 0x027E00F0, maps world/8 to view) and the projection/viewport captured after the first chunk draw.
   `platform/gl/hq_draw.c` draws the model: opaque before the DS batches, blended before the first translucent DS batch.
   W-buffered lists: APK depth is linear `w - 2*wref` with the same wref as the DS polygons.
3. DS props the APK model contains (done, `hq_track.c`): the APK course is the DS layout remade, so most DS props
   (`pNd`, owned by vtable 0x02104788 objects) are in it. Each is measured once at its first draw (vertices captured
   from GX, world space) and its polygons tagged `GXP_REPLACED_PROP`:
   - by name: DS model node hashes (`pNd` +0x438) are STHash of the node names, and the APK kept many props under the
     same branch name (SNOWY1-4, DS_BALL#, ring#, chand#, GUNS, ...; 139 DS nodes match). The APK's own branch +8
     hash is a different function: hash the name string;
   - distant scenery (`do_d`, owned by STTrack) and props >= 20000 units (Turbine Loop's sky): the APK has a backdrop;
   - the race's sky dome (instance owner = race object + 8, not STTrack): hidden when the model has a dome (`has_sky`; all but Highway Zero).
     It is drawn at half the race view's w, so it stood in front of parts of the APK sky and hid the racers' drop shadows;
   - geometry: surface distance (solid), yaw-free match against blended APK geometry (DS billboards face the camera,
     APK ones are fixed quads), or box overlap with APK named objects (animated props);
   - animated props the remake modelled anew (Turbine Loop's robot arms, Eggman hologram, turrets; Lava Lair's jaw):
     >= 60% of the points on the APK's static surfaces or inside the boxes its moving objects sweep over their
     animation (and >= 25% in those boxes). True duplicates 0.62-0.99, wrong-model tests at most 0.20.
   Branch names: `g_*`, `lodGroup#`, `lod#`, `group#` are exporter containers; any other name is an object
   (Anim_Tree_#, TURRET#, CLAW_#, chand#, ...). Kept: props the APK lacks (flames, light quads) and tiny props.
3b. Ocean Ruin's loop: Sumo's (full and `_low`) stands up to 167 units inside the DS one; `bend_loop` moves the model's vertices near it at load
   (table: APK nav point -> DS nav line, full within 500 units, none beyond 1100). Checked for all 19 by the distance from the DS nav line to the
   nearest surface, DS against APK: elsewhere at most 52 units, at Jump Parade's jump (nav 228-229) and Bingo Party (164: 36), nothing visible.
4. Materials: modes above (done), texture matrices (done, 4c), camera facing and lit materials (done, below).
4b. Branch animation (done, see Animation): `forest.c` keeps one node per branch of each animated tree (default local
   pose, default world and its inverse, channel offsets checked at load); prims under a moving branch carry its node.
   `sasr_forest_pose(ticks)` gives delta = animated world · default world⁻¹ per node; `hq_draw.c` draws those prims
   with delta × the scene matrix (static VBO untouched) and culls/sorts at the moved centre. Clock: `hq_track.c`
   counts the DS logic steps (frame tick counter 0x021141E8, also a fixed 60 Hz step) while the race object's
   pause byte (+0x78C) is clear, from model load; the marker carries it (`SasrGxNative.anim_ticks`).
4c. Texture transforms (done): `forest.c` keeps a tree's transforms that are not the identity or that animate
   (`SasrFoUvx`, defaults + channel offsets), primitives carry theirs (`SasrFoPrim.uvx`); `sasr_forest_uv(ticks)`
   gives a 2x3 UV matrix each, `hq_draw.c` evaluates them once per tick and sets u_uvs/u_uvt per primitive (vertex
   shader). 16 tracks: 247 primitives, 220 of them animated; C equals the Python decoder (≤ 5e-6).
5. Racers (done, see "Runtime: racers").

## Camera facing and lit materials (2026-12-23)
- **Camera facing** (`SuRenderInstance::DoCamFacing`): branch `flags & 3 == 1` keeps its position and scale and takes the
  camera's axes (X right, Y up, Z back). Used only by Icicle Valley `SNOWY1-4` and `PINATA` in Sunshine Tour `_low`, whose
  card lies across local X (`SasrFoFace.side`: X = -back, Z = right, matches the DS picture). Type 2 (axis-locked) exists in
  the code but no used track has it. `forest.c` `add_face`/`sasr_forest_face`; `hq_draw.c` recomputes them per draw, so
  the in-between 120 fps pictures get their own.
- **Lit materials**: `STTrack::Render` ends in `STMatCentricRender::EndRender_Internal`: GL lighting off, GL_COLOR_MATERIAL
  on, so vertex colours replace the material colour, and no track file has lights (only `racers/carlights.sif`). `forest.c`
  therefore ignores the material colour on tracks when the stream has vertex colours. Racers use the DS lights.

## Runtime: racers (2026-12-23)
The APK kept the DS node names (STHash), rest pose and world units, so an APK racer is skinned to the **DS nodes with the
game's own joint matrices**. No APK animation is decoded.
- `forest.c` `sasr_forest_load_racer(base, tree)` keeps skin weights and branches (tree 0 = racer, 1 = All-Star form);
  `sasr_forest_bind` maps branches to DS nodes. A branch the DS rig lacks follows the nearest matched branch above it, or,
  with none above, the nearest below (Pelvis, Waist, Billy's Chassis): the DS root stays on the ground, so binding those
  to the root stretches their vertices into a spike.
- `hle/hq_racer.c`: signature table of DS models (3 header words at +0x10, list size at +0x4B8); unknown or modded models
  stay DS. After the DS draw the LOD 0 joints run once more as a hidden "side" GX sequence, and the matrix stack and the DS
  lights go into a `SASR_GXN_RACER` native draw. The 120 fps replay runs the side sequence half way too.
  At DS LOD 1/2 the game's pose function 0x020032BC is called for LOD 0 with everything it writes saved and restored
  (also `g_sasr_poll`, and racer+0x75C, through which joint callback 0x0202B8AD places boost flames).
  Rule: state hashes must equal `-hq 0`.
- `SasrGxPoly.rep` marks the DS polygons a native replaces; they are skipped only if that native is really drawn.
- `platform/gl/hq_racer_draw.c`: GPU skinning (31 nodes, 93 vec4), DS lights per vertex, LIGHTING LOW/HIGH, ghost alpha,
  fog per racer. Debug: `-exp 0x20000000` = no APK racers.
- Stay DS: All-Star forms of Billy, Samba, Tails (other rigs); Crazy Taxi has none in the DS files. Shiny-mode shadow
  volumes still come from the DS mesh. AiAi's All-Star ball is magenta because its APK material is (0xFF00FF5C).
