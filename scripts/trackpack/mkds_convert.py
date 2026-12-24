"""Build SASR track packs (mod folders, listed by the port's menus) from extracted Mario Kart DS and CTGP-DS archives."""
import argparse
import csv
import math
import struct
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkds_anim
import mkds_cams
import mkds_map
import mkds_menu
import mkds_music
import mkds_objects
import mkds_sounds
import mkds_sky
import mmkr_convert as m
from mmkr_convert import FX, add, sub, mul, dot, cross, norm
from nds_extract import lz_decompress

DONORS = Path(m.ROOT) / 'extract/donor'
NITRO = 'cross bank beach mansion desert town pinball ridge snow clock mario airship stadium garden koopa rainbow'
RETRO = ('mario_sfc momo_64 peach_agb luigi_gc donut_sfc frappe_64 koopa_agb baby_gc '
         'noko_sfc choco_64 luigi_agb kinoko_gc choco_sfc hyudoro_64 sky_agb yoshi_gc')
BASE = 'ff_easy'
CANNON = 15
FALL = (10, 11)              # out of bounds, fall boundary: SASR's kill surface (list C)
WALL = (8, 9, 21)
EDGE = 16                    # walls along the road's edges (a few faces are floor)
JUMP_PAD = 18
# CTGP jumps from a ramp of boost panels (7) that racers go under here: nav points of ramp and landing, how far below the
# ramp's edge the launcher sits (it takes racers higher than 10 below it). MKDS units.
RAMP_JUMPS = {'4C': (75, 79, 80), '5E': (39, 41, 50)}
NOT_FLOOR = (*WALL, *FALL, 14)
# Ground -> share of the top speed and of the sideways slide that is stopped each step (kartphysicalparam.bin, the standard kart:
# mSurfaceSpeedLimitFactors, mUnk_38); the road stops 0.854 of it, more than SASR ever does.
DRIVE = {1: (1, 0.049), 2: (0.8, 0.244), 3: (0.5, 0.171), 5: (0.25, 0.122), 6: (0.9, 0.012)}
OFFROAD = (2, 3, 5)
# Its sound under the wheels: row of the sound table by kind and variant (arm9 0x0215A6FC), sound of a row (0x0216CA64)
SOUND_ROWS = {0: (0, 3, 4, 1, 10, 9, 12, 14), 1: (5, 3, 7, 8, 9), 2: (5, 8, 9, 3), 3: (3, 16, 7, 5, 11, 9), 5: (3, 16, 7, 5, 7), 6: (6, 16),
              13: (0, 5, 1, 2, 4, 14, 10, 8), 17: (8, 8, 8), 20: (7, 11, 15, 7, 17, 5, 3)}
ROLLING = {3: 0x72, 4: 0x75, 5: 0x76, 7: 0x73, 8: 0x74, 9: 0x79, 11: 0x78, 16: 0x77}
# What flies off the wheels: effect of a kind's variants (0x02154A64 on)
DUST = {6: (0, 5), 17: (4, 4, 4), 1: (0, 0, 0, 4), 2: (2, 4, 7, 1), 3: (1, 5, 3, 2, 6, 7), 5: (1, 5, 3, 2, 8)}
# Mario Kart pulls karts down by 0x2B9/0x1000 = 0.17 a step at a top speed of about 7.5 units (kartphysicalparam.bin,
# InitKart in the decomp). SASR: 0.18 at about 15, on tracks scaled by --scale. Same jumps = same speed^2 / gravity.
MK_GRAVITY = 0.17
MK_JUMP, SASR_SPEED, SASR_GRAVITY = 7.5**2 / MK_GRAVITY, 15, 0.18
THROW = 12                              # jump pad: sets the vertical speed by variant (gKartSurfaceKind12VerticalSpeeds)
THROW_SPEEDS = (1.5, 2, 3, 0.5, 4)
THROW_AHEAD = (7, 6.25, 4, 6.5, 3.75)   # forward speed limit until the kart lands (data_0216559c)
BIGGEST = 1500      # longest collision edge, MKDS units: the game misjudges the height of larger faces
LOOP = 19
# TriggerLocator names of SASR's own StickyTrack zones, in order: 1 + 2 = first zone's start and end, ...
STICKY = [0x59a6f050, 0x9409e515, 0x65c78891, 0xc0edbedc, 0x82a4424a, 0xdd7177e3, 0xaf331b67, 0xe59f084e]
JUMP_TARGET = 1596161943     # JumpLauncher property: name of its JumpTarget
# Sound effects a track loads (Audio/tracks/<name>.xml): none; the base track's are its own robots and lightning.
NO_SOUNDS = '''<?xml version="1.0" encoding="utf-8" ?>
<is_audioscene>
	<is_level1>
	</is_level1>
	<is_level2>
	</is_level2>
</is_audioscene>
'''
# Platforms that MKDS moves and the route needs: object id -> MapObj models. Placed at rest for now.


def packs():
    yield 'mkds', [s + '_course' for s in NITRO.split()] + ['old_' + s for s in RETRO.split()]
    yield 'ctgp', mkds_menu.CTGP_ORIGINALS.split() + mkds_menu.CTGP_RETRO.split() + ['6F', '70', '71']
    yield 'mkds_extra', 'test1_course test_circle dokan_course donkey_course luigi_course nokonoko_course wario_course old_mario_gc'.split()


def sections(data):
    header = struct.unpack_from('<H', data, 6)[0]
    offsets = [header + v for v, in struct.iter_unpack('<I', data[8:header])] + [len(data)]
    return {data[a:a+4]: data[a+8:b] for a, b in zip(offsets, offsets[1:])}


