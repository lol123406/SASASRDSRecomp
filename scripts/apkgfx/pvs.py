"""APK track visibility (PVD4 chunk of tracks/*.sif; docs/APK_FOREST_FORMAT.md "Visibility").
Usage: python -I scripts/apkgfx/pvs.py <file.sif> [x y z]    summary, or the volumes and list at a camera position"""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import forest as F


class Pvs:
    def __init__(self, path):
        self.sif = sif = F.load(path)
        ch = F.chunks(sif)
        self.fo = F.Mem(sif, ch['FORE'][0][0] + struct.unpack_from('<4I', sif, ch['FORE'][0][0] + 4)[2])
        p, self.size = ch['PVD4'][0]
        self.p = p
        h = self.hdr = struct.unpack_from('<12I', sif, p)
        self.nstat, self.nrange, self.nanim, self.ninst, self.lists, self.map, self.nvol, self.vols = h[:8]
        # Instance -> tree: by the hash (+8) of the tree's first branch (SuRenderForest::GetTree).
        hs = [self.fo.u32(self.fo.u32(self.fo.u32(t + 0xC)) + 8) for t in self.fo.ptrs(0, 4)]
        self.trees = [hs.index(h) for h in struct.unpack_from('<%dI' % self.ninst, sif, p + self.map)]
        self.vol = [struct.unpack_from('<20f', sif, p + self.vols + 0x50 * i) for i in range(self.nvol)]

    def meshes(self, tree):
        """Primitive counts of the tree's mesh branches (flag 8), in branch order."""
        m, t = self.fo, self.fo.ptrs(0, 4)[tree]
        return [(i, m.u32(m.u32(b + 0x14) + 0x10)) for i, b in enumerate(m.ptrs(t + 8, t + 0xC)) if m.u16(b + 6) & 8]

    def static(self, v):
        """{(tree, branch): [primitives]} drawn from camera volume v (-1 = no volume)."""
        s = lambda o: struct.unpack_from('<h', self.sif, o)[0]
        o = self.p + struct.unpack_from('<I', self.sif, self.p + self.lists + 16 * (v + 1))[0]
        out, inst = {}, 0
        while s(o) != -0x8000:
            inst += s(o); o += 2
            for br, n in self.meshes(self.trees[inst]):
                k, L = 0, []
                while s(o) != -0x8000:
                    k += s(o); o += 2
                    assert 0 <= k < n, (v, inst, br, k, n)
                    L.append(k)
                o += 2
                out[self.trees[inst], br] = L
        self.end = o + 2
        return out

    def inside(self, q):
        r = []
        for i, V in enumerate(self.vol):
            d = [q[k] - V[12 + k] for k in range(3)]
            l = [abs(sum(d[k] * V[4 * k + a] for k in range(3))) for a in range(3)]
            if all(l[a] <= V[16 + a] for a in range(3)):
                r.append(i)
        return r


if __name__ == '__main__':
    P = Pvs(sys.argv[1])
    print('static %d ranges %d animated %d instances %d, trees %s, %d volumes, header %s' % (P.nstat, P.nrange, P.nanim, P.ninst, P.trees, P.nvol, [hex(x) for x in P.hdr]))
    if len(sys.argv) > 4:
        for v in P.inside([float(x) for x in sys.argv[2:5]]):
            print('volume', v, {k: L for k, L in P.static(v).items()})
    else:
        tot = {(t, b): n for t in P.trees[:P.nstat] for b, n in P.meshes(t)}
        print('static meshes', tot)
        for v in range(-1, P.nvol):
            print(v, {k: len(L) for k, L in P.static(v).items()}, end=' ')
