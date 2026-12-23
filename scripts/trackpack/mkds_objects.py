"""Map objects of Mario Kart DS courses (OBJI entries, models in MapObj/): scenery, water, hazards.

A course's objects become one more track chunk (tNd). Its display list is empty: room for the list that the port builds
from the placements before each draw (track_objects.c), then every model once ("piece" = one mesh, word aligned), then
a table. The chunk goes through the game's texture remap like any other. Behaviour follows the decompilation
(github.com/SMarioMan/mkds, addresses USA): kind table 0x0216B268, draw functions, MapObj/grpconf.tbl for the sizes."""
import functools
import math
import struct

import mkds_anim
import mkds_sky
import mmkr_convert as m
from mmkr_convert import FX, mul

MAGIC = 0x4A424F54          # 'TOBJ'
MARK = 0x41C                # tNd header: 'TOBJ', offset of the table in the list (last material entry, never used)
STILL, CARD, WATER, SWAY = range(4)     # track_objects.c
LIMIT = 7.9                 # largest vertex coordinate in a list

# kind -> (model, behaviour). Cards turn about their vertical to the camera (func_020e6cbc).
SCENERY = {
    0x12D: 'BeachTree1', 0x12E: 'BeachTree1', 0x130: 'opa_tree1', 0x131: 'OlgPipe1', 0x132: 'OlgMush1', 0x133: 'of6yoshi1',
    0x135: 'NsCannon1', 0x136: 'mini_dokan', 0x138: 'GardenTree1', 0x13A: 'CrossTree1', 0x13E: 'Bank_Tree1',
    0x13F: 'GardenTree1', 0x141: 'TownTree1', 0x142: 'MarioTree3', 0x143: 'Snow_Tree1', 0x145: 'TownTree1',
    0x146: 'Snow_Tree1', 0x147: 'DeTree1', 0x148: 'DeTree1', 0x149: 'BankEgg1', 0x14B: 'KinoHouse1', 0x14C: 'KinoHouse2',
    0x14D: 'KinoMount1', 0x14E: 'KinoMount2', 0x14F: 'olaTree1c', 0x150: 'osaTree1c', 0x153: 'om6Tree1',
    0x155: 'Of6Tree1', 0x156: 'Of6Tree1',
    0x12F: 'earthen_pipe1', 0x134: 'cow', 0x140: 'chandelier'}
MODELS = {0xD: 'puddle', 0x151: 'picture1', 0x152: 'picture2'}      # turned as placed
LIFT = {0x12F: 13, 0xD: 1.8}        # times the object's height; the puddle's is absolute
# Create*Water: highest and lowest level, radius of the circle A and C drift on, C's angle behind A, frames of a swing, frames held
# high and low, alpha of A and of C's material "waterC"
WATERS = {
    0x1: ('beach', 0x78, 0x62, 0x50, 0x43, 0x7FFF, 0x1F4, 0x96, 0x96, 6, 10),
    0x3: ('town', 0, 0, 0x29, 0x1E, 0x4E20, 0x12C, 0x78, 0x1E, 13, 25),
    0x6: ('yoshi', 0, 0, 0xC8, 0x55, 0x7FFF, 0x1C2, 0x78, 0x1E, 10, 23),
    0x9: ('hyudoro', 0, 0, 0x63, 0x4D, 0x7FFF, 0x1C2, 0x78, 0x1E, 15, 25)}