def xyz(data, offset=0):
    return mul(struct.unpack_from('<iii', data, offset), 1 / FX)


class Kind(int):
    """Kind of a face, with its variant."""
    variant = 0


def ground(kind):
    """What the port has to know about a floor: (speed, grip, sound, dust), see hle_racer_handling."""
    at = lambda table: (table.get(kind, ()) + (0,) * 8)[getattr(kind, 'variant', 0)]
    return (*DRIVE.get(kind, (1, 1)), ROLLING.get(at(SOUND_ROWS), 0), at(DUST))


def collision(data, skip=(4, 14, CANNON, 22), variants=False):
    """Faces (triangle, normal, kind), kind + 32 * variant with variants=True."""
    a, b, c, end = struct.unpack_from('<4I', data)
    normals = [mul(v, 1 / FX) for v in struct.iter_unpack('<hhh', data[b:c+16 - (c+16-b) % 6])]
    # The stored prism offset is biased by -16 for one-based indices. Intersect each side plane with the face and opposite edge.
    for length, vertex, face, left, right, edge, attr in struct.iter_unpack('<i6H', data[c+16:end]):
        kind = (attr >> 8) & 31
        if kind in skip or not length:
            continue
        p = xyz(data, a + 12 * vertex)
        n = normals[face]
        u, v = cross(normals[left], n), cross(normals[right], n)
        du, dv = dot(u, normals[edge]), dot(v, normals[edge])
        if not du or not dv:
            continue
        q = add(p, mul(u, length / FX / du))
        r = add(p, mul(v, length / FX / dv))
        if dot(cross(sub(q, p), sub(r, p)), n) < 0:
            q, r = r, q
        if not variants:
            kind = Kind(kind)
            kind.variant = attr >> 5 & 7
        yield (p, q, r), n, kind + (attr >> 5 & 7) * 32 if variants else kind


def panels(data, scale, gravity):
    """The .pad file of a track (track_registry.c): the faces MKDS boosts karts on (kinds 7, 18 and the loop, 19) and
    those that throw them up (12, speed by variant). A throw keeps its height and
    length: speed^2 / gravity scaled like the track."""
    speed = math.sqrt(gravity * SASR_GRAVITY / MK_GRAVITY * scale)
    out = []
    for tri, _, kind in collision(data, variants=True):
        kind, variant = kind % 32, kind // 32
        if kind in (7, JUMP_PAD, LOOP, THROW):
            up, ahead = (THROW_SPEEDS[variant] * speed, THROW_AHEAD[variant] * speed) if kind == THROW else (0, 0)
            out.append(struct.pack('<11i', round(up * FX), round(ahead * FX), *(round(c * scale * FX) for p in tri for c in p)))
    return struct.pack('<I', len(out)) + b''.join(out)


def route(s):
    points = [xyz(s[b'EPOI'], i) for i in range(0, len(s[b'EPOI']), 24)]
    paths = list(struct.iter_unpack('<HH3B5x', s[b'EPAT']))
    # Follow the first complete cycle, backtracking over optional dead ends.
    def cycle(i, seen):
        if i == 0 and seen:
            return seen
        if i >= len(paths) or i in seen:
            return
        for j in paths[i][2:]:
            result = cycle(j, seen + [i])
            if result:
                return result
    order = cycle(0, [])
    if not order:
        raise ValueError('no closed EPAT route')
    line = [p for i in order for a, count in [paths[i][:2]] for p in points[a:a+count]]
    start = xyz(s[b'KTPS'])
    # Start at the grid, then follow the next endpoint of the closest segment.
    def distance(i):
        a, b = line[i-1], line[i]
        v = sub(b, a)
        t = max(0, min(1, dot(v, sub(start, a)) / (dot(v, v) or 1)))
        return math.dist(start, add(a, mul(v, t)))
    i = min(range(len(line)), key=distance)
    return [start] + line[i:] + line[:i]


def navigation(s, floors, scale, loops=(), road=None):
    line = route(s)
    gates = [tuple(x / FX for x in struct.unpack_from('<4i', s[b'CPOI'], i))
             for i in range(0, len(s[b'CPOI']), 36)]
    widths = [(((a+c)/2, (b+d)/2), math.hypot(a-c, b-d)) for a,b,c,d in gates]
    samples, last_up, road_y = [], (0, 1, 0), line[0][1]
    # Route heights mean nothing where most points are off the road (CTGP's Pyrenean Harbour): stay on the road we were on.
    over = [[abs(h - y) for tri, _ in floors if (h := m.height_at(tri, x, z)) is not None] for x, y, z in line]
    careless = sum(min(h, default=0) >= 80 for h in over) * 2 > len(line)
    for p, q_end in zip(line, line[1:] + line[:1]):
        length = math.dist(p, q_end) * scale
        if length < 5:
            continue
        count = math.ceil(length / 240)
        for j in range(count):
            x,y,z = add(p, mul(sub(q_end, p), j/count))
            hits = [(h, normal) for tri, normal in floors if (h := m.height_at(tri, x, z)) is not None]
            up = (0, 1, 0)
            if hits:
                h, n = min(hits, key=lambda hit: abs(hit[0]-y))
                if careless:
                    h, n = min(hits, key=lambda hit: abs(hit[0]-road_y))
                    y = road_y
                if abs(h-y) < 80:
                    y, up = h, n
                    road_y = y
            if careless:
                y = road_y
            # In a loop the surface can be a wall or a ceiling: follow the nearest loop face that turns on from
            # the last one. SASR drives loops by the nav point's up vector.
            near = min(((math.dist(q, add(p, mul(sub(q_end, p), j/count))), q, n) for t, n in loops if dot(n, last_up) > 0.3
                        for q in [nearest_on(t, add(p, mul(sub(q_end, p), j/count)))]), default=None)
            if near and math.dist(near[1], add(p, mul(sub(q_end, p), j/count))) < 150:
                (x, y, z), up = near[1], near[2]
            last_up = up
            width = min(widths, key=lambda w: math.dist(w[0], (x,z)))[1] if widths else 300
            samples.append((mul((x,y,z), scale), up, min(900, max(240, round(width * scale)))))
    room = lane_widths(samples, floors, road or floors, scale)
    nav, dist = [], 0
    for i, (p, up, width) in enumerate(samples):
        width = min(width, room[i])
        side = norm(cross(sub(samples[(i+1) % len(samples)][0], p), up))
        if i:
            dist += math.dist(p, samples[i-1][0])
        nav.append((*(round(x * FX) for x in p + up + side), width, 0, 0, round(dist * FX)))
    return m.tc_build.corner_flags(nav), [v[0] for v in samples]


