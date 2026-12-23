"""Nintendo NSBMD (BMD0) reader: models (MDL0) and textures (TEX0), enough to convert static track models.

Layout references: GBATEK "DS 3D", the NNS G3D file format as documented by the community
(apicula, MKDS Course Modifier). Only what a static track needs is read:
  - model info (position scale), nodes (TRS), render commands (SBC: node, material, mesh order),
  - materials (DIF_AMB, SPE_EMI, POLYGON_ATTR, TEXIMAGE_PARAM bits, texture size) + texture/palette binding,
  - meshes (GX display lists),
  - TEX0 textures (format, size, colour-0 flag, data; 4x4 compressed with its index data) and palettes.

Usage: python scripts/trackpack/nsbmd.py <file.nsbmd|lz10 file> [--obj out.obj]
"""
import struct
import sys
import os

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'research'))


def u8(d, o): return d[o]
def u16(d, o): return struct.unpack_from('<H', d, o)[0]
def u32(d, o): return struct.unpack_from('<I', d, o)[0]
def s32(d, o): return struct.unpack_from('<i', d, o)[0]


def read_dict(d, o):
    """NNS info block -> list of (name, entry bytes offset, entry size)."""
    n = u8(d, o + 1)
    data = o + u16(d, o + 6)          # the tree header's size field counts from the block start
    esize, dsize = u16(d, data), u16(d, data + 2)
    names_o = data + dsize
    out = []
    for i in range(n):
        name = d[names_o + 16 * i:names_o + 16 * i + 16].split(b'\0')[0].decode('latin1')
        out.append((name, data + 4 + esize * i, esize))
    return out


def fx(v): return v / 4096.0


class Material:
    pass


class Mesh:
    pass


class Model:
    pass


