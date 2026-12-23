"""Shiny mode: find a track's landmarks (gates, arches, bridges over the road) that should cast a shadow.

Usage: python scripts/shiny_casters.py TRACK|all [--dir TRACKS_DIR] [--write]
Prints `cast X Y Z R GROUND` lines (runtime/include/sasr/shiny.h); --write puts them in
data/lights/shiny_<track>.txt between two marker lines, everything else in that file is kept.

A landmark = a group of solid track polygons over the road, HEIGHT_MIN..HEIGHT_MAX above it and at most
LENGTH_MAX long along the route (longer = a tunnel), where the road under it is level enough for a flat shadow end.
"""
import argparse, math, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path[:0] = [os.path.join(HERE, 'analysis'), os.path.join(HERE, 'trackpack'), os.path.join(HERE, 'research')]
import gxdl, track_tc                     # noqa: E402
from nds_extract import lz_decompress     # noqa: E402

HEIGHT_MIN, HEIGHT_MAX, LENGTH_MAX, SLOPE_MAX, JOIN, MAX_CASTS = 60, 700, 450, 40, 60, 32
BEGIN, END = '# landmarks (scripts/shiny_casters.py)', '# end of landmarks'


def polygons(raw):
    """World-space solid polygons of one tNd."""
    w1 = struct.unpack_from('<I', raw, 4)[0]
    size = struct.unpack_from('<I', raw, 0x4B8)[0]
    k = (1 << w1) / 4096.0
    out, kind, run, attr = [], None, [], 31 << 16

    def flush():
        n = {0: 3, 1: 4, 2: 3, 3: 4}.get(kind, 0)
        if n and (attr >> 16 & 31) == 31:
            step = {0: 3, 1: 4, 2: 1, 3: 2}[kind]
            for i in range(0, len(run) - n + 1, step):
                p = run[i:i + n]
                out.append([p[0], p[1], p[3], p[2]] if kind == 3 else p)

    pend = attr
    cmds = gxdl.decode(raw[0x4BC:0x4BC + size])
    pos = iter(gxdl.vertices(cmds))
    for _, c, _, p in cmds:
        if c == 0x29:
            pend = p[0]
        elif c == 0x40:
            flush(); run, kind, attr = [], p[0] & 3, pend
        elif c == 0x41:
            flush(); run, kind = [], None
        elif 0x23 <= c <= 0x28:
            x, y, z = next(pos)
            run.append((x * k, y * k, z * k))
    flush()
    return out


def landmarks(tdir):
    t = track_tc.parse_tc(lz_decompress(open(os.path.join(tdir, 'tc'), 'rb').read()))
    nav = [tuple(c / 4096.0 for c in p[:3]) for p in t['nav']]
    width = [p[9] for p in t['nav']]
    polys = []
    for i in range(1, 33):
        f = os.path.join(tdir, 't%dd' % i)
        if os.path.exists(f):
            polys += polygons(lz_decompress(open(f, 'rb').read()))
    over = []
    for p in polys:
        m = [sum(v[c] for v in p) / len(p) for c in range(3)]
        best = None
        for j, n in enumerate(nav):
            d = math.hypot(m[0] - n[0], m[2] - n[2])
            h = min(v[1] for v in p) - n[1]
            if d < width[j] / 2 + 20 and h > HEIGHT_MIN and h < HEIGHT_MAX and (best is None or d < best[0]):
                best = (d, j)
        if best:
            over.append((p, m, best[1]))
    # join touching polygons (union of vertex cells)
    par = list(range(len(over)))

    def find(a):
        while par[a] != a:
            par[a] = par[par[a]]; a = par[a]
        return a
    cell = {}
    for i, (p, m, _) in enumerate(over):
        for v in p + [m]:
            q = tuple(int(c // JOIN) for c in v)
            for dx in (0, 1):
                for dy in (0, 1):
                    for dz in (0, 1):
                        r = (q[0] + dx, q[1] + dy, q[2] + dz)
                        if r in cell:
                            par[find(i)] = find(cell[r])
                        else:
                            cell[r] = i
    groups = {}
    for i in range(len(over)):
        groups.setdefault(find(i), []).append(over[i])
    out, skipped = [], []
    for g in groups.values():
        vs = [v for p, _, _ in g for v in p]
        lo = [min(v[c] for v in vs) for c in range(3)]
        hi = [max(v[c] for v in vs) for c in range(3)]
        c = [(a + b) / 2 for a, b in zip(lo, hi)]
        j = min({x[2] for x in g}, key=lambda j: math.hypot(nav[j][0] - c[0], nav[j][2] - c[2]))
        a, b = nav[max(j - 1, 0)], nav[min(j + 1, len(nav) - 1)]
        dx, dz = b[0] - a[0], b[2] - a[2]
        L = math.hypot(dx, dz) or 1.0
        along = [(v[0] * dx + v[2] * dz) / L for v in vs]
        across = [(v[0] * dz - v[2] * dx) / L for v in vs]
        length = max(along) - min(along)
        ground = nav[j][1]
        near = [n[1] for n in nav if math.hypot(n[0] - c[0], n[2] - c[2]) < 250 and abs(n[1] - ground) < 200] + [ground]
        why = None
        if len(g) < 2: why = 'single'
        elif length > LENGTH_MAX: why = 'long %.0f' % length
        elif max(across) - min(across) < width[j] * 0.5: why = 'narrow'
        elif max(near) - min(near) > SLOPE_MAX: why = 'slope %.0f' % (max(near) - min(near))
        r = max(math.dist(v, c) for v in vs) + 60
        r = max(r, c[1] - ground + 40)
        line = (c[0], c[1], c[2], r, ground)
        (skipped if why else out).append((j, len(g), line, why))
    out.sort(key=lambda o: o[0]); skipped.sort(key=lambda o: o[0])
    return out[:MAX_CASTS], skipped


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('track')
    ap.add_argument('--dir', default=os.path.join(ROOT, 'extract', 'files', 'Tracks'))
    ap.add_argument('--write', action='store_true')
    a = ap.parse_args()
    for tr in sorted(os.listdir(a.dir)) if a.track == 'all' else [a.track]:
        if not os.path.exists(os.path.join(a.dir, tr, 'tc')):
            continue
        good, bad = landmarks(os.path.join(a.dir, tr))
        print('%s: %d landmarks, %d skipped (%s)' % (tr, len(good), len(bad), ', '.join(b[3] for b in bad[:6])))
        lines = ['cast %.0f %.0f %.0f %.0f %.0f' % g[2] for g in good]
        if a.write and lines:
            f = os.path.join(ROOT, 'data', 'lights', 'shiny_%s.txt' % tr.lower())
            old = open(f).read() if os.path.exists(f) else ''
            if BEGIN in old:
                old = old[:old.index(BEGIN)] + old[old.index(END) + len(END):].lstrip('\n')
            open(f, 'w', newline='\n').write(old + '\n'.join([BEGIN] + lines + [END]) + '\n')
        elif not a.write:
            for g, l in zip(good, lines):
                print('  nav %4d  %3d polys  %s' % (g[0], g[1], l))


if __name__ == '__main__':
    main()