def lane_widths(samples, floors, road, scale, step=15, least=160):
    """Room for the AI around each nav point, SASR units: twice the way to the nearer road edge. The game spreads
    racers over the nav width, which in its own tracks is the road's; MKDS checkpoints reach far past the edges.
    road: the floors without the ground that slows karts down; where the route itself leads over that, all of them count."""
    out = []
    for i, (p, up, _) in enumerate(samples):
        x, y, z = mul(p, 1/scale)
        q = samples[(i+1) % len(samples)][0]
        dx, dz = q[0] - p[0], q[2] - p[2]
        n = math.hypot(dx, dz) or 1
        around = lambda faces: [t for t, _ in faces if min(v[0] for v in t) < x + 300 and max(v[0] for v in t) > x - 300
                                and min(v[2] for v in t) < z + 300 and max(v[2] for v in t) > z - 300]
        near = around(road)
        if not any((g := m.height_at(t, x, z)) is not None and abs(g - y) < 45 for t in near):
            near = around(floors)
        room = []
        for side in (1, -1):
            d, h = 0, y
            while d < 285:
                a, b = x - side * dz / n * (d + step), z + side * dx / n * (d + step)
                hits = [g for t in near if (g := m.height_at(t, a, b)) is not None and abs(g - h) < 45]
                if not hits:
                    break
                h = min(hits, key=lambda g: abs(g - h))
                d += step
            room.append(d)
        out.append(2 * min(room) * scale if min(room) else None)       # None: a jump or a gap
    known = [w for w in out if w] or [least]
    out = [w or min(known) for w in out]
    return [round(max(least, min(out[i-1], out[i], out[(i+1) % len(out)]))) for i in range(len(out))]


def nearest_on(t, p):
    """Closest point of triangle t to p."""
    a, b, c = t
    ab, ac, ap = sub(b, a), sub(c, a), sub(p, a)
    n = cross(ab, ac)
    nn = dot(n, n)
    if nn:
        v, w = dot(cross(ap, ac), n) / nn, dot(cross(ab, ap), n) / nn
        if v >= 0 and w >= 0 and v + w <= 1:
            return add(a, add(mul(ab, v), mul(ac, w)))
    best = None
    for q, r in ((a, b), (b, c), (c, a)):
        d = sub(r, q)
        x = add(q, mul(d, max(0, min(1, dot(sub(p, q), d) / (dot(d, d) or 1)))))
        if best is None or math.dist(x, p) < math.dist(best, p):
            best = x
    return best


def cannons(s, data, line, floors):
    """[(launch point, landing point)] per KTPC. A JumpLauncher fires for racers within 500 units who are past the
    second nav point before it and higher than 10 below it, so it goes just under the last floor the route
    has before the cannon mouth."""
    faces = [t for t, _, _ in collision(data, [k for k in range(32) if k != CANNON])]
    if not faces:
        return []
    c = mul((sum(p[0] for t in faces for p in t), sum(p[1] for t in faces for p in t),
             sum(p[2] for t in faces for p in t)), 1 / (3 * len(faces)))
    i = min(range(len(line)), key=lambda i: math.dist(line[i], c))
    while i and not any((h := m.height_at(t, line[i][0], line[i][2])) is not None and abs(h - line[i][1]) < 10 for t, _ in floors):
        i -= 1
    start = add(line[(i + 1) % len(line)][:1] + (line[i][1],) + line[(i + 1) % len(line)][2:], (0, -30, 0))
    # The game flies each racer by (JumpTarget - JumpLauncher) from where it leaves the ground, the lip of the ramp.
    lip, height = start, line[i][1]
    for a, b in zip(line[i:i+6], line[i+1:i+7]):
        for q in range(20):
            p = add(a, mul(sub(b, a), q / 20))
            hits = [h for t, _ in floors if (h := m.height_at(t, p[0], p[2])) is not None and abs(h - height) < 40]
            if hits:
                height = max(hits)
                lip = (p[0], height, p[2])
    out = []
    for k in range(0, len(s.get(b'KTPC', b'')), 28):
        end = xyz(s[b'KTPC'], k)
        # Karts drop from the landing point: where the road only starts well after it (Airship Fortress), go on to there.
        j = min(range(len(line)), key=lambda n: math.dist(line[n], end))
        while j < len(line) - 1 and not any((h := m.height_at(t, line[j][0], line[j][2])) is not None
                                            and -200 < h - line[j][1] < 10 for t, _ in floors):
            j += 1
        if math.dist(line[j], end) > 150:
            end = add(line[j], (0, 40, 0))
        out.append((start, add(end, sub(start, lip))))
    return out