def parse_mdl0(d, o):
    models = []
    for name, eo, _ in read_dict(d, o + 8):
        m = Model()
        m.name = name
        mo = o + u32(d, eo)
        render_o = mo + u32(d, mo + 4)
        mats_o = mo + u32(d, mo + 8)
        meshes_o = mo + u32(d, mo + 12)
        info = mo + 0x14
        m.num_nodes, m.num_mats, m.num_meshes = d[info + 3], d[info + 4], d[info + 5]
        m.up_scale = fx(s32(d, info + 8))
        m.down_scale = fx(s32(d, info + 12))
        # nodes (TRS)
        nodes_o = mo + 0x40
        m.nodes = []
        for nname, neo, _ in read_dict(d, nodes_o):
            p = nodes_o + u32(d, neo)
            flags = u16(d, p)
            q = p + 4
            t = (0.0, 0.0, 0.0)
            r = [[1, 0, 0], [0, 1, 0], [0, 0, 1]]
            s = (1.0, 1.0, 1.0)
            if not flags & 1:      # translation present
                t = tuple(fx(s32(d, q + 4 * k)) for k in range(3)); q += 12
            if not flags & 2:      # rotation present
                if flags & 8:      # pivot-compressed: a +-1 at `one`, the 2x2 left over = (a, b), (+-b, +-a)
                    a, b = (fx(x) for x in struct.unpack_from('<2h', d, q)); q += 4
                    one = flags >> 4 & 15
                    r0, r1 = (k for k in range(3) if k != one // 3)
                    c0, c1 = (k for k in range(3) if k != one % 3)
                    r = [[0, 0, 0], [0, 0, 0], [0, 0, 0]]
                    r[one // 3][one % 3] = -1 if flags & 0x100 else 1
                    r[r0][c0], r[r0][c1] = a, b
                    r[r1][c0], r[r1][c1] = -b if flags & 0x200 else b, -a if flags & 0x400 else a
                else:
                    m0 = fx(struct.unpack_from('<h', d, p + 2)[0])
                    rest = [fx(x) for x in struct.unpack_from('<8h', d, q)]; q += 16
                    vals = [m0] + rest
                    r = [vals[0:3], vals[3:6], vals[6:9]]
            if not flags & 4:      # scale present
                s = tuple(fx(s32(d, q + 4 * k)) for k in range(3)); q += 24    # then 1/scale
            m.nodes.append((nname, t, r, s, flags))
        # render commands
        m.render = d[render_o:mats_o]
        # materials
        tex_dict_o = mats_o + u16(d, mats_o)
        pal_dict_o = mats_o + u16(d, mats_o + 2)
        m.mats = []
        for mname, meo, _ in read_dict(d, mats_o + 4):
            p = mats_o + u32(d, meo)
            mt = Material()
            mt.name = mname
            mt.dif_amb, mt.spe_emi, mt.poly_attr, mt.poly_attr_mask, mt.teximage = struct.unpack_from('<5I', d, p + 4)
            # +0x18 -1, +0x1C u16, +0x1E flags, +0x20/+0x22 texture size, +0x24/+0x28 mag (1.0), then
            # the texture SRT parts whose "identity" flag is clear: bit 1 scale, bit 2 rotation, bit 3 translation
            mt.flags = u16(d, p + 0x1E)
            mt.width, mt.height = u16(d, p + 0x20), u16(d, p + 0x22)
            q = p + 0x2C
            mt.tscale = (1.0, 1.0)
            if not mt.flags & 2:
                mt.tscale = (fx(s32(d, q)), fx(s32(d, q + 4))); q += 8
            # Maya texture matrix (texMtxMode 0): v runs upwards, so a scale also moves t by (1 - scale) * height.
            # Whole repeats, invisible on plain textures, but an odd number swaps the halves of a mirrored one.
            mt.toff = (1 - mt.tscale[1]) * mt.height if d[info + 2] == 0 else 0.0
            mt.trot = not mt.flags & 4
            mt.ttrans = not mt.flags & 8
            mt.tex = mt.pal = None
            m.mats.append(mt)
        for tname, teo, _ in read_dict(d, tex_dict_o):
            lo, cnt = u16(d, teo), d[teo + 2]
            for k in range(cnt):
                m.mats[d[mats_o + lo + k]].tex = tname
        for pname, peo, _ in read_dict(d, pal_dict_o):
            lo, cnt = u16(d, peo), d[peo + 2]
            for k in range(cnt):
                m.mats[d[mats_o + lo + k]].pal = pname
        # meshes
        m.meshes = []
        for mname, meo, _ in read_dict(d, meshes_o):
            p = meshes_o + u32(d, meo)
            me = Mesh()
            me.name = mname
            dlo, dls = u32(d, p + 8), u32(d, p + 12)
            me.dl = d[p + dlo:p + dlo + dls]
            m.meshes.append(me)
        models.append(m)
    return models


class Texture:
    pass


FMT_BPP = {1: 8, 2: 2, 3: 4, 4: 8, 5: 2, 6: 8, 7: 16}   # A3I5, 4-col, 16-col, 256-col, 4x4, A5I3, direct


def parse_tex0(d, o):
    tex_data_o = o + u32(d, o + 0x14)
    tex_dict_o = o + u16(d, o + 0x0E)
    c_data_o = o + u32(d, o + 0x24)
    c_idx_o = o + u32(d, o + 0x28)
    pal_dict_o = o + u32(d, o + 0x34)
    pal_data_o = o + u32(d, o + 0x38)
    pal_size = u16(d, o + 0x30) << 3
    texs, pals = [], []
    for name, eo, _ in read_dict(d, tex_dict_o):
        param = u32(d, eo)
        t = Texture()
        t.name = name
        t.fmt = (param >> 26) & 7
        t.w, t.h = 8 << ((param >> 20) & 7), 8 << ((param >> 23) & 7)
        t.color0 = (param >> 29) & 1
        size = t.w * t.h * FMT_BPP.get(t.fmt, 0) // 8
        off = (param & 0xFFFF) << 3
        if t.fmt == 5:
            t.data = d[c_data_o + off:c_data_o + off + size]
            io = c_idx_o + off // 2
            t.idx = d[io:io + size // 2]
        else:
            t.data = d[tex_data_o + off:tex_data_o + off + size]
            t.idx = b''
        t.param = param
        texs.append(t)
    pal_entries = read_dict(d, pal_dict_o)
    offs = sorted(set((u16(d, eo) & 0xFFFF) << 3 for _, eo, _ in pal_entries)) + [pal_size]
    for name, eo, _ in pal_entries:
        off = (u16(d, eo)) << 3
        nxt = min(x for x in offs if x > off) if any(x > off for x in offs) else pal_size
        pals.append((name, d[pal_data_o + off:pal_data_o + nxt]))
    return texs, pals


def load(path):
    raw = open(path, 'rb').read()
    if raw[:1] == b'\x10':
        from nds_extract import lz_decompress
        raw = lz_decompress(raw)
    return parse(raw)


def parse(d):
    assert d[:4] in (b'BMD0', b'BTX0'), d[:4]
    nblocks = u16(d, 0xE)
    models, texs, pals = [], [], []
    for i in range(nblocks):
        bo = u32(d, 0x10 + 4 * i)
        if d[bo:bo + 4] == b'MDL0':
            models = parse_mdl0(d, bo)
        elif d[bo:bo + 4] == b'TEX0':
            texs, pals = parse_tex0(d, bo)
    return models, texs, pals


if __name__ == '__main__':
    models, texs, pals = load(sys.argv[1])
    for m in models:
        print(f'model {m.name}: nodes {m.num_nodes} mats {m.num_mats} meshes {m.num_meshes} up_scale {m.up_scale}')
        for n in m.nodes:
            print('  node', n[0], 't', n[1], 's', n[3], 'flags', hex(n[4]), 'rot' if n[2] not in (None, [[1, 0, 0], [0, 1, 0], [0, 0, 1]]) else '')
        print('  render', m.render[:64].hex(' '))
        for mt in m.mats:
            print(f'  mat {mt.name:16s} tex {mt.tex} pal {mt.pal} {mt.width}x{mt.height} scale {mt.tscale} rot {mt.trot} trans {mt.ttrans} difamb {mt.dif_amb:08x} '
                  f'poly {mt.poly_attr:08x} teximg {mt.teximage:08x}')
        for me in m.meshes:
            print(f'  mesh {me.name:16s} dl {len(me.dl)} bytes')
    for t in texs:
        print(f'tex {t.name:16s} fmt {t.fmt} {t.w}x{t.h} c0 {t.color0} {len(t.data)} bytes')
    for p in pals:
        print(f'pal {p[0]:16s} {len(p[1])} bytes')
