"""Sumo "Forest" models of the official Android release (tracks/*.sif|sig, racers/*.sif|sig in
assets/packres.png): parse, report, export to OBJ/MTL + PNG textures.

Format (decompiled from libssasrsa.so, Ghidra project ghidra/SSASRSA; docs/APK_FOREST_FORMAT.md):
  .sif  optional 'COMP' + u32 size + zlib. Then Siff chunks {tag, u32 size, u32 used, 0x44332211}:
        'FORE' payload = Siff::Forest::Header {u32 count; {hash, names*, forest*, sig_off}[count]}
        (the RELO chunk relocates exactly those pointers: payload-relative). Every pointer inside a
        forest is an offset from the forest's own start; GPU data offsets are from sig + sig_off.
  .sig  raw GPU data: u16 index buffers, vertex buffers, DDS textures.

Usage:
  python -I scripts/apkgfx/forest.py info  <file.sif> [file.sig]
  python -I scripts/apkgfx/forest.py obj   <file.sif> <outdir> [--tree N] [--lod K] [--all-lods] [--skip NAME]
  (the .sig is found next to the .sif; for packres paths use scripts/analysis/apk_packres.py extract)
"""
import argparse
import math
import os
import struct
import sys
import zlib

# ---------------------------------------------------------------- low level

def load(path):
    d = open(path, 'rb').read()
    if d[:4] == b'COMP':
        d = zlib.decompress(d[8:])
    return d


def chunks(d):
    out, o = {}, 0
    while o + 16 <= len(d):
        tag = d[o:o + 4].decode('latin-1')
        size, used, magic = struct.unpack_from('<III', d, o + 4)
        if magic != 0x44332211 or size < 16:
            break
        out.setdefault(tag, []).append((o + 16, used))
        o += size
    return out


class Mem:
    """Reads at forest-relative offsets."""
    def __init__(self, data, base):
        self.d, self.b = data, base

    def u32(self, o): return struct.unpack_from('<I', self.d, self.b + o)[0]
    def s32(self, o): return struct.unpack_from('<i', self.d, self.b + o)[0]
    def u16(self, o): return struct.unpack_from('<H', self.d, self.b + o)[0]
    def f32(self, o): return struct.unpack_from('<f', self.d, self.b + o)[0]
    def vec(self, o, n): return struct.unpack_from('<%df' % n, self.d, self.b + o)

    def cstr(self, o):
        a = self.b + o
        e = self.d.index(b'\0', a)
        return self.d[a:e].decode('latin-1')

    def ptrs(self, count_off, list_off):
        n, lst = self.u32(count_off), self.u32(list_off)
        return [self.u32(lst + 4 * i) for i in range(n)]

# ---------------------------------------------------------------- structures

class Texture:
    """SuRenderTextureResource {name*, gl, bits, size, dds* (sig)}: an uncompressed DDS."""
    def __init__(self, m, off, sig):
        self.off = off
        self.name = m.cstr(m.u32(off)) if m.u32(off) else 'tex%x' % off
        dds = m.u32(off + 0x10)
        self.dds = dds
        h = struct.unpack_from('<32I', sig, dds)
        self.magic = sig[dds:dds + 4]
        self.height, self.width, self.mips = h[3], h[4], max(1, h[7])
        self.bpp = h[22]
        self.data_off = dds + 4 + h[1]            # 'DDS ' + header size (124)
        self.masks = h[23:27]                     # R, G, B, A bit masks

    def rgba(self, sig):
        """Level 0 as RGBA8. The game uploads the raw bytes as GL_RGBA (4 bytes) or GL_RGB (3): the
        DDS channel masks (which claim BGRA) are not what the bytes hold, so they are ignored."""
        n, bpp = self.width * self.height, self.bpp // 8
        raw = sig[self.data_off:self.data_off + n * bpp]
        if bpp == 4:
            return bytes(raw)
        out = bytearray(n * 4)
        for i in range(n):
            out[4 * i:4 * i + 3] = raw[3 * i:3 * i + 3]
            out[4 * i + 3] = 255
        return bytes(out)


