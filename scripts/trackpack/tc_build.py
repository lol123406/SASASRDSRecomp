"""Build a SASR track collision + nav file (`tc`) from plain world-space data.

This is the writer the track converters use (docs/TRACK_IMPORT.md). Input is
geometry, not SASR's packed structures:
  tris : list of ((x0,y0,z0), (x1,y1,z1), (x2,y2,z2), surf, colour[, normal])
         world coordinates in fx32 (20.12); surf = low byte section id / 0xFE wall,
         high byte = list (0 floor, 1 = 0x1xx, 2 = 0x2xx); normal (s16 x3, fx 4.12)
         optional, computed from the winding if absent
  nav  : nav points / routes / links exactly as scripts/analysis/track_tc.py parses them
Everything else is generated: bounds, the shared vector pool (base point + two edge
vectors, stored >> 3), the 48x48 grid (exact triangle/cell overlap in XZ with a margin)
and the per-cell lists.

CLI (the proof that generated files work in the game):
  python scripts/trackpack/tc_build.py regen <track> <mods_dir> [--normals] [--margin UNITS]
    re-generates /Tracks/<track>/tc from its own triangles into <mods_dir>/Tracks/<track>/tc
    --normals  recompute normals instead of keeping the originals
"""
import math, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, 'scripts', 'analysis'))
sys.path.insert(0, os.path.join(ROOT, 'scripts', 'research'))
import track_tc as T  # noqa: E402
from nds_extract import lz_decompress  # noqa: E402

GRID = T.GRID


def q8(v):
    """World fx32 -> pool unit (fx32 >> 3), rounded."""
    return (v + 4) >> 3 if v >= 0 else -((-v + 4) >> 3)


def normal_of(p0, p1, p2):
    e1 = [p1[k] - p0[k] for k in range(3)]
    e2 = [p2[k] - p0[k] for k in range(3)]
    c = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
    L = math.sqrt(sum(float(x) * x for x in c)) or 1.0
    return tuple(int(round(x / L * 4096)) for x in c)


def tri_overlaps_rect(q, x0, x1, z0, z1):
    """Exact 2D triangle or other convex shape (list of (x, z)) vs axis-aligned rectangle, separating axes."""
    if max(p[0] for p in q) < x0 or min(p[0] for p in q) > x1 or \
            max(p[1] for p in q) < z0 or min(p[1] for p in q) > z1:
        return False
    rect = ((x0, z0), (x1, z0), (x1, z1), (x0, z1))
    for i in range(len(q)):
        ax = (q[(i + 1) % len(q)][1] - q[i][1], q[i][0] - q[(i + 1) % len(q)][0])
        tp = [ax[0] * p[0] + ax[1] * p[1] for p in q]
        rp = [ax[0] * p[0] + ax[1] * p[1] for p in rect]
        if max(tp) < min(rp) or min(tp) > max(rp):
            return False
    return True


def corner_flags(nav, back=200, ahead=300, limit=0.3):
    """Set the corner flags (0x20 / 0x40 = the two turn directions) of a closed route's nav points. The game ends a
    drift 45 frames after it started unless the nav point under the kart is a corner, so a route without them
    allows no drift boost. limit = radians per 1000 units; the values give the best match (79%) with the
    flags of the stock tracks."""
    pts = [(v[0] / 4096, v[2] / 4096) for v in nav]
    n = len(pts)
    seg = [math.dist(pts[i], pts[(i+1) % n]) for i in range(n)]
    head = [math.atan2(pts[(i+1) % n][0] - pts[i][0], pts[(i+1) % n][1] - pts[i][1]) for i in range(n)]
    turn = [(head[(i+1) % n] - head[i] + math.pi) % (2 * math.pi) - math.pi for i in range(n)]
    out = []
    for i, v in enumerate(nav):
        a = d = b = 0
        for k in range(n):
            if d >= ahead: break
            a += turn[(i+k) % n]; d += seg[(i+k) % n]
        for k in range(1, n):
            if b >= back: break
            a += turn[(i-k) % n]; b += seg[(i-k) % n]
        c = a / (d + b) * 1000 if d + b else 0
        out.append((*v[:10], v[10] & ~0x60 | (0x20 if c > limit else 0x40 if c < -limit else 0), *v[11:]))
    return out


