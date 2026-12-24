"""Map objects of Mario Kart DS courses (OBJI entries, models in MapObj/): scenery, water, hazards.

A course's objects become one more track chunk (tNd). Its display list is empty: room for the list that the port builds
from the placements before each draw (track_objects.c), then every model once ("piece" = one mesh, word aligned), then
a table. The chunk goes through the game's texture remap like any other. Behaviour follows the decompilation
(github.com/SMarioMan/mkds, addresses USA): kind table 0x0216B268, draw functions, MapObj/grpconf.tbl for the sizes."""
import functools
import math
import re
import struct
from collections import namedtuple

import random

import mkds_anim
import mkds_motion as mo
import mkds_sky
import mkds_sounds
import mkds_sparks
import mmkr_convert as m
from mmkr_convert import FX, mul

MAGIC = 0x34424F54          # 'TOB4'
MARK = 0x41C                # tNd header: magic, offset of the table in the list (last material entry, never used)
STILL, CARD, WATER, SWAY, FACE, PART, TRAIL, DUST, BOXES = range(9)   # track_objects.c; FACE turns to the camera on every axis, PART hangs on its
# owner, TRAIL is left behind by it, DUST is any number of particles off the wheels (parameters: effect, pictures, half of the life),
# BOXES moves the game's own item box that starts at its first axis
DUST_MOST = 48              # particles at once
SPHERE, POST, BOX = 1, 2, 3             # hit shapes: radius; radius and half height; half sizes along the object's axes
SPIN, SOLID, BUMP, CRUSH = 1, 2, 3, 4   # what they do to a racer; CRUSH spins those below it and stops the others
KNOCKED, FLAT, BROKEN, HEAD, GONE, WOBBLE = range(1, 7)  # what becomes of the object, for Hit.back steps (0: for good)
Hit = namedtuple('Hit', 'shape does fate back size lift aside ahead', defaults=(0, 0))
# size, lift (centre above the position), aside and ahead (centre along the object's own x and z): MKDS units
DISC, LOG, PLATE = 1, 2, 3              # what carries racers: (radius), (radius, y from, to), (half width, z from, to), its own axes
WALL_KIND = 8                           # KCL kind
Prop = namedtuple('Prop', 'kind file behaviour pos axes variant params poses first step hit owner ride floor sets flip sounds',
                  defaults=((), None, 0, 4, None, 0, None, (), None, 0, ()))
# poses: one loop of the motion (mkds_motion), first: steps before it starts, step: how far apart its samples may be;
# owner: how many objects back the one is whose hits this one shares; ride: (DISC ..., sizes) turns or slides racers with it;
# sets: Sets, what the player does to it; flip: steps per picture of the file's sliding texture
# sounds: mkds_sounds.Cue
# floor: triangles in the object's own space that move with it (collision; mkds_convert gives them numbers)
NEAR, HAUNT, CHOMP, LINK = 1, 2, 3, 4   # motion starts as the player comes near; follows the player; chases it; its chain
DIVE, SUN, SHOT = 5, 6, 7   # where a racer falls into the water; the sun waits for racers; as the sun reaches a step of its round
Sets = namedtuple('Sets', 'how centre radius facing cosine', defaults=(0, 0, -1))  # MKDS units, degrees; LINK: cosine = share
# centre of DIVE: (how far below the surface, group, 1: the level is that of the first WATER, 1: for the others' racers), of SHOT:
# (0, step, 0 or 1: every other round)
OBJECT = 176                # bytes of a placement in the table
MOST = 160                  # placements per course (track_objects.c)
LIMIT = 7.9                 # largest vertex coordinate in a list

# kind -> (model, behaviour). Cards turn about their vertical to the camera (func_020e6cbc).
SCENERY = {
    0x12D: 'BeachTree1', 0x12E: 'BeachTree1', 0x130: 'opa_tree1', 0x131: 'OlgPipe1', 0x132: 'OlgMush1', 0x133: 'of6yoshi1',
    0x135: 'NsCannon1', 0x136: 'mini_dokan', 0x138: 'GardenTree1', 0x13A: 'CrossTree1', 0x13E: 'Bank_Tree1',
    0x13F: 'GardenTree1', 0x141: 'TownTree1', 0x142: 'MarioTree3', 0x143: 'Snow_Tree1', 0x145: 'TownTree1',
    0x146: 'Snow_Tree1', 0x147: 'DeTree1', 0x148: 'DeTree1', 0x149: 'BankEgg1', 0x14B: 'KinoHouse1', 0x14C: 'KinoHouse2',
    0x14D: 'KinoMount1', 0x14E: 'KinoMount2', 0x14F: 'olaTree1c', 0x150: 'osaTree1c', 0x153: 'om6Tree1',
    0x155: 'Of6Tree1', 0x156: 'Of6Tree1',
    0x12F: 'earthen_pipe1', 0x134: 'cow'}
GHOST = 6                           # steps of a ghost's opacity
MODELS = {0xD: 'puddle'}            # turned as placed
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
    """OBJI -> (kind, position, rotation in degrees, scale, path, parameters)."""
    d = s[b'OBJI']
    for i in range(0, len(d) - 59, 60):
        v = [x / FX for x in struct.unpack_from('<9i', d, i)]
        yield struct.unpack_from('<H', d, i + 36)[0], tuple(v[:3]), tuple(v[3:6]), tuple(v[6:9]), \
            *(lambda p, *q: (p, q))(*struct.unpack_from('<h8h', d, i + 38))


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


def collect(folder, s, donors, faces=(), falls=()):
    """falls: (variant, height) of the course's deadly planes."""
    """-> [Prop] in MKDS units, drawing order."""
    out = []
    has = lambda f: find(folder, f).exists()
    ground = Ground(faces)
    ways = mo.paths(s)
    for n, (kind, pos, rot, size, path, param) in enumerate(rows(s)):
        flat = [(size[0], 0, 0), (0, size[1], 0), (0, 0, size[2])]
        if kind in SCENERY and has(SCENERY[kind]):
            up = LIFT.get(kind, 0) * size[1]
            out.append(Prop(kind, SCENERY[kind], CARD, (pos[0], pos[1] + up, pos[2]), flat, param[0] if kind == 0x134 else 0))
        elif kind in MODELS and has(MODELS[kind]):
            out.append(Prop(kind, MODELS[kind], STILL, (pos[0], pos[1] + LIFT.get(kind, 0), pos[2]), turned(rot, size), 0))
        elif kind == 0x157 and has('TownMonte'):        # figures by the road that bounce and lean to and fro
            out.append(Prop(kind, 'TownMonte', SWAY, pos, flat, n * 7 % 3, (n * 11 % 54,)))
        elif kind in WATERS:
            name, high, low, a, c, behind, frames, up, down, _, _ = WATERS[kind]
            for part, radius, angle in (('A', a, 0), ('C', c, behind)):
                if has(f'{name}_water{part}'):
                    out.append(Prop(kind, f'{name}_water{part}', WATER, (pos[0], (high + low) / 2, pos[2]), flat, 0,
                                    (radius, (high - low) / 2, angle, frames, up, down)))
        else:
            if kind == 0xC9 and 0 <= path < len(ways):
                out += moving_box(kind, ways[path], param, ground, [p.axes[0] for p in out if p.behaviour == BOXES]
                                  + [q for k, q, *_ in rows(s) if k == 0x65])
                continue
            made = [p for p in hazard(kind, pos, rot, size, ways[path] if 0 <= path < len(ways) else None, param, n,
                                      sizes(donors).get(kind, (0, (0, 0, 0))), ways, ground) if not p.file or p.file in mkds_sparks.SPARKS or has(p.file)]
            heard = {f: next(p for p in made if p.file == f) for f in {p.file for p in made}}
            out += [p._replace(sounds=mkds_sounds.cues(p, param, heard[p.file] is p)) for p in made]
    out += splashes(folder, s, falls)
    out = [q for p in out for q in rig(p, folder)]
    return out + [q for p in out for q in shadow(p, ground, s)]


