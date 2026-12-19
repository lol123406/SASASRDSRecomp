"""SASR track collision + navigation (`/Tracks/<name>/tc`, package key `TrackCol`) and
sections (`se`, key `Sections`). Decoded 2026-12-19, docs/TRACK_IMPORT.md.

Usage:
  python scripts/analysis/track_tc.py --check            parse + rebuild every track (byte-exact) and
                                                         test the grid rule
  python scripts/analysis/track_tc.py <track> [--nav]    summary (+ nav point list) of one track
  python scripts/analysis/track_tc.py <track> --obj OUT  collision mesh as Wavefront OBJ (+ nav line)

tc (LZ11-compressed; layout of the decompressed bytes):
  fx32 xmin, xmax, zmin, zmax                    track bounds on the ground plane
  48 x 48 grid cells (see CELL_ORDER), each:
     u16 n, u16 na, u16 nb, u16 nc             n = na + nb + nc
     u32 0x12345678 x 3                         pointer slots, filled at load (A, B, C list starts)
     u16 tri[n]                                 lists A (na), B (nb), C (nc)
     padded to 4 bytes with 0xABCD
  u32 ntri, ntri x { u16 v0, v1, v2; s16 nx, ny, nz (fx 4.12 unit normal); u16 surf; u16 colour }
     surf low byte = section id (`se`), 0xFE = wall; high byte = surface flags (0x100, 0x200 seen)
     colour = RGB555 (lighting tint under the racer, to be confirmed)
  u32 nvert, nvert x fx32 x, y, z
  nav block (offsets relative to its start):
     u32 pts_off (=0x18), npts, routes_off, nroutes, links_off, nlinks
     npts x 32 bytes: fx32 x, y, z; s16 up[3]; s16 side[3] (unit, lateral axis);
                      u16 width; u8 flags (bits 0-4 route id, 0x20/0x40 = AI hints?);
                      u8 flags2 (0x04 seen); fx32 dist (cumulative along the route)
     nroutes x { s32 first, u32 count }   (-1, 0) = unused route slot
     nlinks  x { u32 from_nav, u32 to_nav }   fork (end of a point -> first of a branch) / merge

se (uncompressed): u32 nsec; u32 vis_mask[nsec]; u32 nprops; u32 prop_section[nprops]
"""
import os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, 'scripts', 'research'))
from nds_extract import lz_decompress  # noqa: E402

GRID = 48
PTR = 0x12345678
PAD = b'\xcd\xab'


def parse_tc(d):
    t = {}
    t['bounds'] = struct.unpack_from('<4i', d, 0)
    o = 0x10
    cells = []
    for _ in range(GRID * GRID):
        n, na, nb, nc = struct.unpack_from('<4H', d, o)
        assert na + nb + nc == n, (hex(o), n, na, nb, nc)
        assert struct.unpack_from('<3I', d, o + 8) == (PTR, PTR, PTR)
        idx = list(struct.unpack_from(f'<{n}H', d, o + 20))
        cells.append((idx[:na], idx[na:na + nb], idx[na + nb:]))
        o = (o + 20 + 2 * n + 3) & ~3
    t['cells'] = cells
    nt = struct.unpack_from('<I', d, o)[0]; o += 4
    t['tris'] = [struct.unpack_from('<3H3hHH', d, o + 16 * i) for i in range(nt)]; o += 16 * nt
    nv = struct.unpack_from('<I', d, o)[0]; o += 4
    t['verts'] = [struct.unpack_from('<3i', d, o + 12 * i) for i in range(nv)]; o += 12 * nv
    nb_ = d[o:]
    h = struct.unpack_from('<6I', nb_, 0)
    t['nav_hdr'] = h
    t['nav'] = [struct.unpack_from('<3i3h3hHBBi', nb_, h[0] + 32 * i) for i in range(h[1])]
    t['routes'] = [struct.unpack_from('<iI', nb_, h[2] + 8 * i) for i in range(h[3])]
    t['links'] = [struct.unpack_from('<2I', nb_, h[4] + 8 * i) for i in range(h[5])]
    t['nav_tail'] = len(nb_)
    return t


def build_tc(t):
    out = bytearray(struct.pack('<4i', *t['bounds']))
    for a, b, c in t['cells']:
        idx = a + b + c
        out += struct.pack('<4H3I', len(idx), len(a), len(b), len(c), PTR, PTR, PTR)
        out += struct.pack(f'<{len(idx)}H', *idx)
        while len(out) & 3:
            out += PAD
    out += struct.pack('<I', len(t['tris']))
    for tri in t['tris']:
        out += struct.pack('<3H3hHH', *tri)
    out += struct.pack('<I', len(t['verts']))
    for v in t['verts']:
        out += struct.pack('<3i', *v)
    npts, nr, nl = len(t['nav']), len(t['routes']), len(t['links'])
    pts_off = 0x18
    r_off = pts_off + 32 * npts
    l_off = r_off + 8 * nr
    out += struct.pack('<6I', pts_off, npts, r_off, nr, l_off, nl)
    for p in t['nav']:
        out += struct.pack('<3i3h3hHBBi', *p)
    for r in t['routes']:
        out += struct.pack('<iI', *r)
    for lk in t['links']:
        out += struct.pack('<2I', *lk)
    return bytes(out)


