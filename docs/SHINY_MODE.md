# Shiny mode (started 2026-12-22, user request)

Optional graphics mode, off by default, independent of LIGHTING (works with OFF, LOW and HIGH): real stencil
shadows for the racers and some track landmarks, a shadow map for trees and objects (2026-12-23), sun highlights and pixellated reflections on the vehicles.

**Separate settings** (user, 2026-12-22: one toggle for everything would clash with preferences). OPTIONS > VIDEO SETTINGS:

| Row | Setting | Bit in `g_sasr_shiny` |
|---|---|---|
| RACER SHADOWS (DS / REAL) | `video.shadow_racers` | 1 |
| TRACK SHADOWS (landmarks, trees, fences, objects) | `video.shadow_track` | 2 |
| REFLECTIONS (and highlights) | `video.reflections` | 4 |
| REFL. FILTER (smooth instead of blocks; needs REFLECTIONS) | `video.refl_filter` | 8 |

Host: `-shiny N` (sum of the bits), F9 steps through off, 1, 3, 7, 15 and re-reads the data files, `-lightdir DIR`. Android:
`debug.sasr.shiny=N`. A part that is off captures and draws nothing.

## How it works
| Part | File |
|---|---|
| Mesh capture: view-space polygons of marked models, from the GX command stream | `runtime/src/gx.c` (`sasr_gx_mesh_*`), `sasr/gx.h` |
| What to capture, materials, track data | `runtime/src/hle/shiny.c`, `sasr/shiny.h` |
| Drawing | `platform/gl/shiny_draw.c`; called from `draw_3d` in `gl_renderer.c` |

- **Shadows:** one silhouette volume per racer, z-fail stencil, then one multiply where the stencil is not 0. A volume
  ends just under the plane of the game's own shadow blob, which is then not drawn. A racer gets no shadow from
  other racers (their pixels are cleared), but does get the landmarks'.
- **Landmarks:** `cast` lines pick spheres of the track; polygons in them that rise 40 units over the ground cast.
- **Trees and objects (shadow map, `shiny_map`):** drawn from the sun into a 1024x1024 map (r, g = the first caster's depth, b, a = where the
  last shadow ends) with their textures' holes, 1700 world units each way around a point ahead of the camera, its texels fixed in the world. Then
  the opaque scene is drawn again over itself (depth EQUAL), multiplied by the shadow where the volumes'
  stencil is 0, so everything is darkened once.
  - Casters: props, item boxes, thrown items and hazards by the class of their owner (`casts()` in `hle/shiny.c`; size 6..1500), a Mario
    Kart pack's object chunk (`TOB`), and upright polygons with see-through textures in the course itself (trees, fences, chains).
    Steady from frame to frame (2026-12-24), each of these flickered:
    - The texel grid is placed with the camera matrix's true inverse (its transpose is most of a texel off far from the origin,
      differently in every frame of a turn).
    - Pictures turned to the camera are turned to the sun by what they are (`SasrGxMeshPoly.card`), never by their angle: DS props by
      the node mask at model +0x434 (bit n = the part drawn after MTX_RESTORE n), a pack's objects by a mark in the MTX_POP that ends
      them (`SASR_GX_POP_CARD`), course chunks never. The game turns them by the camera of the frame *before*, so in a bend they are
      degrees off the screen's axis: `card_to_sun` reads the axis off the picture and turns about the matrix's origin.
    - One pixel of a road seen from low down covers many texels: the shadow is averaged over 4 samples along the longer screen
      derivative (`SHADOW_TAPS`; one sample without derivatives) and multiplied in, instead of a yes or no in the stencil. Only where it is
      needed: near the camera one look-up per pixel is as steady, and the averaging is what costs the Shield. `shiny_far` gives the
      height of the picture from which a triangle's pixels cover more than `NEAR_TEXELS`; it is drawn by the near program below that
      line and by the far one above it (scissor, in eighths of the picture). The APK track does it per
      cluster, by the plane it lies in (`draw_reached`).
    - The game leaves out what is outside the picture although its shadow lies in it. The renderer keeps such casters from the list
      before (`keep_casters`, by instance: `SASR_MESH_ID`), in the map's world axes; missing *inside* the picture = gone. Objects
      are moved along to where they are now: at the end of the scene `sasr_shiny_scene_end` reads place, turn and size of every shown
      object that casts from the scene's lists, drawn or not (`SasrGxFrame.mplace`; blended for in-between pictures), and `carry`
      moves the polygons last seen by the difference; pictures turned to the sun only shift. Hidden or removed there = gone. Its
      animation stands still meanwhile, and what was never in the picture has no shape to cast yet.
      Drawing more in the game instead changes the race (what is drawn feeds back).
    - The map holds the nearest caster and the farthest end of a shadow (two passes): with the nearest one's end only, a flag high up
      took away the shadow of the roof under it, on and off as the flag came and went.
    Edges of the road under 40 units high (its slope taken off, `stands()`) do not cast. Glows and translucent polygons neither.
  - Upright caster polygons (`GXP_CASTER`) take no shadow from the map; tree pictures that turn to the camera are turned to the sun.
  - **Only polygons a shadow can reach are drawn again** (`shiny_reaches`: 32x32 cells of the map with the depths they shadow; the APK
    track in clusters of 256 units). Reason: the Shield's GPU shares the memory with the CPU. The whole scene again made *all*
    code of the game thread 14% slower although it did no work itself; do not look for such a cost in the profile's top functions.
