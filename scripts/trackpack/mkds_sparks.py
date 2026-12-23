"""Particle pictures of Mario Kart DS (MainEffect/RaceEffect.spa, Nitro SPL): the few that map objects use as flying flames.

File: ' APS', version, u16 effects, u16 textures ..., bytes of effects and textures, offset of the textures. A texture: ' TPS',
parameter, offsets of texels and palette ...; an effect is only read here for its picture's number (kept in SPARKS)."""
import functools
import math
import random
import struct
from collections import namedtuple

# name -> (texture, [vertex colours over its life]). Effect 0x35: the sun's fireball, 0x33: the Piranha Plant's,
# 0x34 and the children of 0x33: flames left behind
LOOKS = 8               # pictures over the life of a drop or ring


def over(age, points):
    """The value at an age (0..1) between points (age, value)."""
    for (a, v), (b, w) in zip(points, points[1:]):
        if age <= b:
            return v + (w - v) * max(age - a, 0) / (b - a) if b > a else w
    return points[-1][1]


ages = [(k + 0.5) / LOOKS for k in range(LOOKS)]
fade = lambda most, until: [round(over(a, [(0, most), (until / 255, most), (1, 0)])) for a in ages]     # opaque until so many 255ths of its life
ember = [tuple(round(over(a, [(0, h), (50/255, h), (160/255, b), (1, e)])) for h, b, e in zip((31, 28, 17), (31, 19, 6), (31, 0, 0))) for a in ages]
# with a third list: how opaque each picture is
SPARKS = {'ef_drop': (9, [(31, 31, 31)] * LOOKS, fade(31, 200)), 'ef_spray': (9, [(31, 31, 31)] * LOOKS, fade(31, 120)),
          'ef_ember': (9, ember, fade(31, 180)), 'ef_ring': (20, [(31, 31, 31)] * LOOKS, fade(26, 128)),
          'ef_sun': (21, [(31, 29, 20)]), 'ef_spit': (23, [(31, 30, 19)]),
          'ef_flame': (22, [(31, 27, 9), (31, 22, 7), (31, 17, 5), (31, 11, 3), (30, 5, 1), (30, 0, 0)]),
          'ef_puff': (22, [(31, 5, 0)])}
SIZE = 16               # MKDS units per unit of an effect's scale, from the middle to the edge

# What flies when something breaks the surface of water or lava: file, how many, evenly around a circle of this radius, speed outwards
# and up, how much the speed varies, pull down, share of the speed kept, size, how much it varies, times as wide, its growth, life, random push
Spray = namedtuple('Spray', 'file count radius out up vary pull keep size sizes wide grow life push')
SPRAYS = {0x37: Spray('ef_drop', 5, 0.4, 0.063, 0.24, 20, 61, 1, 0.4, 60, 1, [(0, 1)], 25, (40, 102, 40)),
          0x39: Spray('ef_ember', 5, 0.3, 0.05, 0.16, 0, 16, 499/512, 0.4, 40, 1, [(0, 0.5), (1, 2)], 50, (0, 114, 0)),
          0x41: Spray('ef_spray', 3, 1, 0.36, 1.2, 30, 139, 494/512, 2.5, 60, 2, [(0, 0.6), (1, 1.4)], 45, (0, 409, 0))}
RINGS = {0x38: (0.8, (0, 16, 32), 0.2), 0x40: (6.5, (0,), 0.7)}         # size, steps at which one starts to spread, its first size
RING_LIFE = 40