class VertexStream:
    """SuRenderVertexStream: +8 u16 stride, +0xC count, +0x10 data (sig), +0x2C flags
    (2 normal, 8 RGBA8 colour, 0x10 UV, 0x200 skinned: positions in the sif at +0x14)."""
    def __init__(self, m, off, sig):
        self.stride = m.u16(off + 8)
        self.count = m.u32(off + 0xC)
        self.data = m.u32(off + 0x10)
        self.flags = m.u32(off + 0x2C)
        self.skin_pos, self.skin_w, self.skin_idx = m.u32(off + 0x14), m.u32(off + 0x18), m.u32(off + 0x1C)
        skinned = self.flags & 0x200
        self.pos, self.nrm, self.col, self.uv = [], [], [], []
        o = 0
        if not skinned:
            o = 12 + (12 if self.flags & 2 else 0)
        c_off = o
        if self.flags & 8:
            o += 4
        uv_off = o
        for i in range(self.count):
            v = self.data + i * self.stride
            if not skinned:
                self.pos.append(struct.unpack_from('<3f', sig, v))
                if self.flags & 2:
                    self.nrm.append(struct.unpack_from('<3f', sig, v + 12))
            if self.flags & 8:
                self.col.append(tuple(sig[v + c_off:v + c_off + 4]))
            if self.flags & 0x10:
                self.uv.append(struct.unpack_from('<2f', sig, v + uv_off))
        if skinned:
            pstride = 0x20 if self.flags & 2 else 0x10
            for i in range(self.count):
                self.pos.append(m.vec(self.skin_pos + i * pstride, 3))
                if self.flags & 2:
                    self.nrm.append(m.vec(self.skin_pos + i * pstride + 16, 3))


BLEND_NAMES = {0: 'opaque', 1: 'alphatest', 2: 'blend', 3: 'multiply', 4: 'additive'}


class Material:
    """SuRenderMaterial (SuRenderMaterial::Set): +4 flags (0x10 = self-illuminated: no lighting, colour =
    material colour x vertex colour); +0x10 mode 0 opaque, 1 alpha test (>= 0.5), 2 blend (SRC_ALPHA,
    1-SRC_ALPHA), 3 multiply (DST_COLOR, ZERO), 4 additive (SRC_ALPHA, ONE); modes 2-4 = no depth write,
    alpha test >= +0x14 (float); +0x18 == 2 = no face culling; +0x1C colour 0xRRGGBBAA (alpha also x the
    instance alpha); +0x20 texture count, +0x24 list of SuRenderTexture {u8 flags (bits 0-1 S wrap, 2-3 T wrap: 0 clamp, 1 repeat), ...,
    +4 resource*}."""
    def __init__(self, m, off, tex_by_off):
        self.off = off
        self.textures = []
        self.clamp = []
        for t in m.ptrs(off + 0x20, off + 0x24):
            r = m.u32(t + 4)
            self.textures.append(tex_by_off.get(r))
            self.clamp.append((m.d[m.b + t] & 3) == 0)          # S axis clamps
            self.wrap = getattr(self, 'wrap', []) + [m.d[m.b + t] & 15]   # bits 0-1 S, 2-3 T: 0 clamp, 1 repeat
        self.raw = struct.unpack_from('<12I', m.d, m.b + off)
        self.flags = m.u32(off + 4)
        self.unlit = bool(self.flags & 0x10)
        self.mode = m.u32(off + 0x10)
        self.alpha_ref = m.f32(off + 0x14)
        self.two_sided = m.u32(off + 0x18) == 2
        c = m.u32(off + 0x1C)
        self.colour = (c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF)

    def describe(self):
        return '%s%s%s ref %.2f col %02x%02x%02x%02x' % (
            BLEND_NAMES.get(self.mode, 'mode%d' % self.mode), ' unlit' if self.unlit else '',
            ' 2side' if self.two_sided else '', self.alpha_ref, *self.colour)