DROP = 64       # the ground's distance below a moving box, per unit of its pose's height


def moving_box(kind, path, param, ground, taken):
    """An item box that follows a path. The game puts its own box on the ground below a start of our choice, by which the port then
    knows it: apart from the others (taken)."""
    places, at = mo.box(path, param[0])
    step = min(6, len(places))
    poses, starts, floor = [None] * len(places), [], None
    for i in range(0, len(places), step):
        if not places[i]:
            continue
        x, y, z = places[i]
        got = ground(x, y + 10, z)
        if got and y - got[0] < 300:
            floor = got
            if y - got[0] < 60:
                starts.append((x, got[0] + 3, z, got[1][1] > 0.9))
        h, n = floor if got and y - got[0] < 300 else (y - 300, (0, 1, 0))
        tilt = n[1] < 0.999
        poses[i] = mo.pose(x, y, z, math.degrees(math.atan2(n[0], n[2])) if tilt else 0, math.degrees(math.acos(min(n[1], 1))) if tilt else 0,
                           high=(y - h) / DROP)
    if not starts:
        raise ValueError('a moving item box without ground')
    apart = lambda p: min((math.dist(p[:3], q) for q in taken), default=100)
    start = max(starts, key=lambda p: (p[3], min(apart(p), 80)))[:3]        # level ground first
    while start in taken:
        start = (start[0], start[1] + 0.5, start[2])
    return [Prop(kind, '', BOXES, (0, 0, 0), [start, (0, 0, 0), (0, 0, 0)], 0, poses=poses, first=-at.get(param[4], 0), step=step)]


def upright(n, size):
    """Rows of the matrix that stands a thing on ground with this normal."""
    side = mo.unit(cross(n, (0, 0, 1)))[0]
    return [mul(v, k) for v, k in zip((side, n, cross(side, n)), size)]


def dust(effects, far):
    """What the wheels throw up on the course's sorts of ground; far: a point as far out as the course goes, for the chunk's bounds."""
    return [Prop(0, file, DUST, far, mo_scale(1), 0, (n, len(mkds_sparks.SPARKS[file][1]), half)) for n in effects for file, half in mkds_sparks.DUST[n]]


def splashes(folder, s, falls):
    """What a kart does to the water, or lava, it falls into (func_0208d978): one for the player, with the wave, and two that the
    others share. They wait at the course's water level; the port moves them."""
    at = next(((k, p) for k, p, *_ in rows(s) if k in (1, 5, 0xE, 0xF)), None)
    path = folder / 'MapObj/water_efct.nsbca'
    if not at or not path.exists() or not find(folder, 'water_efct').exists():
        return []
    kind, pos = at
    count, big = len(mkds_anim.joints(path, m.nsbmd.load(find(folder, 'water_efct'))[0][0])), 0.7 if folder.name.startswith('old_koopa_agb') else 1
    near = {v for v, y in falls if v in (1, 2) and kind != 1 and -40 < y - pos[1] < 2}
    depth = 0 if any(v in (1, 2) and abs(y - pos[1]) < 2 for v, y in falls) else 10
    out = []
    for group in range(3):
        sets = Sets(DIVE, (depth, group, int(kind == 1), int(group > 0)))
        mine = [p for i, e in enumerate((0x37, 0x38) if count == 32 else (0x39,)) for p in burst(kind, pos, e, 10 * group + i, sets)]
        if not group:
            mine.append(Prop(kind, 'water_efct~water_efct', STILL, pos, mo_scale(big), 0, Rig([0, *range(count)], FADE),
                             [None] + [mo.pose()] * count, step=1, sets=sets))
        if near:                        # only some planes have a sound
            mine[0] = mine[0]._replace(sounds=(mkds_sounds.Cue(mkds_sounds.SHOT, 0xCE if 1 in near else 0x15D, 5 if group else 0, mkds_sounds.FIXED, (1,)),))
        out += mine
    return out


def burst(kind, pos, effect, seed, sets, starts=(1,), whole=0):
    """The drops or rings of a particle effect at a place on the water, at these steps of a motion of so many (0: as many as it takes)."""
    for i, start in enumerate(starts):
        for file, flat, size, late, poses in mkds_sparks.burst(effect, seed + 100 * i, mo.pose):
            track = [None] * (start + late) + poses
            axes = [(size, 0, 0), (0, 0, -size), (0, size, 0)] if flat else mo_scale(size)
            yield Prop(kind, file, STILL if flat else FACE, pos, axes, 0, (), track + [None] * max(whole - len(track), 1), step=2, sets=sets)


def find(folder, file):
    """The model of a name, with '#part', '@opacity' or '~what it is used for' behind it: the course's own or the race's."""
    file = re.split('[#@~]', file)[0] + '.nsbmd'
    own = folder / 'MapObj' / file
    if own.exists():
        return own
    race = folder.parent.parent / 'MainRace.carc.d/MapObj' / file
    return race if race.exists() else own