- **Shine:** the last 3D picture is reduced to a 32x32 sphere map with DS 5-bit colours, the sun glint in its alpha. The shiny
  polygons are drawn again over themselves with it. The lookup is made once per block of a grid fixed in model
  space, so blocks stay on the car. GPUs without shader derivatives get a smooth lookup.
  With REFL. FILTER: one lookup per screen pixel, linear sampling, no 5-bit rounding.
- It only needs depth and the racers' models, so it also works over the official APK's tracks and expansion tracks.
- It never writes game memory: state hashes are the same on and off.

## Data (`data/lights/`, packed in the APK; `<ROM folder>/lights/` on a device overrides)
`shiny.txt` = defaults for every track; `shiny_<track folder, lower case>.txt` = one track's changes. Lines: `sun X Y Z`,
`suncolor`, `shadow R G B`, `reflect K`, `material CLASS HASH...`, `cast X Y Z R GROUND` (world units). Format: `sasr/shiny.h`.
- `scripts/shiny_materials.py` writes the material table (texture name -> paint/chrome/metal/glass); `--check` tests it.
- `scripts/shiny_casters.py TRACK|all [--dir DIR] [--write]` finds gates, arches and bridges. **Look at the result in the game**:
  Billy Hatcher's ice caves gave loose shards and the casino tracks are self-lit night scenes, so both have no file.

**Expansion tracks:** racer shadows and shine need nothing. For landmarks run the finder with `--dir <pack>/Tracks` once
the track's geometry is final, then check it in the game (not done for any pack track yet).

## Limits
- A landmark's shadow ends on one flat height: sloped roads are skipped by the finder. Tunnels and long roofs do not cast.
- Solid scenery of the course that is not a landmark casts nothing (walls, rocks, houses). With the APK track models the casters are still the DS ones.
- The default sun is high: many trees' shadows fall behind the wall beside the road. `scripts/shiny_sun.py all --write [--tracks PACK/Tracks]` tries
  36 directions at 35-50 degrees by the rules of the shadow map and writes the `sun` that shades the most places along the road (at most about
  a third: beyond that it is a dark road, `mk_ridge`). Kept at the default where it gains under 2 points (few trees). 2026-12-23: Curien
  Mansion 11 -> 33 % of the road, Samba hard 11 -> 23, Monkey Ball easy 18 -> 29. The racers' shadows follow the same sun. A sun in the painted sky
  is not considered.

## Cost
**2026-12-24, after the flicker fixes** (Ocean Ruin `SSH_easy`, Shield 720p, frames 4800-7200, one run each, runs differ by up to 1 fps):
| | Off | TRACK SHADOWS | + racer shadows |
|---|---|---|---|
| DS track: before the fixes / all pixels averaged / near and far apart | 59.8 | 58.1 / 52.0 / 55.2 | 56.7 / 51.9 / 54.4-54.9 |
| APK track models: before the fixes / near and far apart | 59.8 | 59.6 / 57.3 | 58.6 / 55.6 |

APK track, parts: no averaging at all 58.6, map in one pass too 58.8, nothing drawn again 59.7. So what is left is the averaging of the
far road, not the map. Thor and Odin 3: 59.8 with both.

**2026-12-23, with the shadow map** (autopilot race frames 4800-7200):
| | Racer shadows only | + TRACK SHADOWS | All parts |
|---|---|---|---|
| Shield, Seaside Hill medium (DS track) | 57.3 fps | 54.3-56.0; 52.9 / 53.6 with the lower suns (all off: 56.4 / 56.9) | 54.9 (one run, old sun) |
| Shield, `bh_easy` with APK track models | 54.2-54.7 | 48.1 | |
| Thor; Odin 3 (Mario Kart pack); also with LIGHTING HIGH + BLOOM | 60 (Thor) | 60 | 60 |

With the APK models the Shield's GPU is full: without the second draw 51.8 fps, without the map 53.5. On DS tracks with
LIGHTING LOW + NIGHT + BLOOM too it ran at 45.6 (before `shiny_reaches`).

**2026-12-22, before it** (Seaside Hill, 1200 race frames, `build/shiny/devrun.sh`):

| Shield 720p, parts on | Frame ms | Emulation ms |
|---|---|---|
| none | 17.24 (58.0 fps) | 14.52 |
| racer shadows | 17.44 | 14.88 |
| track shadows | 17.16 | 14.92 |
| reflections | 17.12 | 14.96 |
| all | 17.39 (57.5 fps) | 15.14 |

Differences of about 0.3 ms per frame are run-to-run noise. Thor 1080p, everything on: 60 fps, about +0.15 ms emulation, +0.3 ms GL.
Not measured: RG Slide (Mali).