class Primitive:
    """SuRenderPrimitive: OBB matrix +0, +0x88 material, +0x8C index count, +0x90 u16 indices (sig),
    +0x98 vertex stream. Triangle list."""
    def __init__(self, m, off, sig, tex_by_off):
        mat = m.u32(off + 0x88)
        self.material = Material(m, mat, tex_by_off) if mat else None
        n, io = m.u32(off + 0x8C), m.u32(off + 0x90)
        self.indices = struct.unpack_from('<%dH' % n, sig, io)
        self.stream = VertexStream(m, m.u32(off + 0x98), sig)


class Mesh:
    """SuRenderMesh: +0x10 primitive count, +0x14 list, +0x18 skin bone count, +0x1C bone map,
    +0x20 inverse bind matrices."""
    def __init__(self, m, off, sig, tex_by_off):
        self.off = off
        self.prims = [Primitive(m, p, sig, tex_by_off) for p in m.ptrs(off + 0x10, off + 0x14)]
        self.bones = m.u32(off + 0x18)


class Branch:
    """SuBranch: u16 parent, first child, next sibling, flags (8 mesh, 0x10 LOD); +8 hash;
    +0xC name*; mesh branch +0x14 mesh*; LOD branch +0x14 count, +0x18 {f32, mesh*, u16 child}."""
    def __init__(self, m, off, sig, tex_by_off):
        self.parent, self.child, self.sibling, self.flags = struct.unpack_from('<4H', m.d, m.b + off)
        self.hash = m.u32(off + 8)
        no = m.u32(off + 0xC)
        try:
            self.name = m.cstr(no) if no else ''
        except ValueError:
            self.name = '?'
        self.meshes = []                          # (lod distance, Mesh), every LOD
        self.lods = []                            # LOD branch: (max distance, Mesh or None, subtree root or None)
        if self.flags & 8:
            self.meshes.append((0.0, Mesh(m, m.u32(off + 0x14), sig, tex_by_off)))
        elif self.flags & 0x10:
            n, lst = m.u32(off + 0x14), m.u32(off + 0x18)
            for i in range(n):
                e = lst + 12 * i
                mo = m.u32(e + 4)
                child = struct.unpack_from('<H', m.d, m.b + e + 8)[0]
                mesh = Mesh(m, mo, sig, tex_by_off) if mo else None
                self.lods.append((m.f32(e), mesh, None if child == 0xFFFF else child))
                if mesh:
                    self.meshes.append((m.f32(e), mesh))