class Ground:
    """The floors below a point."""
    def __init__(self, faces, cell=200):
        self.cell, self.at = cell, {}
        for t, n, k in faces:
            if n[1] > 0.3:
                (x0, x1), (z0, z1) = ([int(f(p[a] for p in t) // cell) for f in (min, max)] for a in (0, 2))
                for i in range(x0, x1 + 1):
                    for j in range(z0, z1 + 1):
                        self.at.setdefault((i, j), []).append((t, n))

    def __call__(self, x, y, z):
        """-> (height, normal) of the highest floor under the point, or None."""
        best = None
        for t, n in self.at.get((int(x // self.cell), int(z // self.cell)), ()):
            side = [(b[0]-a[0]) * (z-a[2]) - (b[2]-a[2]) * (x-a[0]) for a, b in zip(t, t[1:] + t[:1])]
            if min(side) < 0 < max(side):
                continue
            h = t[0][1] - (n[0] * (x - t[0][0]) + n[2] * (z - t[0][2])) / n[1]
            if h <= y and (best is None or h > best[0]):
                best = h, n
        return best

    def height(self, *p):
        got = self(*p)
        return got and got[0]


# kind -> (file, width of the shadow (0: twice the hit shape), opacity); func_020e53ac's callers
SHADOWS = {0x1A3: ('move_tree', 0x54666 / FX, 14), 0x199: ('choropu', 0, 16), 0x19B: ('pukupuku', 0, 16), 0x1B0: ('IronBall', 80, 28),
           0x193: ('dossun', 60, 16), 0x198: ('mkd_ef_bubble', 0, 13),
           0x192: ('rock', 56, 16), 0x1B1: ('rock2', 56, 16), 0x13C: ('bakubaku', 200, 16)}


def shadow(p, ground, s):
    """The dark spot on the ground below something that jumps or moves."""
    spot = lambda dark, poses, axes: p._replace(file=f'obj_shadow@{dark}', behaviour=STILL, axes=axes, variant=0, params=(), poses=poses, hit=None,
                                                owner=0, flip=0, sounds=())
    if p.hit and (p.kind in VEHICLES or p.kind == 0xCF):        # as long and wide as they are: below them on their way, below the bob
        poses, last = [], None
        for i, k in enumerate(p.poses):
            if p.kind in VEHICLES:
                last = mo.pose(k[0], k[1] + 1.6, k[2], *k[3:])
            elif not i % p.step:
                x, y, z = (a + b for a, b in zip(p.pos, k))
                got = ground(x, y, z)
                last = got and mo.pose(k[0], got[0] + 1.6 - p.pos[1], k[2])
            poses.append(last)
        if any(poses):
            yield spot(16, poses, [mul(a, 2.7 * v / 10 / math.hypot(*a)) for a, v in zip(p.axes, (p.hit.size[0], 5, p.hit.size[2]))])
        return
    file, wide, dark = SHADOWS.get(p.kind, (None, 0, 0))
    if not file or not p.poses or not (p.file == file or p.kind == 0x1A3 and p.behaviour == CARD):
        return
    wide = wide * max(p.axes[0][0], 1) if p.kind == 0x193 else wide or 2 * (p.hit.size[0] if p.hit else 10)
    poses, last, hit = [], None, {}
    for i, k in enumerate(p.poses):
        if i % p.step or not k:
            poses.append(None if not k else poses[-1] if poses else None)
            continue
        x, y, z = (a + b for a, b in zip(p.pos, k))
        key = round(x, 1), round(y / 10), round(z, 1)
        if key not in hit:
            hit[key] = ground(x, y + 20, z)
        if not hit[key] or y - hit[key][0] > 400:
            poses.append(None)
            continue
        h, n = hit[key]
        share = min(1, max(0, 1 - (y - h - 20) / 256)) if p.kind != 0x1B0 else 1
        poses.append(mo.pose(x - p.pos[0], h + 1.6 - p.pos[1], z - p.pos[2], math.degrees(math.atan2(n[0], n[2])) if n[1] < 0.999 else 0,
                             math.degrees(math.acos(min(n[1], 1))) if n[1] < 0.999 else 0, wide=share) if share > 0.02 else None)
    if any(poses):
        yield spot(dark, poses, mo_scale(wide / 10))


def skeleton(folder, file):
    """The rigid parts of a model with a skeleton animation -> [poses of a part per frame], in the object's own space, MKDS units."""
    path = find(folder, file)
    model = m.nsbmd.load(path)[0][0]
    frames = mkds_anim.joints(path.with_name(file.split('~')[1] + '.nsbca') if '~' in file else path.with_suffix('.nsbca'), model)
    if not frames:
        return []
    drawn = []
    for nodes in frames:
        model.nodes = nodes
        drawn.append([(axes, at) for _, _, axes, at in mkds_sky.parts(model)])
    out = {}
    for i in range(len(drawn[0])):
        poses = [as_pose(*f[i]) for f in drawn]
        out.setdefault(tuple(poses), []).append(i)
    return [(meshes, poses) for poses, meshes in out.items()]


def as_pose(axes, at):
    """Rows and place of a part -> the pose that turned() in track_objects.c makes them of; depth rides on the texture number."""
    size = [math.hypot(*a) for a in axes]
    if mo.dot(cross(axes[0], axes[1]), axes[2]) < 0:
        size[0] = -size[0]
    a, b, c = (mo.mul(v, 1 / n) for v, n in zip(axes, size))
    pitch = math.asin(max(-1, min(1, -c[1])))
    deep = round(size[2] * 32) if abs(size[2] - abs(size[0])) > 0.01 else 0
    return mo.pose(*(v * 16 for v in at), *(round(math.degrees(v), 3) for v in (math.atan2(c[0], c[2]), pitch, math.atan2(a[1], b[1]))),
                   round(size[0], 4), round(size[1], 4), min(deep, 255) << 8)


# params of an object with a skeleton animation: its frame at each step, and how far apart samples may be
Rig = namedtuple('Rig', 'frames step')


def rig(p, folder):
    """An object with a skeleton animation -> itself without a model, and its parts."""
    if not isinstance(p.params, Rig):
        return [p]
    parts = skeleton(folder, p.file)
    if not parts:
        return [p._replace(params=())]
    out = [p._replace(file='', params=())]
    for meshes, poses in parts:
        if all(k == poses[0] for k in poses):
            track, step = [poses[0]] * 2, 1
        else:
            track, step = [poses[min(f, len(poses) - 1)] for f in p.params.frames], p.params.step
            if p.file.startswith('water_efct~'):        # fades as it spreads
                track = [k[:8] + (k[8] | f // FADE,) for k, f in zip(track, p.params.frames)]
        out.append(p._replace(file=f'{p.file}#{"_".join(map(str, meshes))}', behaviour=PART, params=(), poses=track, step=step, hit=None, sounds=(),
                              first=p.first if len(track) == len(p.poses or ()) else 0, owner=len(out), ride=None, floor=(),
                              sets=p.sets if p.sets and (len(track) == len(p.poses or ()) or p.sets.how == SUN) else None))
    return out



# func_020e1f54's tables: half width, height, half length; tyres' width, height, distance from the middle, size
VEHICLES = {0x195: ('bus_a', (21, 55, 55), (0x16333, 0x7800, 0x1F000, 0x2000)), 0x19A: ('car_a', (12, 20, 21), (0xC4CC, 0x4333, 0xB000, 0x1000)),
            0x19C: ('truck_a', (13, 40, 33), (0xD999, 0x4B33, 0x14000, 0x1333))}
STRIDE = 0, 5, 10, 15           # kuribo.nsbtp


def hazard(kind, pos, rot, size, path, param, n, group, ways, ground=lambda *p: None):
    """Things that move or hurt -> [Prop]. A path's points are absolute, so what follows one has no position."""
    zero = (0.0, 0.0, 0.0)
    flat = [(size[0], 0, 0), (0, size[1], 0), (0, 0, size[2])]
    one = [(1, 0, 0), (0, 1, 0), (0, 0, 1)]
    shape, (a, b, c) = group
    post = lambda does, fate=0, back=0, lift=0: Hit(POST, does, fate, back, (a * size[0], b * size[1], 0), lift)
    orb = lambda does, fate=0, back=0: Hit(SPHERE, does, fate, back, (a * size[0], 0, 0), 0)
    prop = lambda file, behaviour, at=zero, axes=flat, variant=0, **k: Prop(kind, file, behaviour, at, axes, variant, **k)
    if kind in VEHICLES and path:
        file, (x, y, z), _ = VEHICLES[kind]
        poses, when = mo.drive(path, param[0])
        hit = Hit(BOX, SPIN, 0, 0, (x * size[0], y * size[1] / 2, z * size[2]), y * size[1] / 2)
        _, high, far, _ = (v / FX for v in VEHICLES[kind][2])
        spin = lambda z: [mo.pose(y=high, z=z, pitch=k * 0x600 * 360 / 65536) for k in range(128)]      # func_020e2a74: an axle's pair
        return [prop(file, STILL, variant=max(param[2], 0), poses=poses, first=-when.get(param[1], 0), step=6, hit=hit),
                prop(f'car_tire~{file}', PART, poses=spin(far), step=8, owner=1), prop(f'car_tire~{file}', PART, poses=spin(-far), step=8, owner=2)]
    if kind == 0x193 and path:
        return [prop('dossun', STILL, axes=turned(rot, size), poses=mo.thwomp(path, param[1], param[0], size[1]), step=2, hit=post(CRUSH))]
    if kind == 0x191 and path:
        poses = mo.goomba(path, param[0], param[3], STRIDE)
        return [prop('kuribo', CARD, poses=poses, step=5, hit=post(SPIN, FLAT, 300 if not param[1] else 0))]
    if kind in (0x192, 0x1B1) and path:
        poses, first = mo.rock(path, param, size[1])
        return [prop('rock' if kind == 0x192 else 'rock2', STILL, axes=one, poses=poses, first=first, step=4,
                     hit=Hit(SPHERE, SPIN, 0, 0, (a, 0, 0), 0))]
    if kind == 0x19D:                   # snowman: hits go to the lower ball, the head falls and comes back
        return [prop('sman_bottom', CARD, pos, hit=post(SPIN, BROKEN, 300)),
                prop('sman_top', CARD, (pos[0], pos[1] + size[1] * 15.2, pos[2]), params=(0, size[1] * 13.2), owner=1,
                     hit=Hit(0, 0, HEAD, 300, zero, 0))]
    if kind == 0x199:
        poses, first = mo.mole(param[1], param[0])
        return [prop('choropu', FACE, pos, poses=poses, first=first, step=3, hit=orb(SPIN, KNOCKED, 300))]
    if kind == 0x19B:
        return [prop('pukupuku', FACE, pos, axes=[(size[0] * (-1 if n & 1 else 1), 0, 0), *flat[1:]], poses=mo.cheep(n, size[1]), step=4,
                     hit=orb(SPIN, KNOCKED, 300))]
    if kind == 0x198:
        return [prop('mkd_ef_bubble', FACE, pos, poses=mo.bubble(param[0]), first=n * 37 % 120, step=3, hit=orb(SPIN), flip=2)]
    if kind == 0x1A4:
        poses, first, at = mo.burner(param[0], param[1]), param[2], pos
        if path:                        # steady ones that wander
            f, poses, at, goal = mo.Follower(path, param[3] / 100), [], zero, path.count * (1 if path.wraps else 2)
            while goal:
                goal -= f.advance()
                poses.append(mo.pose(*f.line))
        return [prop('mkd_ef_burner', CARD, at, poses=poses, first=first, step=4, hit=post(SPIN, lift=-b * size[1]), flip=2)]
    if kind == 0x1A6:
        return [prop('ob_pakkun_sf', CARD, (pos[0], pos[1] + size[1] * 10, pos[2]), hit=post(SPIN, KNOCKED),
                     poses=[mo.pose(texture=k // 16) for k in range(32)], step=16, first=n % 32)]
    if kind == 0x1AA:
        lanes = [ways[i] for i in param[:7] if 0 <= i < len(ways)]
        mouth, frames, head, body, balls = mo.piranha(pos, rot[1], lanes, n)
        ball = Hit(SPHERE, SPIN, 0, 0, (15, 0, 0), 0)
        return [prop('PakkunBody', CARD, pos, poses=body, step=4), prop('PakkunZHead', FACE, pos, poses=head, step=4),
                prop('PakkunMouth', STILL, pos, turned(rot, size), poses=mouth, step=4, params=Rig(frames, 3))] + \
               [q for p in balls for q in [prop('ef_spit', FACE, axes=one, poses=p, step=3, hit=ball)] + trail(prop, 'ef_puff', 3, 13, 0, 1.0, 0.35)]
    if kind == 0x1AC and path:
        poses = mo.crab(path, n)
        return [prop('crab', CARD, poses=poses, step=8, hit=orb(SPIN, KNOCKED, 300)), prop('crab_hand', CARD, poses=poses, step=8, owner=1,
                                                                                         hit=Hit(0, 0, KNOCKED, 300, zero, 0))]
    if kind == 0x1A5 and path:
        return [prop('wanwan', STILL, poses=mo.chomp(path, param[0], size[1]), step=3, hit=orb(SPIN))]
    if kind == 0x196:
        poses, links = mo.tethered(param[0], size[1]), 8
        out = [prop('wanwan', STILL, pos, poses=poses, step=3, hit=orb(SPIN), sets=Sets(CHOMP, pos, param[1]), flip=param[0]), prop('wanwan_kui', CARD, pos, one)]
        for i in range(1, links):
            k = i / links
            out.append(prop('wanwan_chain', FACE, pos, one, step=6, sets=Sets(LINK, pos, 0, 0, k),
                            poses=[mo.pose(x * k, 5 + max(y - 5, 0) * k * k, z * k) for x, y, z, *_ in poses]))
        return out
    if kind == 0x154:
        return [prop('RainStar', STILL, pos, poses=[mo.pose(yaw=1.5 * k) for k in range(240)], step=60, flip=3)]
    if kind == 0x158 and path:
        return [prop('airship', STILL, poses=mo.airship(path, param[0]), step=15)]
    if kind == 0x1A1 and path:
        cannon, shots = mo.bullet(path)
        ahead = turned(rot, (1, 1, 1))[2]
        out = [prop('NsKiller1', STILL, axes=turned(rot, size), poses=cannon, step=8)]
        for lane in range(4):           # a bullet flies 600 steps: each lane has every fourth
            poses = [None] * len(cannon)
            for t, at in shots[lane::4]:
                for k in range(560):
                    poses[(t + k) % len(poses)] = mo.pose(*mo.add(mo.add(at, (0, 42, 0)), mo.mul(ahead, 6 * k)))
            if any(poses):
                out.append(prop('NsKiller2', STILL, axes=turned(rot, (1, 1, 1)), poses=poses, step=10, hit=Hit(SPHERE, SPIN, 0, 0, (15, 0, 0), 0)))
        return out
    if kind in (0x1B0, 0x1B3) and (path or kind == 0x1B3):
        big = 4                         # data_02167974
        poses, first = mo.ball(path, param, [], n) if path else (None, 0)
        return [prop('IronBall', FACE, (0, 40, 0) if path else (pos[0], pos[1] + 40, pos[2]), mo_scale(big), poses=poses, first=first, step=3,
                     hit=Hit(SPHERE, SPIN, 0, 0, (40, 0, 0), 0) if path else None)]
    if kind == 0x1A8:
        got = ground(pos[0], pos[1] + 20, pos[2])       # pictures: 0 at rest, one a step of bound.nsbtp on the way along a path
        poses = [mo.pose(texture=0)] * 2
        if path:
            f, poses = mo.Follower(path, 3), []
            while not (f.advance() and not f.segment and f.forward):
                poses.append(mo.pose(*f.curve, texture=1 + (len(poses) % 60) // 15))
        return [prop('bound', STILL, zero if path else pos, upright(got[1] if got else (0, 1, 0), size), poses=poses, step=5 if path else 1,
                     hit=Hit(POST, BUMP, WOBBLE, 0, (10 * size[0], 10 * size[1], 0), 10 * size[1]))]
    if kind in (0x1B4, 0x1B5):
        return [prop('cream' if kind == 0x1B4 else 'berry', STILL, pos, turned(rot, size),
                     hit=Hit(POST, BUMP, WOBBLE, 0, (10 * size[0], 10 * size[1], 0), 10 * size[1]))]
    if kind == 0x1AF:
        axes = turned(rot, (1, 1, 1))
        return [prop('fireball2', FACE, pos, poses=p, first=f, step=max(2, len(p) // 40), hit=Hit(SPHERE, SPIN, 0, 0, (15, 0, 0), 0))
                for p, f in mo.firebar(param[0], param[1], param[2], param[3], axes)]
    if kind == 0x1B2 and path:
        out = []
        for i in range(4):
            poses = [p[:3] + (side,) + p[4:] for p, side in mo.pokey(path, param[0], i)]
            hit = Hit(POST, SPIN, KNOCKED, 300 if not param[1] else 0, (a * size[0], b * size[1] / 2, 0), b * size[1] / 2)
            out.append(prop('sanbo_h' if i == 3 else 'sanbo_b', FACE, axes=one, poses=poses, step=5, owner=i,
                            hit=hit if not i else hit._replace(shape=0)))
        return out
    if kind == 0x1AD and path:
        poses, stops, balls = mo.sun(path, n, lambda *p: (ground(*p) or (None,))[0])
        if len(stops) > 6:
            raise ValueError('the sun waits at too many places')
        return [prop('sun', FACE, poses=poses, step=2, params=Rig(list(range(180)), 4), sets=Sets(SUN, tuple(stops)))] + \
               [q for at, turn_about, p in balls for q in
                [prop('ef_sun', FACE, axes=mo_scale(0.9), poses=[None] + p + [None], step=3, hit=Hit(SPHERE, SPIN, 0, 0, (10, 0, 0), 0),
                      sets=Sets(SHOT, (0, at, turn_about)))]
                + trail(prop, 'ef_flame', 5, 42, 6 * 16 / FX / 2, 1.1, 0.25)]
    if kind == 0x1A3 and path:
        poses = mo.walker(path, param[0])
        return [prop('move_tree', CARD, poses=poses, step=15, hit=post(SOLID, lift=b * size[1] / 2),
                     params=Rig(strides(poses, 60), 5))]
    if kind == 0x1A7:
        poo, lid = mo.manhole(param[0], n)
        return [prop('hole', STILL, pos), prop('poo', CARD, pos, poses=poo, step=5, hit=Hit(BOX, SPIN, 0, 0, (12, 7, 12), 0)),
                prop('cover', STILL, pos, poses=lid, step=5)]
    if kind == 0x13D:                   # ghosts about the player
        return [prop('teresa', FACE, pos, variant=GHOST * (i & 1), params=(GHOST,), poses=mo.haunts(100 * n + i, GHOST), step=6,
                     axes=[(size[0] * (-1 if i & 2 else 1), 0, 0), *flat[1:]], sets=Sets(HAUNT, pos, param[0])) for i in range(6)]
    if kind in (0x19E, 0x1A0):          # a coffin that opens, a cave: bats
        coffin = kind == 0x19E
        beat, rounds, start, count = (41, 9, 10, 3) if coffin else (50, 5, 20, 2)
        whole, axes, facing = beat * rounds + 230, turned(rot, size), rot[1] * 65536 / 360
        near = Sets(NEAR, pos, 1200, rot[1], math.cos(0x1F40 * math.tau / 65536))
        shots = [start + beat * i for i in range(rounds) for _ in range(count)]
        lanes = mo.bats(shots, n, whole, 10 if coffin else 8, facing, 0x3E8, 0.5, 2.125, (5, 5, 40), 40, 80, 440 - pos[1]) if coffin else \
            mo.bats(shots, n, whole, 8, facing, 0xBB8, 2, -0.625, (5, 5, 40), 15, 140, 440 - pos[1])
        out = [prop('basabasa', FACE, (pos[0], pos[1] + (25 if coffin else 35), pos[2]), one, poses=p, step=3, sets=near,
                    hit=Hit(SPHERE, SPIN, 0, 0, (8, 0, 0), 0)) for p in lanes]
        if coffin:
            frames = [0] + [k % beat for k in range(whole - 1)]
            frames[beat * rounds:] = [0] * (whole - beat * rounds)
            out.insert(0, prop('kanoke_64', STILL, pos, axes, poses=[mo.pose()] * whole, step=whole, sets=near, params=Rig(frames, 2),
                               hit=Hit(BOX, SOLID, 0, 0, tuple(v * k for v, k in zip((a, b, c), size)), b * size[1])))
        return out
    if kind == 0x13C:                   # the big fish jumps over the boards as the player comes by
        ahead = turned(rot, (1, 1, 1))[2]
        axes, poses = turned(rot, size), []
        for k in mo.leap():
            poses.append(k and mo.pose(*(k[2] * v for v in ahead[:1]), k[1], k[2] * ahead[2], 0, k[4]))
        near, seen = Sets(NEAR, tuple(p + 800 * v for p, v in zip(pos, ahead)), 800), [i for i, k in enumerate(poses) if k]
        waves, frames = [None] * len(poses), [0] * len(poses)       # model effect 3, where it leaves the water and where it falls in
        for i in (seen[0], seen[-1]):
            for k in range(39):
                waves[i + k], frames[i + k] = mo.pose(poses[i][0], 0, poses[i][2]), k
        spray = [q._replace(poses=[k and mo.pose(k[0] + poses[i][0], k[1], k[2] + poses[i][2], *k[3:]) for k in q.poses])
                 for i in (seen[0], seen[-1]) for e in (0x40, 0x41) for q in burst(kind, pos, e, i + e, near, (i,), len(poses))]
        return [prop('bakubaku', STILL, pos, axes, poses=poses, step=2, sets=near),
                prop(SPLASH, STILL, pos, turned(rot, (5.5,) * 3), poses=waves, step=2, sets=near, params=Rig(frames, FADE)), *spray]
    if kind == 0x140:
        return [prop('chandelier', CARD, pos, params=Rig(list(range(361)), 6), poses=[mo.pose()] * 361, step=361, first=n * 97 % 361)]
    if kind in (0x151, 0x152):
        count, r = (181, 121)[kind - 0x151], random.Random(n)
        frames = [f for _ in range(4) for f in [0] * (0x3C + r.randrange(0x78)) + list(range(count))]
        return [prop(f'picture{kind - 0x150}', STILL, pos, turned(rot, size), params=Rig(frames, 3), poses=[mo.pose()] * len(frames), step=len(frames))]
    if kind == 0x66:                    # an unseen post
        return [prop('', STILL, pos, hit=post(SOLID, lift=b * size[1] / 2))]
    if kind == 0x67:
        return [prop('woodbox1', STILL, (pos[0], pos[1] + 10 * size[1], pos[2]), turned(rot, size),
                     hit=Hit(BOX, SOLID, GONE, 300, tuple(10 * k for k in size), 0))]
    return platform(kind, pos, rot, size, path, param, n, prop, group)


SPLASH, FADE = 'water_efct~bk_wave', 3          # steps per opacity


def trail(prop, file, count, life, rise, large, small):
    """What a flying fireball, the object before, leaves behind: each grows from large to small and rises (MKDS units per step
    squared) for life steps. Several take turns."""
    return [prop(file, TRAIL, axes=mo_scale(1), owner=i + 1, params=(life, life * i // count, rise, large, small, len(mkds_sparks.SPARKS[file][1])))
            for i in range(count)]


def strides(poses, count):
    """UpdateMoveTree: the frame of the walk at each step; it stops at the end of a stride when the tree does."""
    out, f = [], 0
    for a, b in zip(poses, poses[1:] + poses[:1]):
        f = (f + 1) % count if a != b or f else 0
        out.append(f)
    return out


def platform(kind, pos, rot, size, path, param, n, prop, group):
    """Things to drive on that move, and what goes with them."""
    axes, one = turned(rot, size), turned(rot, (1, 1, 1))
    if kind in TURNING:
        file, radius, long = TURNING[kind]
        if kind == 0xCB and param[5]:
            file = 'gear_black'
        ride = (DISC, radius * size[0], 0, 0) if kind in (0xCB, 0xD0) else (LOG, radius * size[0], -long * size[1], 0) if kind == 0xD1 else None
        poses = [mo.pose(yaw=a) for a in mo.turner(*param[:5])]
        return [prop(file, STILL, pos, axes, poses=poses, step=max(6, len(poses) // 400), ride=ride)]
    if kind == 0xCA and path:
        w, d = 400 * size[0], 175 * size[2]
        return [prop('koopa_block', STILL, axes=axes, poses=mo.block(path, param[0]), step=5, ride=(PLATE, w, -d, d),
                     floor=sheet(400, -175, 175), hit=Hit(BOX, SOLID, 0, 0, (w, 42 * size[1], d), -58 * size[1]))]     # its sides
    if kind == 0xCC:
        poses = [mo.pose(pitch=-a) for a in mo.drawbridge(*param[:4])]
        frames = [min(round(-2 * k[4]), 89) for k in poses]
        return [prop('bridge', STILL, pos, axes, poses=poses, step=5, params=Rig(frames, 5), ride=(PLATE, 90 * size[0], -50 * size[2], 350 * size[2]),
                     floor=sheet(90, -50, 350, 0),     # a slab: its end and sides stop karts, a little below the road on it
                     hit=Hit(BOX, SOLID, 0, 0, (90 * size[0], 10 * size[1], 175 * size[2]), -20 * size[1], 0, 175 * size[2]))]
    if kind == 0xCD:
        shape, (a, b, c) = group
        poses = [mo.pose(yaw=v) for v in mo.turner(*param[:5])]
        hit = Hit(BOX, SPIN, 0, 0, (a * size[0], b * size[0], c * size[2] / 2), 0, 0, c * size[2] / 2)
        return [prop('second_hand', STILL, pos, axes, poses=poses, step=8, hit=hit)]
    if kind == 0xCF:
        poses = [mo.pose(roll=v) for v in mo.pendulum(*param[:2])]
        bob = []                        # the bob on its own: hits are looked for around an object's position
        for v in mo.pendulum(*param[:2]):
            a = math.radians(v)
            down = mo.mul((math.sin(a) * one[0][0] - math.cos(a) * one[1][0], math.sin(a) * one[0][1] - math.cos(a) * one[1][1],
                           math.sin(a) * one[0][2] - math.cos(a) * one[1][2]), 500 * size[1])
            bob.append(mo.pose(*down))
        return [prop('pendulum', STILL, pos, axes, poses=poses, step=6),
                prop('', STILL, pos, one, poses=bob, step=6, hit=Hit(BOX, SPIN, 0, 0, (100 * size[0], 100 * size[0], 50 * size[2]), 0))]
    if kind == 0x1A9:
        side = -1 if param[0] == 1 else 1
        poses, frame = [], 0
        for k, on in mo.flipper(n):     # the arrows on it run while it swings, in frames 1 to 32
            frame = frame % 32 + 1 if on else 0
            poses.append(mo.pose(yaw=side * (45 - 2 * k), wide=side, texture=(frame + 1) // 2))
        return [prop('flipper', STILL, pos, axes, poses=poses, step=2, hit=Hit(BOX, BUMP, 0, 0, (125, 60, 50), 0, -75))]
    if kind == 0xD2:
        poses = [mo.pose(pitch=a) for a in mo.drums(*param[:5], 7)[round(pos[0] / 160) % 3]]
        return [prop('dram', STILL, pos, axes, poses=poses, step=5)]
    return []


# kind -> (model, radius, length); func_020e3ef4's table
TURNING = {0xCB: ('gear_white', 300, 0), 0xCE: ('test_cylinder', 299, 0), 0xD0: ('rotary_room', 472, 0), 0xD1: ('rotary_bridge', 80, 2150)}


def sheet(wide, near, far, cuts=0):
    """A level rectangle as two triangles, corners in the object's own space."""
    a, b, c, d = (-wide, 0, near), (-wide, 0, far), (wide, 0, far), (wide, 0, near)
    return (a, b, c), (a, c, d)


def world(prop, k, p):
    """Point p of an object's own space at pose k -> MKDS world; as turned() in track_objects.c."""
    x, y, z, yaw, pitch, roll, wide, high, _ = k
    cx, sx, cy, sy, cz, sz = (f(math.radians(a)) for a in (pitch, yaw, roll) for f in (math.cos, math.sin))
    l = [(wide * (cz * cy + sz * sx * sy), wide * sz * cx, wide * (-cz * sy + sz * sx * cy)),
         (high * (-sz * cy + cz * sx * sy), high * cz * cx, high * (sz * sy + cz * sx * cy)), (cx * sy, -sx, cx * cy)]
    q = [sum(p[r] * l[r][c] for r in range(3)) for c in range(3)]
    return tuple(sum(q[r] * prop.axes[r][c] for r in range(3)) + prop.pos[c] + (x, y, z)[c] for c in range(3))


def platform_faces(objects, sides=24):
    """Collision of the platforms, MKDS units: [(triangle, normal, kind)]. Floors that move come where they rest, or halfway, and are
    marked by the kind MOVING."""
    for o in objects:
        zero = mo.pose()
        if o.floor:
            still = min(o.poses, key=lambda k: abs(k[4])) if o.kind == 0xCC else mo.pose(*(
                (min(k[a] for k in o.poses) + max(k[a] for k in o.poses)) / 2 for a in range(3)))
            tris = [(tuple(world(o, still, p) for p in t), MOVING) for t in o.floor]
        elif o.kind in TURNING:
            _, radius, long = TURNING[o.kind]
            ring = [(radius * math.sin(math.tau * k / sides), radius * math.cos(math.tau * k / sides)) for k in range(sides + 1)]
            if o.kind == 0xD1:          # the upper side of the log, in short pieces: the game misses long thin triangles
                level = world(o, zero, (0, 0, 0))[1]
                own = [t for (a, b), (c, d) in zip(ring, ring[1:]) if world(o, zero, ((a + c) / 2, 0, (b + d) / 2))[1] > level + radius * 0.3
                       for k in range(-10, 0) for y, e in ((long * k / 10, long * (k + 1) / 10),)
                       for t in (((a, y, b), (a, e, b), (c, e, d)), ((a, y, b), (c, e, d), (c, y, d)))]
            else:
                own = [((0, 0, 0), (a, 0, b), (c, 0, d)) for (a, b), (c, d) in zip(ring, ring[1:])]
            tris = [(tuple(world(o, zero, p) for p in t), WALL_KIND if o.kind == 0xCE else 0) for t in own]
        else:
            continue
        for t, k in tris:
            n = cross(mo.sub(t[1], t[0]), mo.sub(t[2], t[0]))
            n = mo.unit(n)[0]
            if (mo.dot(n, o.axes[1]) if o.kind == 0xCE else n[1]) < 0:      # the game wants corners and normal to agree
                t, n = (t[0], t[2], t[1]), mo.mul(n, -1)
            if o.kind == 0xCE or n[1] > 0.5:
                yield t, n, k


MOVING = 'moving'
cross = lambda a, b: (a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0])


def moving(objects):
    """-> [(object, triangle at its first pose, x and z range of the whole motion)], MKDS units."""
    for o in objects:
        at = o.poses[::o.step] if o.floor else ()
        for t in o.floor:
            every = [world(o, k, p) for k in at for p in t]
            yield o, tuple(world(o, at[0], p) for p in t), tuple(f(v[a] for v in every) for a in (0, 2) for f in (min, max))


def mo_scale(k):
    return [(k, 0, 0), (0, k, 0), (0, 0, k)]


def walls(objects, donors, sides=6):
    """The trunks as collision walls, MKDS units: only things that stand still and that MKDS gives a cylinder."""
    for kind, _, behaviour, pos, axes, *_ in objects:
        shape, xyz = sizes(donors).get(kind, (0, ()))
        if behaviour != CARD or shape != 2 or kind not in SCENERY:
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
    path = find(folder, file)
    models, textures, palettes = m.nsbmd.load(path)
    model = models[0]
    if file == 'flipper':               # one of the two is mirrored
        for mt in model.mats:
            mt.poly_attr |= 0xC0
    if '_water' in file:
        alpha = next(w[9 if file.endswith('A') else 10] for w in WATERS.values() if file.startswith(w[0] + '_water'))
        for mt in model.mats:           # InitWaterModels
            if file.endswith('A') or mt.name == 'waterC':
                mt.poly_attr = mt.poly_attr & ~0x1F0000 | alpha << 16
    if '@' in file:
        for mt in model.mats:
            mt.poly_attr = mt.poly_attr & ~0x1F0000 | int(file.split('@')[1]) << 16
    swaps = mkds_anim.swaps(path.with_suffix('.nsbtp'), model)
    return model, textures, palettes, swaps


GLOW = 10       # func_02084968: emission 0x294A


def lamp(n):
    """DrawRaceWorld lights map objects along the view, slanting down. Colours are fixed here, so a wall gets what it has on average
    while it faces the camera."""
    return max(0.0, 0.7 * n[1]) + 0.5 * math.hypot(n[0], n[2])


def meshes_of(folder, file, letters, images, pals):
    """-> ([(material, primitives)], {place in that list: [materials of the variants]})."""
    if file in mkds_sparks.SPARKS:
        mats, prims, image, pal = mkds_sparks.mesh(folder.parent.parent / 'MainEffect.carc.d/RaceEffect.spa', file, next(letters))
        images.append(image)
        pals.append(pal)
        return [(mats[0], prims)], {0: mats}
    model, textures, palettes, swaps = load(folder, file)
    mats, oimages, opals = m.materials(model, textures, palettes, 16, solid=True)
    if None in mats:
        raise ValueError(f'{file}: missing texture')
    letter = next(letters)
    for mat in mats:
        mat['tex'], mat['pal'] = letter + mat['tex'][1:], letter + mat['pal'][1:]
        if '_water' in file:         # polygon IDs 1 and 2 in MKDS: each sheet covers itself once, C shows over A
            mat['poly_attr'] = mat['poly_attr'] & ~0x3F000000 | (0x31 if file.endswith('A') else 0x32) << 24
    images += [(letter + n[1:], *rest) for n, *rest in oimages]
    pals += [(letter + n[1:], d) for n, d in opals]
    meshes, turns = [], {}
    only = set(map(int, file.split('#')[1].split('_'))) if '#' in file else None
    for i, (mi, me, axes, at) in enumerate(mkds_sky.parts(model)):
        if only is not None:            # the port places the part
            if i not in only:
                continue
            axes, at = [(1, 0, 0), (0, 1, 0), (0, 0, 1)], (0, 0, 0)
        mat = mats[mi]
        if '~' in file and file.split('~')[1] in TYRES:
            wide, _, _, size = (v / FX for v in TYRES[file.split('~')[1]])
            axes, at = [(wide, 0, 0), (0, size, 0), (0, 0, size)], (0, 0, 0)
        place = lambda p: tuple(sum(p[r] * axes[r][c] for r in range(3)) + at[c] * 16 for c in range(3))
        prims = m.mesh_prims(model.meshes[me].dl, model.up_scale * 16, mat['tscale'], mat['dif'], [a + GLOW for a in mat['amb']], lamp)
        if mi in swaps:
            turns[len(meshes)] = [mats[k[1]] for k in swaps[mi][1]]
        if file == 'teresa':            # both pictures at every opacity
            turns[len(meshes)] = [dict(t, poly_attr=t['poly_attr'] & ~0x3F1F0000 | (0x33 + k) << 24 | round(26 * (k + 1) / GHOST) << 16)
                                  for t in turns[len(meshes)] for k in range(GHOST)]
        if looks(folder, file):
            swap = lambda f: next(mats[k[1]] for k in reversed(swaps[mi][1]) if k[0] <= f) if mi in swaps else mat
            turns[len(meshes)] = [swap(k.frame) for k in looks(folder, file)]
        if file.startswith('water_efct~'):
            path = find(folder, file).with_name(re.split('[~#]', file)[1] + '.nsbma')
            fade = mkds_anim.fades(path) if path.exists() else {}
            fade = fade.get(model.mats[mi].name, [31] * max(map(len, fade.values()), default=39))
            turns[len(meshes)] = [dict(mat, poly_attr=mat['poly_attr'] & ~0x3F1F0000 | (0x3A + mi) << 24 | max(a, 1) << 16) for a in fade[::FADE]]
        meshes.append((mat, [(typ, [(place(p), st, c) for p, st, c in vs]) for typ, vs in prims]))
    return meshes, turns


TYRES = {file: spec for file, _, spec in VEHICLES.values()}
Look = namedtuple('Look', 'frame wide side up tint', defaults=(1, 0, 0, None))     # texture: S scale, shifts in 1/16 texels; colour


@functools.cache
def looks(folder, file):
    """The pictures of an object whose texture slides, [Look]; else nothing. An object's flip says how many steps each stays, or its
    poses which one it shows."""
    path = find(folder, file).with_suffix('.nsbta')

    def slid(w, h, frames):          # a course without the slide keeps the swapped pictures
        got = [Look(i, *k) for i, k in enumerate(mkds_anim.shifts(path, w, h))] if path.exists() else []
        return got if len(got) >= frames else [Look(i) for i in range(frames)] if file == 'flipper' else []
    if file in ('mkd_ef_burner', 'mkd_ef_bubble'):
        return [Look(i, *k) for i, k in enumerate(mkds_anim.flames(path))][::2]
    if file == 'RainStar':
        return slid(8, 128, 120)[:120:3]
    if file == 'flipper':
        return slid(32, 32, 33)[:1] + slid(32, 32, 33)[1:33:2]
    if file in mkds_sparks.SPARKS:
        return [Look(i, tint=r | g << 5 | b << 10) for i, (r, g, b) in enumerate(mkds_sparks.SPARKS[file][1])]
    return []


def samples(poses, step, scale, card):
    """A motion as the port reads it: {steps, steps between samples, samples, 0}, then x, y, z (fx32, world), yaw (cards: shift
    to the side, 1/64 units), pitch, roll (65536 a turn), width (0: hidden), height (fx12), texture."""
    angle = lambda a: (round(a * 65536 / 360) + 0x8000 & 0xFFFF) - 0x8000
    keys = poses[::step]
    out = bytearray(struct.pack('<4I', len(poses), step, len(keys), 0))
    for k in keys:
        x, y, z, yaw, pitch, roll, wide, high, texture = k or mo.pose(wide=0)
        out += struct.pack('<3i5hH', *(round(v * scale * FX) for v in (x, y, z)), round(yaw * scale * 64) if card else angle(yaw),
                           angle(pitch), angle(roll), round(wide * FX), round(high * FX), texture)
    return bytes(out)


def write(objects, folder, scale, images, pals, letters, first_floor=0):
    """-> (tNd, tNm) of the objects' chunk; adds their textures to images and pals. first_floor: number of the first
    triangle of moving() in the collision."""
    batches, models, spans = [], {}, []
    for file in dict.fromkeys(o.file for o in objects if o.file) or ['obj_shadow@16']:     # a list needs a model, even unused
        meshes, turns = meshes_of(folder, file, letters, images, pals)
        reach = max(abs(c) for _, prims in meshes for _, vs in prims for v in vs for c in v[0])
        size = 2.0 ** math.ceil(math.log2(max(reach, 1) / LIMIT))
        count = max([len(mats) for mats in turns.values()] or [1])
        variants = []
        for v in range(count):
            first = len(batches)
            for i, (mat, prims) in enumerate(meshes):
                if i in turns:
                    mat = turns[i][min(v, len(turns[i]) - 1)]
                look = (looks(folder, file) or [Look(0)] * count)[v]
                batches.append((mat, [(typ, [(mul(p, 1 / size), (round(st[0] * look.wide + look.side), round(st[1] + look.up)),
                                              c if look.tint is None else look.tint) for p, st, c in vs]) for typ, vs in prims]))
            variants.append((first, len(batches)))
        models[file] = len(spans), count, size, reach
        spans += variants
    models[''] = 0xFFFF, 1, 1.0, 0.0        # nothing to see
    # room for the list the port builds: 15 words of matrix per object + its pieces
    words = lambda file: max(sum(batch_words(b) for b in batches[a:e]) for a, e in spans[models[file][0]:models[file][0] + models[file][1]]) if file else 0
    room = sum(15 + words(o.file) for o in objects) + 1 + DUST_MOST * max([15 + words(o.file) for o in objects if o.behaviour == DUST], default=0)
    far = [max(abs(c) for c in o.pos) + models[o.file][3] * max(math.hypot(*a) for a in o.axes) + (o.params[0] if o.behaviour == WATER else 0)
           + max((max(abs(c) for c in p[:3]) for p in o.poses or () if p), default=0) for o in objects]
    edge = max(far) * scale
    starts = []
    dl, remap, _, _ = m.write_tnd(batches, 0, room=room, starts=starts, bounds=((-edge,) * 3, (edge,) * 3))
    if sum(len(d) for _, _, d in images) > 524288 or sum((len(d)+15) & ~15 for _, d in pals) > 131072:
        raise ValueError('texture page overflow')
    length = struct.unpack_from('<I', dl, 0x4B8)[0]
    if len(dl) != 0x4BC + length:
        raise ValueError('sliding textures on objects')
    if struct.unpack_from('<I', dl, 0x42C)[0] > 63:        # the game's index of materials by name, full in many a chunk; the port
        dl = bytearray(dl)                                 # needs its last entry (MARK)
        struct.pack_into('<I', dl, 0x42C, 63)
    table = bytearray(struct.pack('<4I', MAGIC, room * 4, len(spans), len(objects)))
    for a, e in spans:
        table += struct.pack('<2I', starts[a], starts[e])
    floors, corners = len(table) + OBJECT * len(objects), bytearray()
    motions, at = {}, floors + 36 * sum(len(o.floor) for o in objects)
    for i, o in enumerate(objects):
        first, count, size, _ = models[o.file]
        last = count - 1 - o.variant % count    # some courses lack the list of an object's pictures
        if max((k[8] & 255 for k in o.poses or () if k), default=0) > last:
            o = o._replace(poses=[k and k[:8] + (k[8] & ~255 | min(k[8] & 255, last),) for k in o.poses])
        table += struct.pack('<2I', o.behaviour, first + o.variant % count)
        table += struct.pack('<12i', *(round(c * scale * FX) for c in o.pos), *(round(c * size * scale * FX) for a in o.axes for c in a))
        params = o.params
        if o.behaviour == PART:         # this piece's size, and the axes of what it hangs on per world unit
            k = objects[i - o.owner]
            params = struct.unpack('<2i', struct.pack('<2f', size / models[k.file][2], 1 / (models[k.file][2] * scale)))
        if o.behaviour == TRAIL:
            params = [*params[:2], *(round(v) for v in (params[2] * scale * FX * 256, params[3] * FX, params[4] * FX)), params[5]]
        if o.sets and o.sets.how == SUN and o.behaviour != PART:
            params = o.sets.centre
        if o.behaviour == WATER:
            params = [round(p * scale * FX) for p in params[:2]] + list(params[2:])
        hit = o.hit or Hit(0, 0, 0, 0, (0, 0, 0), 0)
        if o.hit:
            params = hit.back, round((list(params) + [0, 0])[1] * scale * FX)
        table += struct.pack('<6i', *(list(params) + [0] * 6)[:6])
        track = 0
        if o.poses:
            data = samples(o.poses, o.step, scale, o.behaviour in (CARD, FACE))
            if data not in motions:
                motions[data] = at + sum(map(len, motions))
            track = motions[data]
        table += struct.pack('<3I4iI', track, -o.first % len(o.poses) if track else 0, hit.shape | hit.does << 4 | hit.fate << 8,
                             *(round(c * scale * FX) for c in hit.size), round(hit.lift * scale * FX), i - o.owner)
        what, *reach = o.ride or (0, 0, 0, 0)
        table += struct.pack('<2iI3i', *(round(c * scale * FX) for c in (hit.aside, hit.ahead)), what, *(round(c * scale * FX) for c in reach))
        table += struct.pack('<3I', first_floor if o.floor else 0, len(o.floor), floors + len(corners) if o.floor else 0)
        sets = o.sets or Sets(0, (0, 0, 0), 0, 0, 0)
        flip = round(o.flip * scale * FX) if sets.how == CHOMP else (count if o.flip else 0) | o.flip << 8
        if sets.how == DIVE:
            depth, group, moves, others = sets.centre
            table += struct.pack('<7i', sets.how, round(depth * scale * FX), group,
                                 next(k for k, q in enumerate(objects) if q.behaviour == WATER) + 1 if moves else 0, others, 0, flip)
        elif sets.how in (SUN, SHOT):
            table += struct.pack('<7i', sets.how, *(sets.centre if sets.how == SHOT else (0, 0, 0)), 0, 0, flip)
        else:
            table += struct.pack('<7i', sets.how, *(round(v * scale * FX) for v in (sets.centre[0], sets.centre[2], sets.radius)),
                                 round(sets.facing * 65536 / 360) & 0xFFFF, round(sets.cosine * FX), flip)
        first_floor += len(o.floor)
        for t in o.floor:               # as the pieces' vertices, but finer
            corners += struct.pack('<9i', *(round(c / size * (1 << 20)) for p in t for c in p))
    dl = bytearray(dl)
    struct.pack_into('<2I', dl, MARK, MAGIC, length)
    return bytes(dl) + bytes(table) + bytes(corners) + b''.join(motions), remap


def batch_words(batch):
    """Upper bound of the words write_tnd makes of a batch."""
    return 16 + sum(6 + 5 * len(vs) for _, vs in batch[1])