@functools.cache
def sizes(donors):
    """grpconf.tbl -> {kind: (shape, extents)}: 1 sphere (radius), 2 upright cylinder (radius, height), 4 box."""
    d = (donors / 'mkds/data/MainRace.carc.d/MapObj/grpconf.tbl').read_bytes()
    return {k: (shape, xyz) for k, _, _, _, shape, *xyz in struct.iter_unpack('<H7h', d[:len(d) // 16 * 16])}


def rows(s):
    """OBJI -> (kind, position, rotation in degrees, scale, first parameter)."""
    d = s[b'OBJI']
    for i in range(0, len(d) - 59, 60):
        v = [x / FX for x in struct.unpack_from('<9i', d, i)]
        yield struct.unpack_from('<H', d, i + 36)[0], tuple(v[:3]), tuple(v[3:6]), tuple(v[6:9]), struct.unpack_from('<i', d, i + 40)[0]


def turned(rot, size):
    """Rows of the matrix that scales, then turns about x, y, z (degrees)."""
    out = []
    (cx, sx), (cy, sy), (cz, sz) = ((math.cos(math.radians(a)), math.sin(math.radians(a))) for a in rot)
    for k in range(3):
        x, y, z = (size[k] if j == k else 0 for j in range(3))
        y, z = y*cx - z*sx, y*sx + z*cx
        x, z = x*cy + z*sy, z*cy - x*sy
        out.append((x*cz - y*sz, x*sz + y*cz, z))
    return out


def collect(folder, s):
    """-> [(kind, file, behaviour, position, axes, texture variant, parameters)] in MKDS units, drawing order."""
    out = []
    has = lambda f: (folder / 'MapObj' / (f + '.nsbmd')).exists()
    for n, (kind, pos, rot, size, param) in enumerate(rows(s)):
        flat = [(size[0], 0, 0), (0, size[1], 0), (0, 0, size[2])]
        if kind in SCENERY and has(SCENERY[kind]):
            up = LIFT.get(kind, 0) * size[1]
            out.append((kind, SCENERY[kind], CARD, (pos[0], pos[1] + up, pos[2]), flat, param if kind == 0x134 else 0, ()))
        elif kind in MODELS and has(MODELS[kind]):
            out.append((kind, MODELS[kind], STILL, (pos[0], pos[1] + LIFT.get(kind, 0), pos[2]), turned(rot, size), 0, ()))
        elif kind == 0x157 and has('TownMonte'):        # figures by the road that bounce and lean to and fro
            out.append((kind, 'TownMonte', SWAY, pos, flat, n * 7 % 3, (n * 11 % 54,)))
        elif kind in WATERS:
            name, high, low, a, c, behind, frames, up, down, _, _ = WATERS[kind]
            for part, radius, angle in (('A', a, 0), ('C', c, behind)):
                if has(f'{name}_water{part}'):
                    out.append((kind, f'{name}_water{part}', WATER, (pos[0], (high + low) / 2, pos[2]), flat, 0,
                                (radius, (high - low) / 2, angle, frames, up, down)))
    return out


def walls(objects, donors, sides=6):
    """The trunks as collision walls, MKDS units: only things that stand still and that MKDS gives a cylinder."""
    for kind, _, behaviour, pos, axes, _, _ in objects:
        shape, xyz = sizes(donors).get(kind, (0, ()))
        if behaviour != CARD or shape != 2:
            continue
        r, h = xyz[0] * axes[0][0], xyz[1] * axes[1][1]
        base = pos[1] - LIFT.get(kind, 0) * axes[1][1]
        ring = [(pos[0] + r * math.sin(2*math.pi*k/sides), pos[2] + r * math.cos(2*math.pi*k/sides)) for k in range(sides + 1)]
        for k, ((x0, z0), (x1, z1)) in enumerate(zip(ring, ring[1:])):
            a = 2 * math.pi * (k + 0.5) / sides
            n = (math.sin(a), 0, math.cos(a))
            p, q, t, u = (x0, base - 5, z0), (x1, base - 5, z1), (x1, base + h, z1), (x0, base + h, z0)
            yield (p, q, t), n, 8
            yield (p, t, u), n, 8


def load(folder, file):
    """-> (model, textures, palettes, [texture and palette name per variant])."""
    path = folder / 'MapObj' / (file + '.nsbmd')
    models, textures, palettes = m.nsbmd.load(path)
    model = models[0]
    if 'water' in file:
        alpha = next(w[9 if file.endswith('A') else 10] for w in WATERS.values() if file.startswith(w[0] + '_water'))
        for mt in model.mats:           # InitWaterModels
            if file.endswith('A') or mt.name == 'waterC':
                mt.poly_attr = mt.poly_attr & ~0x1F0000 | alpha << 16
    swaps = mkds_anim.swaps(path.with_suffix('.nsbtp'), model)
    return model, textures, palettes, swaps


def write(objects, folder, scale, images, pals, letters):
    """-> (tNd, tNm) of the objects' chunk; adds their textures to images and pals."""
    batches, models, spans = [], {}, []
    for file in dict.fromkeys(o[1] for o in objects):
        model, textures, palettes, swaps = load(folder, file)
        mats, oimages, opals = m.materials(model, textures, palettes, 16, solid=True)
        if None in mats:
            raise ValueError(f'{file}: missing texture')
        letter = next(letters)
        for mat in mats:
            mat['tex'], mat['pal'] = letter + mat['tex'][1:], letter + mat['pal'][1:]
            if 'water' in file:         # polygon IDs 1 and 2 in MKDS: each sheet covers itself once, C shows over A
                mat['poly_attr'] = mat['poly_attr'] & ~0x3F000000 | (0x31 if file.endswith('A') else 0x32) << 24
        images += [(letter + n[1:], *rest) for n, *rest in oimages]
        pals += [(letter + n[1:], d) for n, d in opals]
        meshes = []
        for mi, me, axes, at in mkds_sky.parts(model):
            mat = mats[mi]
            place = lambda p: tuple(sum(p[r] * axes[r][c] for r in range(3)) + at[c] * 16 for c in range(3))
            prims = m.mesh_prims(model.meshes[me].dl, model.up_scale * 16, mat['tscale'], mat['dif'], mat['amb'])
            meshes.append((mi, mat, [(typ, [(place(p), st, c) for p, st, c in vs]) for typ, vs in prims]))
        reach = max(abs(c) for _, _, prims in meshes for _, vs in prims for v in vs for c in v[0])
        size = 2.0 ** math.ceil(math.log2(max(reach, 1) / LIMIT))
        count = max([len(keys) for _, keys in swaps.values()] or [1])
        variants = []
        for v in range(count):
            first = len(batches)
            for mi, mat, prims in meshes:
                if mi in swaps:
                    keys = swaps[mi][1]
                    mat = mats[keys[min(v, len(keys) - 1)][1]]
                batches.append((mat, [(typ, [(mul(p, 1 / size), st, c) for p, st, c in vs]) for typ, vs in prims]))
            variants.append((first, len(batches)))
        models[file] = len(spans), count, size, reach
        spans += variants
    # room for the list the port builds: 14 words of matrix per object + its pieces
    words = lambda file: max(sum(batch_words(b) for b in batches[a:e]) for a, e in spans[models[file][0]:models[file][0] + models[file][1]])
    room = sum(15 + words(o[1]) for o in objects) + 1
    far = [max(abs(c) for c in o[3]) + models[o[1]][3] * max(math.hypot(*a) for a in o[4]) + (o[6][0] if o[2] == WATER else 0) for o in objects]
    edge = max(far) * scale
    starts = []
    dl, remap, _, _ = m.write_tnd(batches, 0, room=room, starts=starts, bounds=((-edge,) * 3, (edge,) * 3))
    if sum(len(d) for _, _, d in images) > 524288 or sum((len(d)+15) & ~15 for _, d in pals) > 131072:
        raise ValueError('texture page overflow')
    length = struct.unpack_from('<I', dl, 0x4B8)[0]
    if len(dl) != 0x4BC + length:
        raise ValueError('sliding textures on objects')
    if struct.unpack_from('<I', dl, 0x42C)[0] > 63:
        raise ValueError('too many object materials')
    table = bytearray(struct.pack('<4I', MAGIC, room * 4, len(spans), len(objects)))
    for a, e in spans:
        table += struct.pack('<2I', starts[a], starts[e])
    for kind, file, behaviour, pos, axes, variant, params in objects:
        first, count, size, _ = models[file]
        table += struct.pack('<2I', behaviour, first + variant % count)
        table += struct.pack('<12i', *(round(c * scale * FX) for c in pos), *(round(c * size * scale * FX) for a in axes for c in a))
        if behaviour == WATER:
            params = [round(p * scale * FX) for p in params[:2]] + list(params[2:])
        table += struct.pack('<6i', *(list(params) + [0] * 6)[:6])
    dl = bytearray(dl)
    struct.pack_into('<2I', dl, MARK, MAGIC, length)
    return bytes(dl) + bytes(table), remap


def batch_words(batch):
    """Upper bound of the words write_tnd makes of a batch."""
    return 16 + sum(6 + 5 * len(vs) for _, vs in batch[1])
