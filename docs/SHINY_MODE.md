# Shiny mode (started 2026-12-22, user request)

Optional graphics mode, off by default, independent of LIGHTING (works with OFF, LOW and HIGH): real stencil
shadows for the racers and some track landmarks, sun highlights and pixellated reflections on the vehicles.

**Separate settings** (user, 2026-12-22: one toggle for everything would clash with preferences). OPTIONS > VIDEO SETTINGS:

| Row | Setting | Bit in `g_sasr_shiny` |
|---|---|---|
| RACER SHADOWS (DS / REAL) | `video.shadow_racers` | 1 |
| TRACK SHADOWS | `video.shadow_track` | 2 |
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
- Moving scenery and props (trees, trains) cast nothing.

## Cost (2026-12-22, Seaside Hill, 1200 race frames, `build/shiny/devrun.sh`)
| Shield 720p, parts on | Frame ms | Emulation ms |
|---|---|---|
| none | 17.24 (58.0 fps) | 14.52 |
| racer shadows | 17.44 | 14.88 |
| track shadows | 17.16 | 14.92 |
| reflections | 17.12 | 14.96 |
| all | 17.39 (57.5 fps) | 15.14 |

Differences of about 0.3 ms per frame are run-to-run noise. Thor 1080p, everything on: 60 fps, about +0.15 ms emulation, +0.3 ms GL.
Not measured: together with LIGHTING on the Shield, Odin 3, RG Slide (Mali).