def safety_net(floors, cell=320, depth=130):
    """Fall surface under every open drop (cells the road does not cover, up to two cells beside it), a little below
    the lowest floor near it. MKDS gives most drops no fall boundary, and without one the game only puts a racer back
    after 3 s in the air. MKDS units."""
    boxes = [(min(p[0] for p in t), max(p[0] for p in t), min(p[2] for p in t), max(p[2] for p in t),
              min(p[1] for p in t), t) for t, _ in floors]
    x0, z0 = min(b[0] for b in boxes) - 2*cell, min(b[2] for b in boxes) - 2*cell
    x1, z1 = max(b[1] for b in boxes) + 2*cell, max(b[3] for b in boxes) + 2*cell
    for i in range(math.ceil((x1 - x0) / cell)):
        for j in range(math.ceil((z1 - z0) / cell)):
            x, z = x0 + i*cell, z0 + j*cell
            near = [b for b in boxes if b[0] < x + 3*cell and b[1] > x - 2*cell and b[2] < z + 3*cell and b[3] > z - 2*cell]
            if not near:
                continue
            here = [b[5] for b in near if b[0] < x + cell and b[1] > x and b[2] < z + cell and b[3] > z]
            if all(any(m.height_at(t, x + cell*(a + .5)/6, z + cell*(c + .5)/6) is not None for t in here)
                   for a in range(6) for c in range(6)):
                continue
            y = min(b[4] for b in near) - depth
            a, b, c, d = (x, y, z), (x, y, z + cell), (x + cell, y, z + cell), (x + cell, y, z)
            yield (a, b, c), (0, 1, 0), FALL[0]
            yield (a, c, d), (0, 1, 0), FALL[0]


def clear_falls(faces, floors, gap=60):
    """Lower the fall planes that lie just under a floor: the game resets a racer that comes near one, so a dip in
    the road that almost reaches the plane (Cheep Cheep Beach, 7 units) would reset everyone. MKDS units."""
    probes = [mul(add(add(*t[:2]), t[2]), 1/3) for t, _ in floors] + [v for t, _ in floors for v in t]
    drop = {}
    for t, n, k in faces:
        if k in FALL and n[1] > 0.99:
            x0, x1 = min(v[0] for v in t), max(v[0] for v in t)
            z0, z1 = min(v[2] for v in t), max(v[2] for v in t)
            level = round(t[0][1])
            for x, y, z in probes:
                if x0 <= x <= x1 and z0 <= z <= z1 and drop.get(level, 0) < gap - (y - t[0][1]) < gap + 1 \
                        and m.height_at(t, x, z) is not None:
                    drop[level] = gap - (y - t[0][1])
    return [(tuple((v[0], v[1] - drop[round(t[0][1])], v[2]) for v in t), n, k)
            if k in FALL and n[1] > 0.99 and round(t[0][1]) in drop else (t, n, k) for t, n, k in faces]


def clear_roofs(faces, floors, cell=160, reach=400):
    """Takes the flat fall surfaces away where a road runs on below them (a tunnel under a river): the game puts back a racer who is
    under one. MKDS units."""
    out = []
    for t, n, k in faces:
        if not (k in FALL and n[1] > 0.99):
            out.append((t, n, k))
            continue
        y, x0, x1, z0, z1 = t[0][1], *(f(v[a] for v in t) for a in (0, 2) for f in (min, max))
        below = [f for f, m_ in floors if min(v[1] for v in f) < y - 20 and max(v[1] for v in f) > y - reach
                 and min(v[0] for v in f) < x1 and max(v[0] for v in f) > x0 and min(v[2] for v in f) < z1 and max(v[2] for v in f) > z0]
        road = lambda x, z: any((h := m.height_at(f, x, z)) is not None and y - reach < h < y - 20 for f in below)
        if not below:
            out.append((t, n, k))
            continue
        kept, roofs = [], 0
        for i in range(math.ceil((x1 - x0) / cell)):
            x, start = x0 + cell * i, None
            rows = math.ceil((z1 - z0) / cell)
            for j in range(rows + 1):       # strips of cells without a road
                roof = j < rows and any(road(x + cell * a / 4, z0 + cell * (j + b / 4)) for a in range(5) for b in range(5))
                roofs += roof
                if start is None and j < rows and not roof:
                    start = j
                if start is not None and (roof or j == rows):
                    piece, z, end, start = list(t), z0 + cell * start, z0 + cell * j, None
                    for side in (lambda p: x - p[0], lambda p: p[0] - x - cell, lambda p: z - p[2], lambda p: p[2] - end):
                        piece = cut(piece, side)[0] if len(piece) > 2 else []
                    if len(piece) > 2 and flat_area(piece) > 1:
                        kept += [((piece[0], b, c), n, k) for b, c in zip(piece[1:], piece[2:])]
        out += kept if roofs else [(t, n, k)]
    return out