def build(tris, nav, routes, links, margin=4.0, bounds=None, moving=None):
    """moving: {number of a triangle that the port moves: (x0, x1, z0, z1) it may cover, fx32}; it gets vectors of its own."""
    pool, pool_idx, moving = [], {}, moving or {}

    def vec(v):
        k = tuple(v)
        i = pool_idx.get(k)
        if i is None:
            i = pool_idx[k] = len(pool)
            pool.append(k)
        return i

    out_tris, world = [], []
    for t in tris:
        p0, p1, p2, surf, colour = t[:5]
        b = [q8(c) for c in p0]
        e1 = [q8(p1[k] - p0[k]) for k in range(3)]
        e2 = [q8(p2[k] - p0[k]) for k in range(3)]
        n = t[5] if len(t) > 5 and t[5] is not None else normal_of(p0, p1, p2)
        if len(out_tris) in moving:
            pool += [tuple(b), tuple(e1), tuple(e2)]
            ids = len(pool) - 3, len(pool) - 2, len(pool) - 1
        else:
            ids = vec(b), vec(e1), vec(e2)
        out_tris.append((*ids, n[0], n[1], n[2], surf, colour))
        # cell assignment uses the quantized geometry the game will see
        w0 = [c * 8 for c in b]
        if len(out_tris) - 1 in moving:
            x0, x1, z0, z1 = moving[len(out_tris) - 1]
            world.append([(x0, z0), (x1, z0), (x1, z1), (x0, z1)])
            continue
        world.append([(w0[0], w0[2]), (w0[0] + e1[0] * 8, w0[2] + e1[2] * 8), (w0[0] + e2[0] * 8, w0[2] + e2[2] * 8)])
    if bounds is None:
        xs = [p[0] for q in world for p in q]
        zs = [p[1] for q in world for p in q]
        bounds = (min(xs), max(xs), min(zs), max(zs))
    xmin, xmax, zmin, zmax = bounds
    cw, ch = (xmax - xmin) / GRID, (zmax - zmin) / GRID
    m = margin * 4096
    cells = [([], [], []) for _ in range(GRID * GRID)]
    for i, q in enumerate(world):
        lst = (out_tris[i][6] >> 8) & 3
        assert lst < 3, out_tris[i][6]
        cx0 = max(0, int((min(p[0] for p in q) - m - xmin) // cw))
        cx1 = min(GRID - 1, int((max(p[0] for p in q) + m - xmin) // cw))
        cz0 = max(0, int((min(p[1] for p in q) - m - zmin) // ch))
        cz1 = min(GRID - 1, int((max(p[1] for p in q) + m - zmin) // ch))
        for cz in range(cz0, cz1 + 1):
            for cx in range(cx0, cx1 + 1):
                if tri_overlaps_rect(q, xmin + cx * cw - m, xmin + (cx + 1) * cw + m,
                                     zmin + cz * ch - m, zmin + (cz + 1) * ch + m):
                    cells[cz * GRID + cx][lst].append(i)
    t = dict(bounds=tuple(int(b) for b in bounds), cells=cells, tris=out_tris, verts=pool,
             nav=nav, routes=routes, links=links)
    return T.build_tc(t)


def lz11_compress(d):
    """Nintendo LZ11, greedy with hash chains. Never emits distance-1 copies (the
    game's 16-bit-safe decompress rule, see AGENT_LOG)."""
    n = len(d)
    out = bytearray([0x11, n & 0xFF, (n >> 8) & 0xFF, (n >> 16) & 0xFF])
    if n >= 1 << 24:
        raise ValueError('too big')
    head = {}
    prev = [-1] * n
    i = 0
    while i < n:
        flag_pos = len(out); out.append(0); flags = 0
        for bit in range(8):
            if i >= n:
                break
            best_len, best_d = 0, 0
            if i + 3 <= n:
                key = d[i:i + 3]
                j = head.get(key, -1)
                tries = 0
                while j >= 0 and tries < 64:
                    dist = i - j
                    if dist > 0x1000:
                        break
                    if dist >= 2:
                        L = 0
                        mx = min(0x10110, n - i)
                        while L < mx and d[j + L] == d[i + L]:
                            L += 1
                        if L > best_len:
                            best_len, best_d = L, dist
                            if L == mx:
                                break
                    j = prev[j]; tries += 1
            if best_len >= 3:
                flags |= 0x80 >> bit
                L, ds = best_len, best_d - 1
                if L <= 0x10:
                    out += bytes([((L - 1) << 4) | (ds >> 8), ds & 0xFF])
                elif L <= 0x110:
                    v = L - 0x11
                    out += bytes([v >> 4, ((v & 0xF) << 4) | (ds >> 8), ds & 0xFF])
                else:
                    v = L - 0x111
                    out += bytes([0x10 | (v >> 12), (v >> 4) & 0xFF, ((v & 0xF) << 4) | (ds >> 8), ds & 0xFF])
                step = L
            else:
                out.append(d[i]); step = 1
            for k in range(i, min(i + step, n - 2)):
                key = d[k:k + 3]
                prev[k] = head.get(key, -1)
                head[key] = k
            i += step
        out[flag_pos] = flags
    while len(out) & 3:
        out.append(0)
    return bytes(out)


def tris_from_track(t, keep_normals=True):
    """World-space triangles back out of a parsed SASR tc (used for the regen proof)."""
    vs = t['verts']
    res = []
    for tri in t['tris']:
        b, a, c = (vs[i] for i in tri[:3])
        p0 = tuple(x * 8 for x in b)
        p1 = tuple(p0[k] + a[k] * 8 for k in range(3))
        p2 = tuple(p0[k] + c[k] * 8 for k in range(3))
        res.append((p0, p1, p2, tri[6], tri[7], tuple(tri[3:6]) if keep_normals else None))
    return res


def main():
    a = sys.argv[1:]
    if not a or a[0] != 'regen':
        print(__doc__); sys.exit(1)
    track, mods = a[1], a[2]
    margin = float(a[a.index('--margin') + 1]) if '--margin' in a else 4.0
    d, t, _ = T.load(track)
    tris = tris_from_track(t, keep_normals='--normals' not in a)
    raw = build(tris, t['nav'], t['routes'], t['links'], margin=margin)
    comp = lz11_compress(raw)
    assert lz_decompress(comp) == raw, 'LZ11 round trip failed'
    g = T.parse_tc(raw)
    # same geometry as the original, triangle by triangle
    same = sum(1 for x, y in zip(tris_from_track(g), tris_from_track(t)) if x[:3] == y[:3])
    nd = sum(1 for x, y in zip(g['tris'], t['tris']) if x[3:6] != y[3:6])
    cells_same = sum(1 for x, y in zip(g['cells'], t['cells']) if x == y)
    out = os.path.join(mods, 'Tracks', track, 'tc')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, 'wb').write(comp)
    print(f'{track}: {len(raw)} bytes raw (orig {len(d)}), {len(comp)} compressed; '
          f'pool {len(g["verts"])} (orig {len(t["verts"])}); geometry identical {same}/{len(t["tris"])}; '
          f'normals changed {nd}; bounds {[b / 4096 for b in g["bounds"]]} (orig {[b / 4096 for b in t["bounds"]]}); '
          f'cells identical to original {cells_same}/{GRID * GRID}; bytes identical {raw == d} -> {out}')


if __name__ == '__main__':
    main()