def quat_mat(q):
    x, y, z, w = q
    return [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
            [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
            [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]


def trs(t, r, s):
    q = quat_mat(r)
    m = [[q[i][j] * s[j] for j in range(3)] + [t[i]] for i in range(3)]
    return m + [[0.0, 0.0, 0.0, 1.0]]


def mmul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


class Tree:
    """SuRenderTree: +8 branch count, +0xC branches, default pose T +0x10, R +0x14 (quaternion),
    S +0x18 (vec4 per branch), +0x32 flags (1 = has LODs), +0x4C animation count, +0x50 anims."""
    def __init__(self, m, off, sig, tex_by_off):
        self.off = off
        self.branches = [Branch(m, b, sig, tex_by_off) for b in m.ptrs(off + 8, off + 0xC)]
        n = len(self.branches)
        T, R, S = m.u32(off + 0x10), m.u32(off + 0x14), m.u32(off + 0x18)
        self.local = [trs(m.vec(T + 16 * i, 3), m.vec(R + 16 * i, 4), m.vec(S + 16 * i, 3)) for i in range(n)]
        self.world = []
        for i, b in enumerate(self.branches):
            p = b.parent
            self.world.append(self.local[i] if p == 0xFFFF else mmul(self.world[p], self.local[i]))
        self.anims = m.u32(off + 0x4C)
        # Flag 0x20 = LOD subtree root: outside the child/sibling chain, drawn only when a LOD branch picks it.
        self.lod_roots = [i for i, b in enumerate(self.branches) if b.flags & 0x20]
        self.flags = m.u16(off + 0x32)


class Forest:
    def __init__(self, sif_path, sig_path=None):
        self.sif = load(sif_path)
        if not sig_path:
            sig_path = sif_path[:-4] + '.sig'
        self.sig_all = load(sig_path)
        ch = chunks(self.sif)
        payload, _ = ch['FORE'][0]
        n = struct.unpack_from('<I', self.sif, payload)[0]
        self.forests = []
        for i in range(n):
            h, names, fptr, sig_off = struct.unpack_from('<4I', self.sif, payload + 4 + 16 * i)
            self.forests.append(self.parse(payload + fptr, sig_off, h))
        self.other_chunks = sorted(k for k in ch if k != 'FORE')

    def parse(self, base, sig_off, h):
        m = Mem(self.sif, base)
        sig = self.sig_all[sig_off:]
        f = {'hash': h, 'base': base}
        f['textures'] = [Texture(m, t, sig) for t in m.ptrs(8, 0xC)]
        tex_by_off = {t.off: t for t in f['textures']}
        f['trees'] = [Tree(m, t, sig, tex_by_off) for t in m.ptrs(0, 4)]
        f['sig'] = sig
        return f

# ---------------------------------------------------------------- export

def write_png(path, w, h, rgba):
    from PIL import Image
    Image.frombytes('RGBA', (w, h), rgba).save(path)


def lod_hidden(tree, lod_sel):
    """Branches not drawn at LOD level lod_sel: every LOD subtree (flag 0x20 root and its descendants)
    except the ones the LOD branches pick at that level."""
    picked = set()
    for b in tree.branches:
        if b.lods:
            e = b.lods[min(lod_sel, len(b.lods) - 1)]
            if e[2] is not None:
                picked.add(e[2])
    hidden = set()
    for i, b in enumerate(tree.branches):
        j = i
        while j != 0xFFFF:                      # inside an unpicked LOD subtree?
            if tree.branches[j].flags & 0x20 and j not in picked:
                hidden.add(i)
                break
            j = tree.branches[j].parent
    return hidden


def export_obj(fo, f, outdir, tree_sel, all_lods, stem, skip=(), lod_sel=0):
    os.makedirs(outdir, exist_ok=True)
    sig = f['sig']
    mtl_lines, done_tex = [], {}
    for t in f['textures']:
        fn = '%s_%s.png' % (stem, t.name.replace('/', '_').replace('\\', '_'))
        write_png(os.path.join(outdir, fn), t.width, t.height, t.rgba(sig))
        done_tex[t.off] = fn
    trees = [f['trees'][tree_sel]] if tree_sel is not None else f['trees']
    for ti, tree in enumerate(trees):
        name = '%s_tree%d' % (stem, tree_sel if tree_sel is not None else ti)
        obj = ['mtllib %s.mtl' % name]
        mtl, vbase, tbase, nmat = [], 1, 1, 0
        tris = 0
        hidden = lod_hidden(tree, lod_sel)
        for bi, b in enumerate(tree.branches):
            if any(k.lower() in b.name.lower() for k in skip):
                continue
            if all_lods:
                meshes = b.meshes
            elif b.flags & 0x10:
                e = b.lods[min(lod_sel, len(b.lods) - 1)] if b.lods else None
                meshes = [(e[0], e[1])] if e and e[1] else []
            else:
                meshes = b.meshes
            if not all_lods and bi in hidden:
                continue
            W = tree.world[bi]
            for lod, mesh in meshes:
                for pi, p in enumerate(mesh.prims):
                    s = p.stream
                    mname = 'm%d' % nmat
                    nmat += 1
                    tex = p.material.textures[0] if p.material and p.material.textures else None
                    mtl.append('newmtl %s\nKd 1 1 1\n%s' % (mname, ('map_Kd %s\n' % done_tex[tex.off]) if tex else ''))
                    obj.append('o %s_%d_%d\nusemtl %s' % (b.name or 'b%d' % bi, lod, pi, mname))
                    skinned = s.flags & 0x200
                    for v in s.pos:
                        if skinned:              # skinned positions are already in model space (bind pose)
                            x, y, z = v
                        else:
                            x = W[0][0] * v[0] + W[0][1] * v[1] + W[0][2] * v[2] + W[0][3]
                            y = W[1][0] * v[0] + W[1][1] * v[1] + W[1][2] * v[2] + W[1][3]
                            z = W[2][0] * v[0] + W[2][1] * v[1] + W[2][2] * v[2] + W[2][3]
                        obj.append('v %.5f %.5f %.5f' % (x, y, z))
                    for uv in s.uv:
                        obj.append('vt %.5f %.5f' % (uv[0], 1.0 - uv[1]))
                    has_uv = len(s.uv) == len(s.pos)
                    for k in range(0, len(p.indices) - 2, 3):
                        a, bb, c = (p.indices[k] + vbase, p.indices[k + 1] + vbase, p.indices[k + 2] + vbase)
                        if has_uv:
                            ta, tb, tc = (p.indices[k] + tbase, p.indices[k + 1] + tbase, p.indices[k + 2] + tbase)
                            obj.append('f %d/%d %d/%d %d/%d' % (a, ta, bb, tb, c, tc))
                        else:
                            obj.append('f %d %d %d' % (a, bb, c))
                        tris += 1
                    vbase += len(s.pos)
                    tbase += len(s.uv) if has_uv else 0
        open(os.path.join(outdir, name + '.obj'), 'w').write('\n'.join(obj) + '\n')
        open(os.path.join(outdir, name + '.mtl'), 'w').write('\n'.join(mtl))
        print('wrote %s.obj: %d vertices, %d triangles' % (name, vbase - 1, tris))


def info(fo):
    print('chunks besides FORE:', fo.other_chunks)
    for f in fo.forests:
        print('forest hash %08x at sif+%#x: %d trees, %d textures' % (f['hash'], f['base'], len(f['trees']), len(f['textures'])))
        for t in f['textures']:
            print('  tex %-28s %4dx%-4d %2d bpp %d mips %s' % (t.name, t.width, t.height, t.bpp, t.mips, t.magic))
        for ti, tree in enumerate(f['trees']):
            nm = sum(len(b.meshes) for b in tree.branches)
            print('  tree %d: %d branches, %d meshes, %d anims, flags %x' % (ti, len(tree.branches), nm, tree.anims, tree.flags))
            for bi, b in enumerate(tree.branches[:400]):
                if not b.meshes:
                    continue
                for lod, mesh in b.meshes:
                    for p in mesh.prims:
                        s = p.stream
                        tex = p.material.textures[0].name if p.material and p.material.textures and p.material.textures[0] else '-'
                        print('    br %3d %-24s lod %7.1f bones %2d: %5d verts stride %2d flags %4x, %5d tris, tex %s' % (
                            bi, b.name[:24], lod, mesh.bones, s.count, s.stride, s.flags, len(p.indices) // 3, tex))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['info', 'obj'])
    ap.add_argument('sif')
    ap.add_argument('out', nargs='?')
    ap.add_argument('--tree', type=int)
    ap.add_argument('--all-lods', action='store_true')
    ap.add_argument('--lod', type=int, default=0, help='LOD level to export (0 = nearest)')
    ap.add_argument('--skip', action='append', default=[], help='leave out branches whose name contains this')
    a = ap.parse_args()
    fo = Forest(a.sif)
    if a.cmd == 'info':
        info(fo)
    else:
        stem = os.path.basename(a.sif)[:-4]
        for f in fo.forests:
            export_obj(fo, f, a.out, a.tree, a.all_lods, stem, a.skip, a.lod)


if __name__ == '__main__':
    main()