def under_water(faces, water, by=60):
    """Lowers the flat fall surfaces over the course's water, whose own planes lie at its level: the game fades out as a racer comes
    near one, before it has reached the water. water: (level, [triangles of the planes there]). MKDS units."""
    level, planes = water
    out = []
    for t, n, k in faces:
        if k in FALL and n[1] > 0.99 and level - by < t[0][1] < level + 500:
            x, z = (sum(v[a] for v in t) / 3 for a in (0, 2))
            if any(m.height_at(p, x, z) is not None for p in planes):
                t = tuple((v[0], level - by, v[2]) for v in t)
        out.append((t, n, k))
    return out


def pits(faces, line, routes=(), depth=60, area=20000):
    """Floors with no way back to the route (the canal under Delfino Square's bridge) become fall surfaces: connected
    pieces that no route touches (routes: points of the side ones, as the lower road of Bowser Castle) and that lie
    wholly below the main one. MKDS units."""
    ids = [i for i, (t, n, k) in enumerate(faces) if k not in NOT_FLOOR and n[1] > 0.3]
    parent = {i: i for i in ids}

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    seen = {}
    for i in ids:
        for v in faces[i][0]:
            key = tuple(round(c / 8) for c in v)
            for a in range(27):
                j = seen.get((key[0] + a % 3 - 1, key[1] + a // 3 % 3 - 1, key[2] + a // 9 - 1))
                if j is not None:
                    parent[find(i)] = find(j)
            seen[key] = i
    pieces = {}
    for i in ids:
        pieces.setdefault(find(i), []).append(i)
    out = list(faces)
    for piece in pieces.values():
        tris = [faces[i][0] for i in piece]
        centre = [sum(v[a] for t in tris for v in t) / len(tris) / 3 for a in range(3)]
        near = min(line, key=lambda p: math.dist(p[::2], centre[::2]))
        if (max(v[1] for t in tris for v in t) < near[1] - depth
                and sum(abs(cross(sub(t[1], t[0]), sub(t[2], t[0]))[1]) / 2 for t in tris) > area
                and not any((h := m.height_at(t, p[0], p[2])) is not None and abs(h - p[1]) < 60 for t in tris for p in (*line, *routes))):
            for i in piece:
                out[i] = (*faces[i][:2], FALL[0])
    return out


def cut(poly, value):
    """Convex polygon -> (part where value(point) <= 0, part where it is >= 0)."""
    low, high = [], []
    for p, q in zip(poly, poly[1:] + poly[:1]):
        a, b = value(p), value(q)
        if a <= 0:
            low.append(p)
        if a >= 0:
            high.append(p)
        if a * b < 0:
            mid = add(p, mul(sub(q, p), a / (a - b)))
            low.append(mid)
            high.append(mid)
    return low, high


def flat_area(poly):
    return sum(abs(cross(sub(b, poly[0]), sub(c, poly[0]))[1]) / 2 for b, c in zip(poly[1:], poly[2:]))


def uncross(faces, ramps=False, depth=45, least=2):
    """Trim floors that cross: MKDS lets the two slopes of a dip run on below each other and stands on the upper one;
    here a racer would follow the lower one through the ground. No kart fits under depth. MKDS units.
    ramps: also ground that goes on below the foot of a slope, as in many CTGP courses: racers would drive through the ramp. (The
    retail courses have it only under small jumps, which work as they are.)"""
    ids = [i for i, (t, n, k) in enumerate(faces) if k not in NOT_FLOOR and n[1] > 0.3]
    box = {i: [f(v[a] for v in faces[i][0]) for a in range(3) for f in (min, max)] for i in ids}
    out, trimmed, todo = [], 0, list(enumerate(faces))[::-1]
    while todo:
        i, face = todo.pop()
        pieces, before = [list(face[0])], trimmed
        a = [f(v[k] for v in face[0]) for k in range(3) for f in (min, max)]
        for j in ids if i in box else ():
            b = box[j]
            if (i == j or a[0] >= b[1] or a[1] <= b[0] or a[4] >= b[5] or a[5] <= b[4]
                    or a[2] > b[3] + depth or a[3] < b[2] - depth):
                continue
            other, n = faces[j][0], faces[j][1]
            above = lambda p: p[1] - (other[0][1] - ((p[0]-other[0][0])*n[0] + (p[2]-other[0][2])*n[2]) / n[1])
            turn = 1 if cross(sub(other[1], other[0]), sub(other[2], other[0]))[1] > 0 else -1
            sides = [lambda p, u=u, v=v: -turn * ((v[2]-u[2])*(p[0]-u[0]) - (v[0]-u[0])*(p[2]-u[2]))
                     for u, v in zip(other, other[1:] + other[:1])]
            shared = list(face[0])
            for side in sides:
                shared = cut(shared, side)[0]
            if len(shared) < 3 or flat_area(shared) < 20:
                continue
            heights = [above(p) for p in shared]
            flat = face[1][1] > 0.995
            ramp = ramps and (flat or max(heights) > -12) and n[1] < 0.9995 and b[3] - b[2] > 2
            if ramp:                    # its foot only: what lies deeper is another road
                if not min(heights) < -least or max(heights) < -depth:
                    continue
            elif not -depth < min(heights) < -least or (max(heights) <= least and flat):
                continue
            trimmed += 1
            kept = []
            for poly in pieces:
                whole, rests = poly, []
                for side in (*sides, above, *([lambda p: -depth - above(p)] if ramp else [])):
                    poly, rest = cut(poly, side)
                    if len(rest) > 2 and flat_area(rest) > 0.5:
                        rests.append(rest)
                    if len(poly) < 3:
                        break
                kept += rests if len(poly) > 2 and flat_area(poly) > 0.5 or not ramps else [whole]     # not under it: stays in one piece
            pieces = kept
        if len(pieces) > 100 and ramps and max(math.dist(p, q) for p, q in zip(face[0], face[0][1:] + face[0][:1])) > 300:
            trimmed = before                    # one floor under a whole building (Coconut Mall): halved until it works
            k = max(range(3), key=lambda k: math.dist(face[0][k], face[0][(k+1) % 3]))
            p, q, r = (face[0][(k+e) % 3] for e in range(3))
            mid = mul(add(p, q), 0.5)
            todo += [(i, ((mid, q, r), *face[1:])), (i, ((p, mid, r), *face[1:]))]
        elif pieces == [list(face[0])] or len(pieces) > 100:    # a beach full of small dunes would shatter: left whole
            out.append(face)
        else:
            out += [((q[0], b, c), *face[1:]) for q in pieces for b, c in zip(q[1:], q[2:]) if flat_area([q[0], b, c]) > 0.5]
    return out, trimmed


def split(t, limit):
    """Halve a triangle until no edge is longer than limit: the game's hit test overflows on huge ones."""
    todo = [t]
    while todo:
        t = todo.pop()
        i = max(range(3), key=lambda i: math.dist(t[i], t[(i+1) % 3]))
        a, b, c = t[i], t[(i+1) % 3], t[(i+2) % 3]
        if math.dist(a, b) <= limit:
            yield t
        else:
            mid = mul(add(a, b), 0.5)
            todo += [(a, mid, c), (mid, b, c)]


def pad_jumps(faces, line, floors):
    """[(launch point, landing point)] of the jump pads right before a hole in the road. A SASR boost there throws
    the kart much further than MKDS does, so the jump is scripted: from the last floor to the first one."""
    pads = [mul(add(add(*t[:2]), t[2]), 1/3) for t, _, k in faces if k == JUMP_PAD]
    if not pads:
        return []
    held = [any((h := m.height_at(t, p[0], p[2])) is not None and abs(h - p[1]) < 60 for t, _ in floors) for p in line]
    out, i = [], 1
    while i < len(line) - 2:
        j = i
        while j < len(line) - 2 and not held[j]:
            j += 1
        if j > i and math.dist(line[i-1], line[j]) < 700 and min(math.dist(line[i-1], p) for p in pads) < 200:
            out.append((add(line[i-1], (0, -30, 0)), add(line[j+1], (0, 10, 0))))
        i = j + 1
    return out


def render(folder, scale, out, name, pkg, props, first_floor):
    models, textures, palettes = m.nsbmd.load(folder / 'course_model.nsbmd')
    model = models[0]
    tex = folder.with_name(folder.name.replace('.carc.d', 'Tex.carc.d'))
    if not textures:
        _, textures, palettes = m.nsbmd.load(tex / 'course_model.nsbtx')
    anims = mkds_anim.load(folder / 'course_model', model)
    for colours in (256, 16):
        mats, images, pals = m.materials(model, textures, palettes, colours, solid=True)
        if sum(len(d) for _,_,d in images) <= 524288 and sum((len(d)+15)&~15 for _,d in pals) <= 131072:
            break
    else:
        raise ValueError('texture page overflow')
    if None in mats:
        raise ValueError('missing texture')
    mkds_anim.attach(anims, mats)
    for mt, mat in zip(model.mats, mats):
        if mt.teximage >> 30 == 2:              # texture by the surface normal; map objects that have it (7D) keep it plain
            mat['env'] = getattr(mt, 'spin', (0.0, 0.0, 1))
    batches = []
    for mi, me, axes, at in mkds_sky.parts(model):
        mat = mats[mi]
        turn = lambda v: tuple(sum(v[r] * axes[r][c] for r in range(3)) for c in range(3))
        prims = m.mesh_prims(model.meshes[me].dl, model.up_scale * 16 * scale, mat['tscale'], mat['dif'], mat['amb'],
                             lambda n: -dot(m.LIGHT, m.norm(turn(n))), 'env' in mat)
        if axes != [(1, 0, 0), (0, 1, 0), (0, 0, 1)] or any(at):       # many CTGP models are turned, scaled or moved by a node
            prims = [(typ, [(add(turn(p), mul(at, 16 * scale)), m.norm(turn(st)) if 'env' in mat else st, c) for p, st, c in vs]) for typ, vs in prims]
        if prims:
            batches.append((mat, prims))
    chunks = [batches[i:i+60] for i in range(0, len(batches), 60)]
    for i, chunk in enumerate(chunks, 1):
        dl, remap, _, _ = m.write_tnd(chunk)
        (out / f't{i}d').write_bytes(m.tc_build.lz11_compress(dl))
        (out / f't{i}m').write_bytes(remap)
        pkg.extend([f'Track{i}\tTracks/{name}/t{i}d', f'Track{i}_remap\tTracks/{name}/t{i}m'])
    k = len(chunks)
    if props:
        letters = iter('ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz')
        dl, remap = mkds_objects.write(props, folder, scale, images, pals, letters, first_floor)
        k += 1
        (out / f't{k}d').write_bytes(m.tc_build.lz11_compress(dl))
        (out / f't{k}m').write_bytes(remap)
        pkg.extend([f'Track{k}\tTracks/{name}/t{k}d', f'Track{k}_remap\tTracks/{name}/t{k}m'])
    (out / 'se').write_bytes(struct.pack(f'<{k+2}I', k, *([2**k-1]*k), 0))
    (out / 'tt').write_bytes(m.tc_build.lz11_compress(m.write_tt(images, pals)))
    return colours, [t for _, prims in batches for t in mkds_cams.triangles(prims)]


def entities(s, scale, nav, jumps, cameras, fog=None, boxes=()):
    H = lambda text: m.track_en.sthash(text.encode())
    base, _ = m.track_en.parse((Path(m.xp_pack.FILES) / 'Tracks' / BASE / 'en').read_bytes())
    ents = [next(e for e in base if e['type'] == H('LevelProperties'))]
    m.set_props(ents[0], H, [('FogEnabled', 5, int(bool(fog)))])
    if fog:
        m.set_props(ents[0], H, [('FogColour', 3, fog[0]), ('FogOffset', 0, fog[1]), ('FogSlope', 0, fog[2])])
    intro = next(e['props'][0] for e in base if e['type'] == H('ReplayCamera') and e['props'])
    def spawn(kind, p, props=None):
        ents.append(dict(type=H(kind), name=H(f'{kind}_{len(ents)}'), mode=-1,
                         pos=tuple(round(c * FX) for c in p), rot=(0,0,0), props=props or []))
    for i in range(0, len(s[b'OBJI']), 60):
        if struct.unpack_from('<H', s[b'OBJI'], i+36)[0] == 0x65:
            spawn('Pickup', mul(xyz(s[b'OBJI'], i), scale))
    for p in boxes:                         # those that move start here
        spawn('Pickup', mul(p, scale))
    items = len(ents)-1
    for i, (start, end) in enumerate(jumps, 1):
        spawn('JumpLauncher', mul(start, scale), [(JUMP_TARGET, 6, f'JumpTarget{i}')])
        spawn('JumpTarget', mul(end, scale))
        ents[-1]['name'] = H(f'JumpTarget{i}')
    # Karts hold on to steep and upside-down track only between a pair of StickyTrack triggers.
    steep = [i for i, v in enumerate(nav) if v[4] < 0.5 * FX]
    runs = []
    for i in steep:
        if runs and i - runs[-1][1] <= 8:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    if len(runs) * 2 > len(STICKY):
        raise ValueError(f'{len(runs)} steep stretches')
    for k, (first, last) in enumerate(runs):
        for name, i in ((STICKY[2*k], first - 3), (STICKY[2*k+1], last + 4)):
            spawn('TriggerLocator', mul(nav[i % len(nav)][:3], 1/FX), [(H('Effect'), 4, H('StickyTrack'))])
            ents[-1]['name'] = name
    for p, first, _ in cameras:
        spawn('ReplayCamera', p, [intro] if first else [])
    return m.track_en.build(ents), items


def convert(job):
    mods, source, name, scale, number = job
    rom = mods.name.split('_')[0]
    folder = DONORS / rom / 'data/Course' / (source + '.carc.d')
    s = sections((folder / 'course_map.nkm').read_bytes())
    kcl = (folder / 'course_collision.kcl').read_bytes()
    props = mkds_objects.collect(folder, s, DONORS, [f for f in collision(kcl) if f[2] not in NOT_FLOOR],
                                 [(k // 32, t[0][1]) for t, n, k in collision(kcl, variants=True) if k % 32 == 11])
    faces, trimmed = uncross(list(collision(kcl)) + list(mkds_objects.platform_faces(props)), rom == 'ctgp')
    floors = [(t,n) for t,n,k in faces if k not in NOT_FLOOR and n[1] > 0.3]
    faces = clear_falls(faces, floors)
    if rom == 'ctgp':
        faces = clear_roofs(faces, floors)
    faces += safety_net(floors)
    nav, points = navigation(s, floors, scale, [(t, n) for t, n, k in faces if k == LOOP],
                             [(t, n) for t, n, k in faces if k not in NOT_FLOOR and n[1] > 0.3 and k not in OFFROAD])
    line = [mul(p, 1/scale) for p in points]
    faces = pits(faces, line, [xyz(s[b'EPOI'], i) for i in range(0, len(s[b'EPOI']), 24)])
    faces += mkds_objects.walls(props, DONORS)
    level = next((p[1] for k, p, *_ in mkds_objects.rows(s) if k in (5, 0xE, 0xF)), None)
    if level is not None:
        faces = under_water(faces, (level, [t for t, n, k in collision(kcl) if k == FALL[1] and n[1] > 0.99 and abs(t[0][1] - level) < 40]))
    leaps = pad_jumps(faces, line, floors)
    if rom == 'ctgp' and source in RAMP_JUMPS:
        ramp, landing, under = RAMP_JUMPS[source]
        lip = max(v[1] for f, n, k in faces if k == 7 and n[1] > 0.3 for v in f if math.dist(v[::2], line[ramp][::2]) < 250)
        leaps.append((add(line[ramp], (0, -under, 0)), add(line[landing], (0, 15 + line[ramp][1] - under - lip, 0))))   # flies from the lip
    tris, grounds = [], [(1, 1, 0, 0)]
    for t, n, k in faces:
        if k == mkds_objects.MOVING:
            continue
        surf = 0x2FE if k in FALL else 0x1FE if k in WALL or (k == EDGE and n[1] < 0.5) else 0
        g = ground(k) if surf == 0 else grounds[0]
        if g not in grounds:
            grounds.append(g)
        g = grounds.index(g)                    # in the lowest bits of the colour, which tints karts, and its unused one
        colour = 0x4210 | (g & 1) | (g & 2) << 4 | (g & 4) << 8 | (g & 8) << 12
        for part in split(t, BIGGEST):
            tri = [tuple(round(v*scale*FX) for v in p) for p in part]
            tris.append((*tri, surf, colour, tuple(round(v*FX) for v in n)))
    first_floor, moving = len(tris), {}         # floors of moving objects, which the port keeps in place (track_objects.c)
    for _, t, reach in mkds_objects.moving(props):
        moving[len(tris)] = tuple(v * scale * FX for v in reach)
        tris.append((*(tuple(round(v*scale*FX) for v in p) for p in t), 0, 0x4210))
    props += mkds_objects.dust(sorted({g[3] for g in grounds} - {0}), (max(abs(c) for t, *_ in floors for p in t for c in p), 0, 0))
    raw = m.tc_build.build(tris, nav, [(0,len(nav))], [], moving=moving)
    tc = m.tc_build.lz11_compress(raw)
    if lz_decompress(tc) != raw:
        raise ValueError('collision compression')
    out = mods / 'Tracks' / name
    out.mkdir(parents=True, exist_ok=True)
    (out / 'tc').write_bytes(tc)
    pkg = [f'{key}\tTracks/{name}/{file}' for key,file in
           [('Track_texture','tt'), ('TrackCol','tc'), ('Entities','en'), ('Sections','se')]]
    colours, seen = render(folder, scale, out, name, pkg, props, first_floor)
    cameras = mkds_cams.place(points, seen)
    colour = mkds_sky.background(s)
    fog = mkds_sky.fog(s, scale)
    sky = mkds_sky.write(folder, scale, out, name, colour, bool(fog))
    pkg += sky[0] if sky else m.write_sky(out, name, colour or 0x7F0F)
    en, items = entities(s, scale, nav, cannons(s, kcl, line, floors) + leaps, cameras, fog,
                         [p.axes[0] for p in props if p.behaviour == mkds_objects.BOXES])
    (out / 'en').write_bytes(en)
    road = mkds_map.shape(folder.with_name(folder.name.replace('.carc.d', 'Tex.carc.d')))
    shape = turn = None
    if road:
        quarter, (k, tx, ty), on = mkds_map.fit(*road, [(p[0], p[2]) for p in line])
        if on > 0.75:                       # CTGP tracks may keep the map of the course they replace
            shape, turn = (mkds_map.picture(road[0]), k / scale, tx, ty), -90 * quarter % 360
    m.write_minimap(mods, name, BASE, points, shape, turn or 0)
    (out / 'Track.pkg').write_bytes(('\r\n'.join(pkg)+'\r\n').encode())
    m.xp_pack.register(mods, name, BASE)
    gravity = SASR_SPEED**2 / (MK_JUMP * scale) / SASR_GRAVITY
    with (mods / 'Expansions' / (name + '.trk')).open('a', newline='\n') as f:
        f.write(f'gravity {gravity:.2f}\nmusic {mkds_music.song(source, number)}\n')
        if sky:
            f.write(f'sky {sky[1]:.5g}\n')
        if fog:
            f.write(f'fog {fog[3].hex()}\n')
    (mods / 'Audio/tracks' / (name + '.xml')).write_text(NO_SOUNDS, newline='\r\n')
    if len(grounds) > 16:
        raise ValueError(f'{len(grounds)} sorts of ground')
    (mods / 'Expansions' / (name + '.gnd')).write_bytes(b'GRND' + struct.pack('<I', len(grounds))
                                                        + b''.join(struct.pack('<2f2I', *g) for g in grounds))
    pads = panels(kcl, scale, gravity)
    (mods / 'Expansions' / (name + '.pad')).write_bytes(pads)
    around = [c for kind, pos, *_ in mkds_objects.rows(s) for c in mkds_sounds.ambience(kind, pos, source)]
    (mods / 'Expansions' / (name + '.snd')).write_bytes(mkds_sounds.table_of(props, around, scale))
    return [mods.name, source, name, len(tris), len(nav), items, len(pads) // 44, colours, trimmed]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--pack', choices=dict(packs()))
    parser.add_argument('--scale', type=float, default=1.6)
    parser.add_argument('--workers', type=int, default=4)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    errors = []
    with ProcessPoolExecutor(args.workers) as pool:
        for pack, courses in packs():
            if args.pack and args.pack != pack:
                continue
            mods = args.output / pack
            tasks = []
            for source in courses:
                name = ('ct_' + source.lower() if pack == 'ctgp' else 'mk_' + source.removesuffix('_course'))
                tasks.append((source, pool.submit(convert, (mods, source, name, args.scale, len(tasks)))))
            rows = []
            for source, task in tasks:
                try:
                    rows.append(task.result())
                    print(*rows[-1], flush=True)
                except Exception as exc:
                    errors.append((pack, source, str(exc)))
                    print('ERROR', *errors[-1], flush=True)
            if rows:
                mkds_music.write(mods)
                mkds_sounds.write(mods)
                if pack == 'mkds' and len(rows) == len(courses):
                    mkds_menu.write(mods, [row[2] for row in rows])
                if pack == 'ctgp' and len(rows) == len(courses):
                    mkds_menu.write_ctgp(mods, [row[2] for row in rows])
                with (args.output / (pack+'.csv')).open('w', newline='') as f:
                    writer = csv.writer(f)
                    writer.writerow('pack source expansion triangles nav pickups boosts colours trimmed'.split())
                    writer.writerows(rows)
    if errors:
        raise SystemExit(f'{len(errors)} failed conversions')


if __name__ == '__main__':
    main()