def burst(effect, seed, pose):
    """-> [(file, lies flat, size, steps before it starts, poses)], MKDS units from the place on the surface."""
    r = random.Random(seed)
    if effect in RINGS:
        size, starts, first = RINGS[effect]
        for start in starts:
            turn, spin = r.uniform(0, 360), r.uniform(200, 852) * 360 / 65536 * r.choice((-1, 1))
            grow = [over(k / RING_LIFE, [(0, first), (200/255, 2.0), (1, 2.4)]) for k in range(RING_LIFE)]
            yield 'ef_ring', True, size, start, [pose(0, 0.8, 0, roll=(turn + spin * k) % 360, wide=g, high=g, texture=k * LOOKS // RING_LIFE)
                                                 for k, g in enumerate(grow)]
        return
    s = SPRAYS[effect]
    for i in range(s.count):
        a = math.tau * i / s.count
        way = math.sin(a), 0, math.cos(a)
        out, up = (v * (1 + r.uniform(-1, 1) * s.vary / 256) for v in (s.out, s.up))
        at, v = [w * s.radius for w in way], [w * out + p * r.uniform(-1, 1) / 4096 for w, p in zip(way, s.push)]
        v[1] += up
        poses, big = [], 1 - r.random() * s.sizes / 256
        for k in range(s.life):
            g = big * over(k / s.life, s.grow)
            poses.append(pose(*(c * SIZE for c in at), wide=g * s.wide, high=g, texture=k * LOOKS // s.life))
            v = [c * s.keep for c in v]
            v[1] -= s.pull / 4096
            at = [c + d for c, d in zip(at, v)]
        yield s.file, False, s.size, 0, poses


@functools.cache
def texture(path, n):
    """-> (GX texture parameter without address, texels, palette)"""
    d = path.read_bytes()
    count, at = struct.unpack_from('<H', d, 10)[0], struct.unpack_from('<I', d, 24)[0]
    if d[:4] != b' APS' or n >= count:
        raise ValueError(f'{path.name}: no picture {n}')
    for _ in range(n):
        at += struct.unpack_from('<I', d, at + 28)[0]
    magic, p, texels, colours, size = struct.unpack_from('<4s4I', d, at)
    if magic != b' TPS' or p & 15 not in (1, 6) or texels != 64 << (p >> 4 & 15) + (p >> 8 & 15):
        raise ValueError(f'{path.name}: picture {n} is not one of 8 bits a texel')
    wide, high, texels = 8 << (p >> 4 & 15), 8 << (p >> 8 & 15), d[at + 32:at + 32 + texels]
    if p >> 14 & 1:                     # half of a picture, or a quarter: the other side is its mirror image
        texels = b''.join(row + row[::-1] for row in (texels[y * wide:(y + 1) * wide] for y in range(high)))
        wide, p = wide * 2, p + 0x10
    if p >> 15 & 1:
        texels += b''.join(texels[y * wide:(y + 1) * wide] for y in reversed(range(high)))
        p += 0x100
    return (p & 15) << 26 | (p >> 4 & 15) << 20 | (p >> 8 & 15) << 23 | (p >> 16 & 1) << 29, \
        texels, d[at + colours:at + colours + size]


def mesh(path, file, letter):
    """-> ([material per picture], one square facing the camera, image, palette) as mkds_objects.meshes_of makes them."""
    n, tints, *alphas = SPARKS[file]
    param, texels, palette = texture(path, n)
    w, h = 8 << (param >> 20 & 7), 8 << (param >> 23 & 7)
    name = letter + file
    mat = dict(tex=name, pal=name + '_pl', w=w, h=h, poly_attr=0x081F80C0, dl_teximage=0, flip=0, dif=[31.0] * 3, amb=[31.0] * 3,
               tscale=(1.0, 1.0), toff=0.0)
    square = [((x * SIZE, y * SIZE, 0.0), (w * 8 * (1 + x), h * 8 * (1 - y)), 0x7FFF) for x, y in ((-1, 1), (-1, -1), (1, -1), (1, 1))]
    mats = [dict(mat, poly_attr=0x80C0 | (10 if file == 'ef_ring' else 9) << 24 | max(a, 1) << 16) for a in alphas[0]] if alphas else [mat] * len(tints)
    return mats, [(1, square)], (name, param, texels), (name + '_pl', palette)