def parse_se(d):
    nsec = struct.unpack_from('<I', d, 0)[0]
    masks = list(struct.unpack_from(f'<{nsec}I', d, 4))
    o = 4 + 4 * nsec
    np_ = struct.unpack_from('<I', d, o)[0]
    props = list(struct.unpack_from(f'<{np_}I', d, o + 4))
    assert o + 4 + 4 * np_ == len(d)
    return masks, props


def cell_size(b):
    xmin, xmax, zmin, zmax = b
    return (xmax - xmin) / GRID, (zmax - zmin) / GRID


def load(track):
    p = os.path.join(ROOT, 'extract', 'files', 'Tracks', track)
    d = lz_decompress(open(os.path.join(p, 'tc'), 'rb').read())
    return d, parse_tc(d), parse_se(open(os.path.join(p, 'se'), 'rb').read())


def grid_test(t):
    """Which cells list each triangle: compare with the triangle's xz bounding box."""
    xmin, xmax, zmin, zmax = t['bounds']
    cw, ch = cell_size(t['bounds'])
    ins = {}
    for ci, lists in enumerate(t['cells']):
        for name, lst in zip('ABC', lists):
            for i in lst:
                ins.setdefault(i, set()).add((ci, name))
    stats = {f'{l}_{k}': 0 for l in 'ABC' for k in ('wall', 'floor')}
    stats.update(rowmajor_x=0, rowmajor_z=0)
    for i, tri in enumerate(t['tris']):
        vs = [t['verts'][v] for v in tri[:3]]
        x0, x1 = min(v[0] for v in vs), max(v[0] for v in vs)
        z0, z1 = min(v[2] for v in vs), max(v[2] for v in vs)
        wall = (tri[6] & 0xFF) == 0xFE
        for ci, lst in ins.get(i, ()):
            stats[f'{lst}_{"wall" if wall else "floor"}'] += 1
            for order in ('x', 'z'):
                cx, cz = (ci % GRID, ci // GRID) if order == 'x' else (ci // GRID, ci % GRID)
                if (xmin + cx * cw <= x1 + 1 and xmin + (cx + 1) * cw >= x0 - 1 and
                        zmin + cz * ch <= z1 + 1 and zmin + (cz + 1) * ch >= z0 - 1):
                    stats['rowmajor_' + order] += 1
    return stats


def main():
    args = sys.argv[1:]
    tracks_dir = os.path.join(ROOT, 'extract', 'files', 'Tracks')
    if args[:1] == ['--check']:
        bad = 0
        for name in sorted(os.listdir(tracks_dir)):
            if not os.path.exists(os.path.join(tracks_dir, name, 'tc')):
                continue
            d, t, (masks, props) = load(name)
            same = build_tc(t) == d
            bad += not same
            g = grid_test(t)
            print(f"{'ok ' if same else 'BAD'} {name:18s} tris={len(t['tris']):5d} verts={len(t['verts']):5d} "
                  f"nav={len(t['nav']):4d} routes={sum(1 for r in t['routes'] if r[0] >= 0)}/{len(t['routes'])} "
                  f"links={len(t['links'])} sections={len(masks)} props={len(props)} grid={g}")
        sys.exit(1 if bad else 0)
    name = args[0]
    d, t, (masks, props) = load(name)
    print(f"bounds {[b / 4096 for b in t['bounds']]} tris {len(t['tris'])} verts {len(t['verts'])}")
    print(f"routes {t['routes']} links {t['links']}")
    print(f"sections {len(masks)} masks {[hex(m) for m in masks]} prop sections {props}")
    if '--nav' in args:
        for i, p in enumerate(t['nav']):
            print(f"{i:4d} pos ({p[0]/4096:9.2f} {p[1]/4096:8.2f} {p[2]/4096:9.2f}) up {p[3:6]} side {p[6:9]} "
                  f"width {p[9]} flags {p[10]:#04x} {p[11]:#04x} dist {p[12]/4096:.1f}")
    if '--obj' in args:
        out = args[args.index('--obj') + 1]
        with open(out, 'w') as f:
            for v in t['verts']:
                f.write(f'v {v[0]/4096} {v[1]/4096} {v[2]/4096}\n')
            for tri in t['tris']:
                f.write(f'f {tri[0]+1} {tri[1]+1} {tri[2]+1}\n')
            base = len(t['verts'])
            for p in t['nav']:
                f.write(f'v {p[0]/4096} {p[1]/4096 + 5} {p[2]/4096}\n')
            for first, cnt in t['routes']:
                if first >= 0 and cnt > 1:
                    f.write('l ' + ' '.join(str(base + first + i + 1) for i in range(cnt)) + '\n')
        print('wrote', out)


if __name__ == '__main__':
    main()
