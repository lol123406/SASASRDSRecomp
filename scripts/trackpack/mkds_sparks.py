"""Particle pictures of Mario Kart DS (MainEffect/RaceEffect.spa, Nitro SPL): the few that map objects use as flying flames.

File: ' APS', version, u16 effects, u16 textures ..., bytes of effects and textures, offset of the textures. A texture: ' TPS',
parameter, offsets of texels and palette ...; an effect is only read here for its picture's number (kept in SPARKS)."""
import functools
import struct

# name -> (texture, [vertex colours over its life]). Effect 0x35: the sun's fireball, 0x33: the Piranha Plant's,
# 0x34 and the children of 0x33: flames left behind
SPARKS = {'ef_sun': (21, [(31, 29, 20)]), 'ef_spit': (23, [(31, 30, 19)]),
          'ef_flame': (22, [(31, 27, 9), (31, 22, 7), (31, 17, 5), (31, 11, 3), (30, 5, 1), (30, 0, 0)]),
          'ef_puff': (22, [(31, 5, 0)])}
SIZE = 16               # MKDS units per unit of an effect's scale, from the middle to the edge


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
    return (p & 15) << 26 | (p >> 4 & 15) << 20 | (p >> 8 & 15) << 23 | (p >> 16 & 1) << 29, \
        d[at + 32:at + 32 + texels], d[at + colours:at + colours + size]


def mesh(path, file, letter):
    """-> (material, one square facing the camera, image, palette, [colour per picture]) as mkds_objects.meshes_of makes them."""
    n, tints = SPARKS[file]
    param, texels, palette = texture(path, n)
    w, h = 8 << (param >> 20 & 7), 8 << (param >> 23 & 7)
    name = letter + file
    mat = dict(tex=name, pal=name + '_pl', w=w, h=h, poly_attr=0x081F00C0, dl_teximage=0, flip=0, dif=[31.0] * 3, amb=[31.0] * 3,
               tscale=(1.0, 1.0), toff=0.0)
    square = [((x * SIZE, y * SIZE, 0.0), (w * 8 * (1 + x), h * 8 * (1 - y)), 0x7FFF) for x, y in ((-1, 1), (-1, -1), (1, -1), (1, 1))]
    return mat, [(1, square)], (name, param, texels), (name + '_pl', palette), [r | g << 5 | b << 10 for r, g, b in tints]
