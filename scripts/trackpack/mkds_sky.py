"""Mario Kart DS skies (course_model_V.nsbmd) as SASR skydome files.

MKDS draws the sky model first, with the race camera and the course's own scale (DrawRaceWorld 0x02062078), so it
stands still in the world. SASR's dome (SkyDomePreRender 0x02031D88) is carried along by the camera (view distance
52000). The ".trk" line "sky" gives the port the model's scale, and hle_sky_place (track_registry.c) moves it against
the camera by the same factor: the picture MKDS shows. Depth is compared with the track's (W buffer), as in MKDS: GBA
Bowser Castle 2 has a wall of the course behind arches of the sky. So the scale is 1 unless the model is too big."""
import math
import struct

import mkds_anim
import mmkr_convert as m
from mmkr_convert import add, mul

BACKDROP = 22000            # half the size of the box behind everything: its corners stay in view from all over the track
FARTHEST = 21500            # the largest sky that fits in
DOME = 600                  # the game draws its domes this many times their size (0x02030384)
WHITE = (31, 31, 31)
DEPTH_EQUAL, FOG = 1 << 14, 1 << 15


def background(sections):
    """The colour MKDS clears the screen to, which is also its fog's (STAG)."""
    return struct.unpack_from('<H', sections[b'STAG'], 16)[0] & 0x7FFF


def box(size, colour, mat):
    """Backdrop all around: what the sky model leaves open shows the clear colour."""
    c = [((1 if i & 1 else -1) * size, (1 if i & 2 else -1) * size, (1 if i & 4 else -1) * size) for i in range(8)]
    quads = ((0, 1, 3, 2), (4, 5, 7, 6), (0, 1, 5, 4), (2, 3, 7, 6), (0, 2, 6, 4), (1, 3, 7, 5))
    return dict(mat, poly_attr=0x081F00C0 | DEPTH_EQUAL), [(1, [(c[i], (0, 0), colour) for i in q]) for q in quads]


def parts(model):
    """The model's meshes in draw order with their place -> (material, mesh, 3 axes, position), rows as in p * M + t.
    Cards that MKDS turns to the camera (SBC 7, 8) face the middle of the course instead."""
    code, i, mat, out, stack = model.render, 0, None, [], {}
    here = [(1, 0, 0), (0, 1, 0), (0, 0, 1)], (0, 0, 0)
    turn = lambda v, axes: tuple(sum(v[r] * axes[r][c] for r in range(3)) for c in range(3))
    while code[i] != 1:
        op, kind = code[i], code[i] & 31
        n = {0: 0, 2: 2, 3: 1, 4: 1, 5: 1, 6: 3, 7: 1, 8: 1, 11: 0, 12: 2, 13: 2}[kind]
        stores, loads = (op & 32, op & 64) if kind in (6, 7, 8) else (0, 0)
        a = code[i+1:i+1+n+bool(stores)+bool(loads)]
        i += 1 + len(a)
        if loads:
            here = stack[a[-1]]
        if kind == 3:
            here = stack[a[0]]
        elif kind == 4:
            mat = a[0]
        elif kind == 5:
            out.append((mat, a[0], *here))
        elif kind == 6:
            _, move, rows, size, _ = model.nodes[a[0]]
            axes, at = here
            here = [mul(turn(rows[r], axes), size[r]) for r in range(3)], add(turn(move, axes), at)
        elif kind in (7, 8):
            axes, at = here
            size = [math.hypot(*v) for v in axes]
            r = math.hypot(at[0], at[2])
            z = (-at[0] / r, 0, -at[2] / r) if r > 1 else (0, 0, 1)
            here = [mul((z[2], 0, -z[0]), size[0]), (0, size[1], 0), mul(z, size[2])], at
        if stores:
            stack[a[n]] = here
    return out


def write(folder, scale, out, name, colour):
    """-> (Track.pkg lines, scale) or None if the course has no sky model."""
    path = folder / 'course_model_V.nsbmd'
    if not path.exists():
        return None
    models, textures, palettes = m.nsbmd.load(path)
    model = models[0]
    if not textures:
        tex = folder.with_name(folder.name.replace('.carc.d', 'Tex.carc.d'))
        _, textures, palettes = m.nsbmd.load(tex / 'course_model_V.nsbtx')
    k = scale / DOME
    anims = mkds_anim.load(folder / 'course_model_V', model)
    mats, images, pals = m.materials(model, textures, palettes, 256, solid=True)
    mkds_anim.attach(anims, mats)
    batches = []
    for mi, me, axes, at in parts(model):
        place = lambda p: mul(tuple(sum(p[r] * axes[r][c] for r in range(3)) + 16 * at[c] for c in range(3)), k)
        mat = mats[mi]
        if mat is None:
            raise ValueError('sky texture missing')
        # MKDS's lights don't reach the sky: without vertex colours a material shows its diffuse colour.
        prims = m.mesh_prims(model.meshes[me].dl, model.up_scale * 16, mat['tscale'], (0, 0, 0), mat['dif'])
        prims = [(typ, [(place(p), st, c) for p, st, c in vs]) for typ, vs in prims]
        if prims:
            prims.sort(key=lambda pr: -sum(math.hypot(*v[0]) for v in pr[1]) / len(pr[1]))
            batches.append((dict(mat, poly_attr=mat['poly_attr'] & ~FOG | DEPTH_EQUAL), prims))
    extent = max(abs(c) for _, prims in batches for _, vs in prims for v in vs for c in v[0])
    shrink = min(1.0, FARTHEST / DOME / extent)
    batches = [(mat, [(typ, [(mul(p, shrink), st, c) for p, st, c in vs]) for typ, vs in prims]) for mat, prims in batches]
    far = lambda b: -sum(math.hypot(*v[0]) for _, vs in b[1] for v in vs) / sum(len(vs) for _, vs in b[1])
    batches.sort(key=far)
    blank = dict(tex='Vsolid', pal='Vsolid_pl', w=8, h=8, dl_teximage=0, tscale=(1, 1))
    for mat, _ in batches:
        mat['tex'], mat['pal'] = 'V' + mat['tex'][:14], 'V' + mat['pal'][:14]
    images = [('V' + n[:14], *rest) for n, *rest in images]
    pals = [('V' + n[:14], d) for n, d in pals]
    if not any(n == 'Vsolid' for n, *_ in images):
        images.append(('Vsolid', 3 << 26, bytes(32)))
        pals.append(('Vsolid_pl', b'\xff\x7f' * 16))
    batches.insert(0, box(BACKDROP / DOME, colour, blank))
    dl, remap, _, _ = m.write_tnd(batches)
    (out / 'skyd').write_bytes(m.tc_build.lz11_compress(dl))
    (out / 'skym').write_bytes(remap)
    (out / 'skyt').write_bytes(m.tc_build.lz11_compress(m.write_tt(images, pals)))
    return [f'skydome\tTracks/{name}/skyd', f'skydome_remap\tTracks/{name}/skym', f'skydome_texture\tTracks/{name}/skyt'], shrink
