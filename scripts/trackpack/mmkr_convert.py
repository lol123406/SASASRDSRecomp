"""Convert an M&M Kart Racing track (YMZE, extract/donor/mmkr) into a SASR track expansion pack.

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\trackpack\\mmkr_convert.py <mmkr track> <mods_dir>
        [--name xp_mm_<track>] [--base ff_easy] [--slot N] [--chunks 8] [--scale 20] [--colours 256]
        [--reverse]   flip the driving direction if the control lines run backwards

Coordinate frames (fitted 2026-12-21, docs/TRACK_IMPORT.md "M&M converter"):
  collision (x, y, z) z-up  ->  model (10x, 10z, -10y) y-up  (median nearest-vertex error 0.0)
  paths (waypoints, control lines) (px, py)  ->  model (px, ?, -py)
  model -> SASR world: x SCALE (default 20: road widths 340-700, laps 19k-75k, inside SASR's ranges).

Output (all under <mods>): Tracks/<name>/{Track.pkg, tt, tc, en, se, t1d..tNd, t1m..tNm},
Expansions/<name>.trk, Audio/tracks/<name>.xml (via xp_pack.register).
"""
import argparse
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, 'scripts', 'analysis'))
sys.path.insert(0, os.path.join(ROOT, 'scripts', 'research'))

import nsbmd    # noqa: E402
import mkds_anim  # noqa: E402
import dstex    # noqa: E402
import gxdl     # noqa: E402
import tc_build  # noqa: E402
import track_en  # noqa: E402
import xp_pack  # noqa: E402

MM = os.path.join(ROOT, 'extract', 'donor', 'mmkr', 'data', 'tracks')
FX = 4096

# M&M has no sky models or images: each track's init (YMZE ARM9, decompressed; 0x02025C4C forest ..
# 0x0202F164 collos, in the order of the name table at 0x020615F4) sets a clear colour and a fog of
# the same colour over a linear table, G3X_SetFog(on, colour+alpha, shift 7, offset 0x12C), with
# W-buffered depth (SwapBuffers 2), so the far scenery fades into the clear colour. collos instead
# has sky textures in its mesh, and no fog. Values: (clear BGR555, fog BGR555, fog on).
MM_SKY = {
    'forest': (0x28A0, 0x28A0, 1), 'choco': (0x6739, 0x6739, 1), 'city': (0x1400, 0x1400, 1),
    'arctic': (0x7D29, 0x7D29, 1), 'alien': (0x2842, 0x2842, 1), 'farm': (0x17FF, 0x17FF, 1),
    'vulcanoes': (0x0D51, 0x0D51, 1), 'nascar': (0x7D6B, 0x7D6B, 1), 'alien_c': (0x7C21, 0x7C2A, 1),
    'abstract': (0x635D, 0x635D, 1), 'collos': (0x12D9, 0x12D9, 0),
}
# Units: M&M runs in model units (the track is drawn at scale 1; its loader scales the collision floats
# by 10): perspective near 0x64, far 0x64000 = 100.0 (collos 0x190000 = 400), w scale 1, depth 4096 per
# unit. Its fog starts 37.5 units out and is solid 32 units later: about three road widths of view, which
# keeps a frame under the DS's 2048 polygons although the whole model is sent.
# Ours: world = model x scale, SASR's camera scales world by 1/8 (512 depth units per world unit), so
# FogOffset is the fog start in world units and the fog runs over 32768 >> FogSlope of them.
MM_FOG_START, MM_FOG_SPAN = 37.5, 32.0
MAX_BOOST_PADS = 64     # SASR's limit per race: a 65th corrupts memory while the track loads
MM_COLLOS_FAR = 400.0


def fog_params(units):
    """Fog of M&M's shape at `units` world units per model unit -> (FogOffset, FogSlope, solid distance)."""
    slope = max(0, min(10, round(math.log2(32768 / (MM_FOG_SPAN * units)))))
    span = 32768 >> slope
    start = round(MM_FOG_START / MM_FOG_SPAN * span)
    return min(0x7FFF, start), slope, start + span


STRIP_MAX = 60.0                  # model units: longer strips are cut, so chunks stay compact

# Base track prefix -> its world's minimap folder (BG/<world>/MAP_BG*_<level>.pkg).
BASE_WORLD = {'bh': 'BILLYH', 'cp': 'CP', 'ff': 'FINALF', 'hotd': 'HOTD', 'jsrf': 'JSRF', 'sda': 'SDA',
              'smb': 'SMB', 'ssh': 'SSH'}

# ----------------------------------------------------------------------------- M&M data


def read_floats(path, per):
    d = open(path, 'rb').read()
    n = struct.unpack_from('<I', d)[0]
    return [struct.unpack_from('<%df' % per, d, 4 + 4 * per * i) for i in range(n)]


def read_faces(path):
    d = open(path, 'rb').read()
    n = struct.unpack_from('<I', d)[0]
    return [struct.unpack_from('<3H', d, 4 + 6 * i) for i in range(n)]


def coll_mesh(track, kind=''):
    """Collision triangles in model space (y-up)."""
    vp, fp = os.path.join(MM, f'{track}_vertices{kind}.dat'), os.path.join(MM, f'{track}_faces{kind}.dat')
    if not os.path.exists(vp):
        return []
    vs = [(10 * x, 10 * z, -10 * y) for x, y, z in read_floats(vp, 3)]
    return [(vs[a], vs[b], vs[c]) for a, b, c in read_faces(fp)]


# ----------------------------------------------------------------------------- vector helpers

def sub(a, b): return (a[0] - b[0], a[1] - b[1], a[2] - b[2])
def add(a, b): return (a[0] + b[0], a[1] + b[1], a[2] + b[2])
def mul(a, k): return (a[0] * k, a[1] * k, a[2] * k)
def dot(a, b): return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def norm(a):
    l = math.sqrt(dot(a, a)) or 1.0
    return (a[0] / l, a[1] / l, a[2] / l)


def tri_normal(t):
    return norm(cross(sub(t[1], t[0]), sub(t[2], t[0])))


def height_at(tri, x, z):
    """y of the triangle's plane at (x, z) if (x, z) is inside the triangle (XZ), else None."""
    (x0, y0, z0), (x1, y1, z1), (x2, y2, z2) = tri
    d = (z1 - z2) * (x0 - x2) + (x2 - x1) * (z0 - z2)
    if abs(d) < 1e-9:
        return None
    a = ((z1 - z2) * (x - x2) + (x2 - x1) * (z - z2)) / d
    b = ((z2 - z0) * (x - x2) + (x0 - x2) * (z - z2)) / d
    c = 1 - a - b
    if min(a, b, c) < -1e-4:
        return None
    return a * y0 + b * y1 + c * y2


# ----------------------------------------------------------------------------- nav


def build_nav(track, floors, scale, reverse, lines=None):
    """Control lines (ordered road cross-sections) -> nav points in world space. lines: cross-sections
    already ordered and oriented (fit_route), instead of the file's."""
    given = lines
    lines = read_floats(os.path.join(MM, f'{track}_control_lines.dat'), 4)
    lines = [((a, -b), (c, -d)) for a, b, c, d in lines]               # model xz
    wp = read_floats(os.path.join(MM, f'{track}_waypoints_1.dat'), 2)
    mids = [((l[0][0] + l[1][0]) / 2, (l[0][1] + l[1][1]) / 2) for l in lines]
    # Direction: the racing line's order decides.
    w0 = (wp[0][0], -wp[0][1])
    w1 = (wp[min(5, len(wp) - 1)][0], -wp[min(5, len(wp) - 1)][1])
    i0 = min(range(len(mids)), key=lambda i: math.dist(mids[i], w0))
    fwd_mid = (mids[(i0 + 3) % len(mids)][0] - mids[i0][0], mids[(i0 + 3) % len(mids)][1] - mids[i0][1])
    if (fwd_mid[0] * (w1[0] - w0[0]) + fwd_mid[1] * (w1[1] - w0[1]) < 0) != reverse:
        lines.reverse(); mids.reverse()
    # Endpoint order is not consistent between lines: put endpoint 0 on the left of travel.
    for i in range(len(lines)):
        f = (mids[(i + 1) % len(mids)][0] - mids[i - 1][0], mids[(i + 1) % len(mids)][1] - mids[i - 1][1])
        a, b = lines[i]
        if f[0] * (b[1] - a[1]) - f[1] * (b[0] - a[0]) < 0:
            lines[i] = (b, a)
    if given:
        lines = [((a[0], a[2]), (b[0], b[2])) for a, b in given]
        mids = [((a[0] + b[0]) / 2, (a[1] + b[1]) / 2) for a, b in lines]
        prev_y = (given[0][0][1] + given[0][1][1]) / 2
    else:
        prev_y = None
    pts = []
    for i, (x, z) in enumerate(mids):
        hits = [(h, t) for t in floors for h in [height_at(t, x, z)] if h is not None]
        if not hits:
            y, up = (prev_y if prev_y is not None else 0.0), (0.0, 1.0, 0.0)
        else:
            h, t = min(hits, key=lambda ht: abs(ht[0] - prev_y) if prev_y is not None else -ht[0])
            y, up = h, tri_normal(t)
            if up[1] < 0:
                up = mul(up, -1)
        prev_y = y
        pts.append(((x, y, z), up, lines[i]))
    nav, dist = [], 0.0
    n = len(pts)
    for i, (p, up, ln) in enumerate(pts):
        q = pts[(i + 1) % n][0]
        fwd = norm(sub(q, p))
        side = norm(cross(fwd, up))
        width = math.dist(ln[0], ln[1]) * scale
        if i:
            dist += math.dist(pts[i - 1][0], p) * scale
        w = mul(p, scale)
        nav.append((round(w[0] * FX), round(w[1] * FX), round(w[2] * FX),
                    *(max(-32768, min(32767, round(c * FX))) for c in up),
                    *(max(-32768, min(32767, round(c * FX))) for c in side),
                    min(65535, round(width)), 0, 0, round(dist * FX)))
    def edge_y(a, p):
        # floor height nearest the edge: walk from the endpoint toward the centre
        for k in range(9):
            f = k / 16
            x, z = a[0] + (p[0] - a[0]) * f, a[1] + (p[2] - a[1]) * f
            hs = [h for t in floors for h in [height_at(t, x, z)] if h is not None]
            if hs:
                return min(hs, key=lambda h: abs(h - p[1]))
        return p[1]
    edges = [tuple((e[0], edge_y(e, p), e[1]) for e in ln) for p, _, ln in pts]
    return nav, [mul(p[0], scale) for p in pts], edges


def read_walls(track):
    """<track>_coll_data.dat -> [(id, points)]: the walls M&M's cars bounce off. u32 count, then per point
    float x, y, height and s8 group id; id >= 0 = closed loop, < 0 = open line. The car update
    (0x02009FE0) hits the nearest segment within 1.5 units and +-5 units of its height."""
    d = open(os.path.join(MM, f'{track}_coll_data.dat'), 'rb').read()
    groups = {}
    for i in range(struct.unpack_from('<I', d)[0]):
        x, y, h, g = struct.unpack_from('<3fb', d, 4 + 13 * i)
        groups.setdefault(g, []).append((x, h, -y))
    # alien_c and collos switch every group from the third on and off (+8; 0x0202E624, 0x02030018) with
    # moving gates that are not converted: left in, they would be invisible walls across the road.
    return list(groups.items())[:2 if track in ('alien_c', 'collos') else None]


def wall_segments(walls):
    return [(p[i], p[(i + 1) % len(p)], g) for g, p in walls for i in range(len(p) if g >= 0 else len(p) - 1)]


def cross_param(a, b, c, d):
    """Where segment a-b meets c-d in plan: the parameter along a-b, or None."""
    ux, uz, vx, vz = b[0] - a[0], b[2] - a[2], d[0] - c[0], d[2] - c[2]
    det = ux * vz - uz * vx
    if abs(det) < 1e-9:
        return None
    t = ((c[0] - a[0]) * vz - (c[2] - a[2]) * vx) / det
    q = ((c[0] - a[0]) * uz - (c[2] - a[2]) * ux) / det
    return t if 0 <= t <= 1 and 0 <= q <= 1 else None


def in_loop(p, loop):
    c = False
    for a, b in zip(loop, loop[1:] + loop[:1]):
        if (a[2] > p[2]) != (b[2] > p[2]) and p[0] < (b[0] - a[0]) * (p[2] - a[2]) / (b[2] - a[2]) + a[0]:
            c = not c
    return c


def fit_route(edges, segs, floors):
    """Control lines run past the walls and across islands: cut each at the walls and keep one drivable
    piece per line, so the route (its middle) changes as little as possible along the lap."""
    options = []
    for a, b in edges:
        lo, hi = min(a[1], b[1]) - 8, max(a[1], b[1]) + 8
        cuts = [0.0, 1.0]
        for c, d, _ in segs:
            t = cross_param(a, b, c, d)
            if t is not None and lo < (c[1] + d[1]) / 2 < hi:
                cuts.append(t)
        cuts.sort()
        at = lambda t: tuple(a[k] + (b[k] - a[k]) * t for k in range(3))
        ln, opts = math.dist(a, b), []
        for t0, t1 in zip(cuts, cuts[1:]):
            m = at((t0 + t1) / 2)
            if (t1 - t0) * ln > 3 and any(h is not None and abs(h - m[1]) < 8 for t in floors for h in [height_at(t, m[0], m[2])]):
                opts.append((at(t0), at(t1), m, (t1 - t0) * ln))
        options.append(opts or [(a, b, at(0.5), ln)])

    def step(p, q):                                     # wall crossings are what must not happen
        hit = sum(1 for c, d, _ in segs if abs((c[1] + d[1]) / 2 - p[2][1]) < 8
                  and cross_param(p[2], q[2], c, d) is not None)
        return math.dist(p[2], q[2]) + 200 * hit - q[3] / 2
    best = None
    for first in options[0]:                            # shortest closed path through the pieces
        cost, back = [step(options[-1][0], first) * 0], []
        prev = [first]
        for opts in options[1:] + [[first]]:
            row = [min((cost[i] + step(p, q), i) for i, p in enumerate(prev)) for q in opts]
            back.append([i for _, i in row]); cost = [c for c, _ in row]; prev = opts
        if best is None or cost[0] < best[0]:
            path, i = [], 0
            for opts, b in zip(reversed(options), reversed(back)):
                i = b[i]; path.append(opts[i] if opts is not options[0] else first)
            best = (cost[0], path[::-1])
    lines = [(o[0], o[1]) for o in best[1]]
    # Where the width jumps, the middles can still cut a corner: narrow the wider line around the point
    # nearest its middle that both neighbours reach.
    n = len(lines)
    at = lambda ln, t: tuple(ln[0][k] + (ln[1][k] - ln[0][k]) * t for k in range(3))
    clear = lambda p, q: not any(abs((c[1] + d[1]) / 2 - p[1]) < 8 and cross_param(p, q, c, d) is not None for c, d, _ in segs)
    for i in range(n):
        if clear(at(lines[i], 0.5), at(lines[(i + 1) % n], 0.5)):
            continue
        for w in sorted((i, (i + 1) % n), key=lambda x: -math.dist(*lines[x])):
            before, after = at(lines[w - 1], 0.5), at(lines[(w + 1) % n], 0.5)
            ts = [t for t in (k / 40 for k in range(4, 37)) if clear(before, at(lines[w], t)) and clear(at(lines[w], t), after)]
            if ts:
                t = min(ts, key=lambda t: abs(t - 0.5)); h = min(t, 1 - t)
                lines[w] = (at(lines[w], t - h), at(lines[w], t + h))
                break
    return lines


def outline_gaps(walls, segs, route):
    """Links that close the holes between M&M's open wall lines along the road's edge. Karts left through
    them, fell and respawned in a loop. Only ends with nothing behind them count: lane dividers and
    obstacles have the outline behind them."""
    ends = [(g, pts[k]) for g, pts in walls if g < 0 for k in (0, -1)]
    n, links, used = len(route), [], set()
    for ln, i, j in sorted((math.dist(ends[i][1], ends[j][1]), i, j) for i in range(len(ends)) for j in range(i)):
        (ga, p), (gb, q) = ends[i], ends[j]
        if ln > 45 or ln < 0.5 or ga == gb or i in used or j in used:
            continue
        m = mul(add(p, q), 0.5)
        k = min((k for k in range(n) if abs(route[k][1] - m[1]) < 8), default=None,
                key=lambda k: math.dist((route[k][0], route[k][2]), (m[0], m[2])))
        if k is None:
            continue
        r, along = route[k], sub(route[(k + 1) % n], route[k - 1])
        lk = (q[0] - p[0], 0.0, q[2] - p[2])
        if abs(dot(norm(lk), norm((along[0], 0.0, along[2])))) < 0.7 or any(
                cross_param(p, q, u, v) is not None and abs(u[1] - m[1]) < 8 for u, v in zip(route, route[1:] + route[:1])):
            continue
        away = norm((m[0] - r[0], 0.0, m[2] - r[2]))
        if any(cross_param(m, add(m, mul(away, 30)), c, d) is not None and abs((c[1] + d[1]) / 2 - m[1]) < 8 for c, d, _ in segs):
            continue
        used |= {i, j}
        links.append((-1000 - len(links), [p, q]))
    return links


def nearest_index(pts, p):
    return min(range(len(pts)), key=lambda i: (pts[i][0] - p[0]) ** 2 + (pts[i][2] - p[2]) ** 2)


# ----------------------------------------------------------------------------- render model


def sbc_material_order(render):
    """SBC render commands -> [(material index, mesh index)] in draw order."""
    out, i, mat = [], 0, None
    sizes = {0x00: 0, 0x01: 0, 0x02: 2, 0x03: 1, 0x04: 1, 0x24: 1, 0x44: 1, 0x05: 1, 0x06: 3, 0x26: 4,
             0x46: 4, 0x66: 5, 0x07: 1, 0x27: 2, 0x47: 2, 0x08: 1, 0x28: 2, 0x48: 2, 0x0B: 0, 0x2B: 0,
             0x0C: 2, 0x0D: 2}
    while i < len(render):
        op = render[i]
        if op == 0x01:
            break
        if op in (0x04, 0x24, 0x44):
            mat = render[i + 1]
        elif op == 0x05:
            out.append((mat, render[i + 1]))
        elif op == 0x09:                              # skinning: count follows; not in static tracks
            raise ValueError('skinned model')
        if op not in sizes:
            raise ValueError(f'SBC op {op:#x} at {i}')
        i += 1 + sizes[op]
    return out


def material_texscale(d_raw, mat):
    return getattr(mat, 'tscale', (1.0, 1.0))


LIGHT = norm((0.35, -1.0, 0.45))


def mesh_prims(dl, up_scale, tscale, dif, amb, lit=lambda nrm: -dot(LIGHT, nrm), env=False):
    """A mesh's display list -> primitives [(type, [(pos, (s, t), rgb555)])] in model space.
    lit: share of the diffuse colour that a normal gets. env: the normal in the place of (s, t)."""
    prims, cur = [], None
    tc, nrm, col = (0, 0), (0.0, 1.0, 0.0), None
    x = y = z = 0
    for _, cmd, _, p in gxdl.decode(dl):
        if cmd == 0x40:
            cur = (p[0] & 3, [])
            prims.append(cur)
        elif cmd == 0x41:
            cur = None
        elif cmd == 0x22:
            tc = (gxdl.s16(p[0] & 0xFFFF) * tscale[0], gxdl.s16(p[0] >> 16) * tscale[1])
        elif cmd == 0x21:
            v = p[0]
            nrm = (gxdl.s10(v & 0x3FF) / 512, gxdl.s10((v >> 10) & 0x3FF) / 512, gxdl.s10((v >> 20) & 0x3FF) / 512)
            col = None
        elif cmd == 0x20:
            col = p[0] & 0x7FFF
        elif cmd in (0x23, 0x24, 0x25, 0x26, 0x27, 0x28):
            if cmd == 0x23:
                x, y, z = gxdl.s16(p[0] & 0xFFFF), gxdl.s16(p[0] >> 16), gxdl.s16(p[1] & 0xFFFF)
            elif cmd == 0x24:
                x, y, z = (gxdl.s10(p[0] & 0x3FF) << 6, gxdl.s10((p[0] >> 10) & 0x3FF) << 6, gxdl.s10((p[0] >> 20) & 0x3FF) << 6)
            elif cmd == 0x25:
                x, y = gxdl.s16(p[0] & 0xFFFF), gxdl.s16(p[0] >> 16)
            elif cmd == 0x26:
                x, z = gxdl.s16(p[0] & 0xFFFF), gxdl.s16(p[0] >> 16)
            elif cmd == 0x27:
                y, z = gxdl.s16(p[0] & 0xFFFF), gxdl.s16(p[0] >> 16)
            else:
                x += gxdl.s10(p[0] & 0x3FF); y += gxdl.s10((p[0] >> 10) & 0x3FF); z += gxdl.s10((p[0] >> 20) & 0x3FF)
            if col is None:                            # bake the hardware light into a vertex colour
                k = max(0.0, lit(nrm))
                c = [min(31, round(a + d * k)) for a, d in zip(amb, dif)]
                vcol = c[0] | c[1] << 5 | c[2] << 10
            else:
                vcol = col
            if cur is None:
                cur = (0, [])
                prims.append(cur)
            cur[1].append(((x * up_scale / FX, y * up_scale / FX, z * up_scale / FX), nrm if env else tc, vcol))
        # matrix / other state commands are ignored (single-node static models)
    return [p for p in prims if p[1]]


def rgb_parts(c):
    return (c & 31, (c >> 5) & 31, (c >> 10) & 31)


# ----------------------------------------------------------------------------- SASR writers


def write_tnd(batches, scale_shift=None, room=0, starts=None, bounds=None):
    """batches: [(material dict, [(type, [(world pos, (s,t), colour)])])] -> (tNd bytes, tNm bytes, bbox, sphere).
    For lists that the port puts together itself (mkds_objects.py): room = empty words in front, starts = list that gets
    the byte offset of each batch (and of the end), which then begin on a word; bounds = box instead of the vertices'."""
    allp = [v[0] for _, prims in batches for _, vs in prims for v in vs]
    mn = [min(p[k] for p in allp) for k in range(3)]
    mx = [max(p[k] for p in allp) for k in range(3)]
    if bounds:
        mn, mx = bounds
        allp = [mn, mx]
    amax = max(max(abs(c) for c in mn), max(abs(c) for c in mx))
    shift = scale_shift if scale_shift is not None else max(0, math.ceil(math.log2(max(1.0, amax * FX / 32000))))
    q = lambda c: max(-32768, min(32767, round(c * FX / (1 << shift))))
    cmds, marks, firsts = [(0, [])] * (4 * room), [], []        # marks: (material, index of TEXIMAGE cmd, index of DIF_AMB cmd)
    slides, swaps, envs, turns = [], [], [], []         # animated textures (mkds_anim.py), environment pictures
    # a swapped texture's parameters come from an empty batch of its own, so the game fills them in like any other's
    spare = {(alt['tex'], alt['pal']): alt for mat, _ in batches for _, alt in mat.get('swap', (0, ()))[1]}
    for mat, prims in batches + [(alt, []) for alt in spare.values()]:
        if starts is not None:
            cmds += [(0, [])] * (-len(cmds) % 4)
            firsts.append(len(cmds))
        i_tex = len(cmds)
        cmds += [(0x2A, [mat['dl_teximage'] | (1 << 31 if 'env' in mat else 1 << 30 if ('slide' in mat or 'turns' in mat) and prims else 0)]), (0x2B, [0]), (0x29, [mat['poly_attr']]), (0x30, [0x0000FFFF]),
                 (0x31, [0])]
        marks.append((mat, i_tex))
        if not prims:
            spare[mat['tex'], mat['pal']] = i_tex
        elif 'swap' in mat:
            swaps.append((i_tex, mat['swap']))
        if ('slide' in mat or 'turns' in mat) and prims:        # texture coordinates through a matrix that the port moves
            if 'turns' in mat:
                turns.append((len(cmds) + 2, mat['turns']))
            else:
                slides.append((len(cmds) + 2, mat['slide']))
            cmds += [(0x10, [3]), (0x11, []), (0x17, [FX, 0, 0, 0, FX, 0, 0, 0, FX, 0, 0, 0]), (0x10, [2])]
        if 'env' in mat and prims:              # texture by the normal in the camera's space, through a matrix that the port sets
            envs.append((len(cmds) + 2, mat))
            cmds += [(0x10, [3]), (0x11, []), (0x17, [0] * 12), (0x10, [2]), (0x22, [mat['w'] * 8 | mat['h'] * 8 << 16])]
        flip = mat.get('flip', 0)                   # a mirrored texture repeats every second copy
        tw, th = mat['w'] * (32 if flip & 1 else 16), mat['h'] * (32 if flip & 2 else 16)
        for typ, vs in prims:
            if 'env' in mat:
                cmds.append((0x40, [typ]))
                last = None
                for pos, nrm, col in vs:
                    n = [max(-511, min(511, round(c * 512))) & 0x3FF for c in nrm]
                    if (n, col) != last:
                        cmds += [(0x21, [n[0] | n[1] << 10 | n[2] << 20]), (0x20, [col])]
                    last = n, col
                    x, y, z = (q(c) & 0xFFFF for c in pos)
                    cmds.append((0x23, [x | y << 16, z]))
                cmds.append((0x41, []))
                continue
            # keep texcoords inside s16 by moving the primitive a whole number of texture repeats (if it repeats)
            off = mat.get('toff', 0.0) * 16
            ss, ts = [v[1][0] for v in vs], [v[1][1] + off for v in vs]
            ds = -round((min(ss) + max(ss)) / 2 / tw) * tw if mat['dl_teximage'] & 1 << 16 and 'turns' not in mat else 0
            dt = -round((min(ts) + max(ts)) / 2 / th) * th if mat['dl_teximage'] & 1 << 17 and 'turns' not in mat else 0
            cmds.append((0x40, [typ]))
            last_col = None
            for pos, (s, t), col in vs:
                if col != last_col:
                    cmds.append((0x20, [col])); last_col = col
                si = max(-32768, min(32767, round(s + ds))) & 0xFFFF
                ti = max(-32768, min(32767, round(t + off + dt))) & 0xFFFF
                cmds.append((0x22, [si | ti << 16]))
                x, y, z = (q(c) & 0xFFFF for c in pos)
                cmds.append((0x23, [x | y << 16, z]))
            cmds.append((0x41, []))
        if ('slide' in mat or 'env' in mat or 'turns' in mat) and prims:
            cmds += [(0x10, [3]), (0x12, [1]), (0x10, [2])]
    dl, offs = gxdl.encode(cmds)
    if starts is not None:
        starts += [offs[i][0] for i in firsts] + [len(dl)]
    table = b''
    if slides or swaps or envs or turns:
        params = lambda i: (offs[i][1], offs[i + 1][1])
        table = mkds_anim.write_table([(offs[i][1] + 36, *a) for i, a in slides],
                                      [(params(i), n, [(f, params(spare[alt['tex'], alt['pal']])) for f, alt in keys])
                                       for i, (n, keys) in swaps], [(offs[i][1], a) for i, a in envs],
                                      [(offs[i][1], a) for i, a in turns])
    # header
    bshift = shift
    while max(max(abs(c) for c in mn), max(mx[k] - mn[k] for k in range(3))) * FX / (1 << bshift) > 32767:
        bshift += 1
    bq = lambda c: round(c * FX / (1 << bshift))
    bb = [bq(mn[k]) for k in range(3)] + [bq(mx[k] - mn[k]) + 1 for k in range(3)]
    ctr = [(mn[k] + mx[k]) / 2 for k in range(3)]
    rad = max(math.dist(ctr, p) for p in allp) + (1 << shift) / FX   # the game's cull sphere; + vertex rounding
    hdr = bytearray(0x4BC)
    struct.pack_into('<4I', hdr, 0, 0xD1000009, shift, 0, bshift)
    struct.pack_into('<6h', hdr, 0x10, *bb)
    struct.pack_into('<4i', hdr, 0x1C, *(round(c * FX) for c in ctr), round(rad * FX))
    remap = bytearray()
    nb = 0
    for mat, i_tex in marks:
        cmd_off, prm_off = offs[i_tex]
        pal_cmd, pal_prm = offs[i_tex + 1]
        dif_prm = offs[i_tex + 3][1]
        if nb < 64:
            struct.pack_into('<IIIHH', hdr, 0x2C + 16 * nb, track_en.sthash(mat['tex'].lower().encode()), dif_prm,
                             0xFFFFFFFF, mat['w'], mat['h'])
            nb += 1
        remap += mat['tex'].encode().ljust(16, b'\0')[:16] + struct.pack('<II', cmd_off, prm_off)
        remap += mat['pal'].encode().ljust(16, b'\0')[:16] + struct.pack('<II', pal_cmd, pal_prm)
    # the first batch entry also lands in +0x2C..+0x3B (read by the instance); 0x42C = count
    struct.pack_into('<III', hdr, 0x42C, nb, 0, 0)
    for k in range(32):
        struct.pack_into('<I', hdr, 0x438 + 4 * k, 0xFFFFFFFF)
    struct.pack_into('<I', hdr, 0x4B8, len(dl))
    return bytes(hdr) + dl + table, bytes(remap), (mn, mx), (ctr, rad)


XTEX_MAGIC = 0x58544558   # tt header +0xC: 'XTEX' = load into an extended texture page (runtime/src/hle/heap.c)


def write_tt(texs, pals, xtex=True):
    """Texture bank. xtex: the port loads it into its own extended texture page (512 KB image +
    128 KB palette, beside the DS's shared 512 KB) when expansion RAM is on; SASR's banks have
    0xFFFFFFFF there and load into VRAM as on the DS."""
    out = bytearray(struct.pack('<5I', 0xE1000001, len(texs), len(pals), XTEX_MAGIC if xtex else 0xFFFFFFFF, 0xFFFFFFFF))
    for name, param, data in texs:
        out += name.encode().ljust(16, b'\0')[:16] + struct.pack('<II', len(data), param) + data
    for name, data in pals:
        out += name.encode().ljust(16, b'\0')[:16] + struct.pack('<II', len(data), 0) + data
    return bytes(out)


# ----------------------------------------------------------------------------- main


SKY_DOME_SRC = 'BH_easy'           # dome mesh: t = 0 at the zenith, 64 at the horizon; white vertices, no fog


def write_sky(out_dir, name, clear):
    """Skydome files for Track.pkg: the base game's clear colour is set with alpha 1 (FUN_02038FF8),
    so open sky shows the black backdrop unless a dome covers it. M&M's sky is its clear colour
    (MM_SKY): a dome of that colour at the horizon, slightly deeper towards the zenith."""
    from tc_build import lz11_compress
    src = os.path.join(ROOT, 'extract', 'files', 'Tracks', SKY_DOME_SRC)
    tex, pal = b'XPSKY', b'XPSKY_pl'
    m = bytearray(open(os.path.join(src, 'skym'), 'rb').read())
    m[0:16] = tex.ljust(16, b'\0')
    m[0x18:0x28] = pal.ljust(16, b'\0')
    rgb = [(clear >> k) & 31 for k in (0, 5, 10)]
    cols = []
    for r in range(64):
        f = 1.0 - 0.22 * ((63 - r) / 63) ** 1.5
        c = [max(0, min(31, round(v * f))) for v in rgb]
        cols.append(c[0] | c[1] << 5 | c[2] << 10)
    texels = bytes(r for r in range(64) for _ in range(64))            # row r -> colour r
    param = 0x31B00000                                                   # 64x64, 8bpp (format 4), as BH's
    tt = struct.pack('<5I', 0xE1000001, 1, 1, 0xFFFFFFFF, 0xFFFFFFFF)
    tt += tex.ljust(16, b'\0') + struct.pack('<II', len(texels), param) + texels
    pd = struct.pack('<64H', *cols)
    tt += pal.ljust(16, b'\0') + struct.pack('<II', len(pd), 0) + pd
    open(os.path.join(out_dir, 'skyd'), 'wb').write(open(os.path.join(src, 'skyd'), 'rb').read())
    open(os.path.join(out_dir, 'skym'), 'wb').write(bytes(m))
    open(os.path.join(out_dir, 'skyt'), 'wb').write(lz11_compress(tt))
    return [f'skydome\tTracks/{name}/skyd', f'skydome_remap\tTracks/{name}/skym',
            f'skydome_texture\tTracks/{name}/skyt']


def set_props(e, H, values):
    """Set (name, kind, value) properties on entity e, replacing same-named ones."""
    for nm, kind, v in values:
        k = H(nm)
        for i, (key, _, _) in enumerate(e['props']):
            if key == k:
                e['props'][i] = (k, kind, v)
                break
        else:
            e['props'].append((k, kind, v))


# ----------------------------------------------------------------------------- minimap
# SASR course maps (BG/<world>/MAP_BGMap_<level>.pkg): a 256x256 affine BG, 8bpp tiles in a
# "Merged" NCGR that also holds the bottom-screen frame (chars 0-29; char 30 is blank) used by
# MAP_BGFrame/MAP_BGTile, palette BG/Common_BG_Pal.NCLR. Style: white line (index 18), navy outline
# and drop shadow (91), chequered start (1 = black). MAP_INFO_<level>.pkg -> 5 s32: scale x/y
# (world units per map pixel, 20.12), offX, offY (pixels), angle (20.12 degrees); a world point maps
# to u = x/scale - offX + 130, v = z/scale + offY + 96 (runtime/src/hle/minimap.c). M&M's own maps
# (data/maps/map<i+1>, i = the track's index) are illustrated full-screen pictures, so the SASR map
# is drawn from the track's route instead, in the same orientation (x right, z down).
MAP_WHITE, MAP_NAVY, MAP_BLACK = 18, 91, 1
MAP_BOX = (8, 28, 248, 164)               # where the course goes (inside the DS view, like the originals)
MAP_FRAME_CHARS = 31


def _nitro(magic, blocks):
    body = b''.join(blocks)
    return magic + struct.pack('<HHIHH', 0xFEFF, 0x0101 if magic == b'RGCN' else 0x0100, 16 + len(body), 16,
                               len(blocks)) + body


def _draw_map(pts, s, offx, offy):
    from PIL import Image, ImageDraw
    img = Image.new('P', (256, 256), 0)
    d = ImageDraw.Draw(img)
    uv = [(x / s - offx + 130, z / s + offy + 96) for x, z in pts]
    loop = uv + uv[:1]

    def stroke(dx, dy, w, col):
        q = [(u + dx, v + dy) for u, v in loop]
        d.line(q, fill=col, width=w, joint='curve')
        for u, v in q:
            d.ellipse((u - w / 2 + 0.5, v - w / 2 + 0.5, u + w / 2 - 0.5, v + w / 2 - 0.5), fill=col)
    stroke(1, 2, 7, MAP_NAVY)
    stroke(0, 0, 7, MAP_NAVY)
    stroke(0, 0, 5, MAP_WHITE)
    _draw_start(d, *uv[0])
    return img


def _draw_start(d, u0, v0):
    """8x8 chequer (2 px squares) with a navy rim."""
    x0, y0 = round(u0) - 4, round(v0) - 4
    d.rectangle((x0 - 1, y0 - 1, x0 + 8, y0 + 8), fill=MAP_NAVY)
    for j in range(4):
        for i in range(4):
            d.rectangle((x0 + 2 * i, y0 + 2 * j, x0 + 2 * i + 1, y0 + 2 * j + 1),
                        fill=MAP_BLACK if (i + j) & 1 else MAP_WHITE)


def _draw_shape(shape, start, s, offx, offy):
    """The same style for a course map picture: shape = (L image, k, tx, ty), picture = k * world + (tx, ty)."""
    from PIL import Image, ImageChops, ImageDraw, ImageFilter
    im, k, tx, ty = shape
    big = im.transform((1024, 1024), Image.AFFINE,
                       (k*s/4, 0, k*s*(offx - 130 + 0.125) + tx + 0.5, 0, k*s/4, k*s*(0.125 - offy - 96) + ty + 0.5), Image.BICUBIC)
    road = big.filter(ImageFilter.GaussianBlur(2)).resize((256, 256), Image.BOX).point(lambda v: 255 if v > 110 else 0)
    rim = road.filter(ImageFilter.MaxFilter(3))
    shadow = Image.new('L', (256, 256))
    shadow.paste(rim, (1, 2))
    img = Image.new('P', (256, 256), 0)
    img.paste(MAP_NAVY, mask=ImageChops.lighter(rim, shadow))
    img.paste(MAP_WHITE, mask=road)
    _draw_start(ImageDraw.Draw(img), start[0] / s - offx + 130, start[1] / s + offy + 96)
    return img


def write_minimap(mods, name, base, pts_xyz, shape=None, turn=0):
    """Write BG/<name>/ (map image, info, frame) for a course whose route is pts_xyz (world units). shape = the donor's
    own map picture (_draw_shape) over the world turned by `turn` degrees, else the map is drawn from the route."""
    world = BASE_WORLD.get(base.lower().split('_')[0])
    if not world:
        return 'no minimap (base world unknown)'
    src = os.path.join(ROOT, 'extract', 'files', 'BG', world)
    pkg0 = open(os.path.join(src, 'MAP_BGMap_0.pkg'), 'rb').read().decode('latin1')
    paths = dict(ln.split(None, 1) for ln in pkg0.replace('\r', '').split('\n') if ln.strip())
    base_ncgr = open(os.path.join(ROOT, 'extract', 'files', paths['CharInfo'].strip()), 'rb').read()
    frame_tiles = base_ncgr[0x30:0x30 + 64 * MAP_FRAME_CHARS]
    pts = [(p[0], p[2]) for p in pts_xyz]
    for _ in range(3):                       # the route (control-line midpoints) wobbles: smooth the loop
        m = len(pts)
        pts = [tuple(sum(pts[(i + k) % m][j] for k in (-2, -1, 0, 1, 2)) / 5 for j in (0, 1)) for i in range(m)]
    xs, zs = [p[0] for p in pts], [p[1] for p in pts]
    if shape:
        c, n = round(math.cos(math.radians(turn))), round(math.sin(math.radians(turn)))
        x, _, z = pts_xyz[0]
        start = x*c + z*n, z*c - x*n
        im, k, tx, ty = shape
        box = im.getbbox()
        xs, zs = [(box[0] - tx) / k, (box[2] - tx) / k], [(box[1] - ty) / k, (box[3] - ty) / k]
    cx, cz = (min(xs) + max(xs)) / 2, (min(zs) + max(zs)) / 2
    bw, bh = MAP_BOX[2] - MAP_BOX[0], MAP_BOX[3] - MAP_BOX[1]
    s = max((max(xs) - min(xs)) / bw, (max(zs) - min(zs)) / bh)
    while True:                              # shrink until the tiles fit the 256 chars an affine BG reaches
        sfx = max(1, math.ceil(s * FX))
        s = sfx / FX
        offx = round(cx / s - (MAP_BOX[0] + MAP_BOX[2]) / 2 + 130)
        offy = round((MAP_BOX[1] + MAP_BOX[3]) / 2 - 96 - cz / s)
        img = (_draw_shape(shape, start, s, offx, offy) if shape else _draw_map(pts, s, offx, offy)).tobytes()
        tiles, screen = {}, bytearray()
        for ty in range(32):
            for tx in range(32):
                t = bytes(img[(ty * 8 + y) * 256 + tx * 8 + x] for y in range(8) for x in range(8))
                if not any(t):
                    screen.append(MAP_FRAME_CHARS - 1)
                    continue
                screen.append(tiles.setdefault(t, MAP_FRAME_CHARS + len(tiles)))
        if MAP_FRAME_CHARS + len(tiles) <= 256:
            break
        s *= 1.08
    chars = frame_tiles + b''.join(tiles)
    n = len(chars) // 64
    w = 16
    h = -(-n // w)
    chars += bytes(64 * (w * h - n))
    rahc = b'RAHC' + struct.pack('<IHHIIIII', 0x20 + len(chars), h, w, 4, 0, 0, len(chars), 0x18) + chars
    sopc = b'SOPC' + struct.pack('<IIHH', 0x10, 0, w, h)
    nrcs = b'NRCS' + struct.pack('<IHHHHI', 0x14 + len(screen), 256, 256, 1, 1, len(screen)) + bytes(screen)
    out = os.path.join(mods, 'BG', name)
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'Map.NSCR'), 'wb').write(_nitro(b'RCSN', [nrcs]))
    open(os.path.join(out, 'Merged.NCGR'), 'wb').write(_nitro(b'RGCN', [rahc, sopc]))
    open(os.path.join(out, 'Map.info'), 'wb').write(struct.pack('<5i', sfx, sfx, offx, offy, turn * FX))
    crlf = lambda lines: ('\r\n'.join(lines) + '\r\n').encode()
    merged = f'BG/{name}/Merged.NCGR'
    pal = paths['Palette'].strip()
    for lv in range(3):                      # every level index: the record keeps the base track's
        bp = {}
        for kind in ('BGFrame', 'BGTile'):
            t = open(os.path.join(src, f'MAP_{kind}_0.pkg'), 'rb').read().decode('latin1')
            bp[kind] = dict(ln.split(None, 1) for ln in t.replace('\r', '').split('\n') if ln.strip())
        open(os.path.join(out, f'MAP_BGMap_{lv}.pkg'), 'wb').write(
            crlf([f'ScreenInfo\tBG/{name}/Map.NSCR', f'CharInfo\t{merged}', f'Palette\t\t{pal}']))
        for kind in ('BGFrame', 'BGTile'):
            open(os.path.join(out, f'MAP_{kind}_{lv}.pkg'), 'wb').write(
                crlf([f'ScreenInfo\t{bp[kind]["ScreenInfo"].strip()}', f'CharInfo\t{merged}', f'Palette\t\t{pal}']))
        open(os.path.join(out, f'MAP_INFO_{lv}.pkg'), 'wb').write(crlf([f'MAPItemTransforms\tBG/{name}/Map.info']))
    return f'{len(tiles)} map tiles, {s:.1f} world units per pixel'


def materials(model, texs, pals, colours, solid=False):
    tex_by_name, pal_by_name = {t.name: t for t in texs}, dict(pals)
    mats = []
    bank_tex, bank_pal, tex_key = [], [], {}
    for mt in model.mats:
        dif = [x * 1.0 for x in rgb_parts(mt.dif_amb & 0x7FFF)]
        amb = [x * 1.0 for x in rgb_parts((mt.dif_amb >> 16) & 0x7FFF)]
        t = tex_by_name.get(mt.tex)
        if t is None and solid and not mt.tex:
            # A white texel preserves untextured vertex colours through the texture remapper.
            if 'solid' not in tex_key:
                bank_tex.append(('solid', 3 << 26, bytes(32)))
                bank_pal.append(('solid_pl', b'\xff\x7f' * 16))
                tex_key['solid'] = 'solid'
            mats.append(dict(tex='solid', pal='solid_pl', w=8, h=8,
                             poly_attr=(mt.poly_attr & 0x001FB0F0) | 0x08000000,
                             dl_teximage=0, dif=dif, amb=amb, tscale=(1, 1)))
            continue
        if t is None:
            mats.append(None); continue
        flip = (mt.teximage >> 18) & 3
        key = (mt.tex, mt.pal, flip)
        if key not in tex_key:
            nm = f'{len(tex_key):02d}{mt.tex}'[:15]
            pal = pal_by_name.get(mt.pal, b'')
            if t.fmt in (5, 7):
                im = dstex.decode(t.fmt, t.w, t.h, t.data, pal, t.idx, t.color0)
                fmt, data, pdata, c0 = dstex.encode_pal(im, colours)
            else:
                fmt, data, c0 = t.fmt, t.data, t.color0
                pdata = pal
            param = fmt << 26 | dstex.size_bits(t.w) << 20 | dstex.size_bits(t.h) << 23 | int(c0) << 29 | flip << 18
            bank_tex.append((nm, param, data))
            bank_pal.append((nm[:12] + '_pl', pdata))
            tex_key[key] = nm
        nm = tex_key[key]
        poly = (mt.poly_attr & 0x001FB0F0) | 0x08000000      # no hardware lights; alpha, culling, fog (bit 15) kept
        mats.append(dict(tex=nm, pal=nm[:12] + '_pl', w=t.w, h=t.h, poly_attr=poly,
                         dl_teximage=mt.teximage & 0x00030000, flip=flip, dif=dif, amb=amb,
                         tscale=getattr(mt, 'tscale', (1.0, 1.0)), toff=getattr(mt, 'toff', 0.0)))
        if hasattr(mt, 'turns'):                # a texture that turns (mkds_anim.py)
            mats[-1]['turns'] = mt.turns
    return mats, bank_tex, bank_pal


def cut_strip(typ, vs, size):
    """Cut a long triangle / quad strip into pieces no wider than size (2 vertices repeat per cut)."""
    if typ < 2:
        return [(typ, vs)]
    out, start = [], 0
    while True:
        lo, hi, end = list(vs[start][0]), list(vs[start][0]), len(vs)
        for i in range(start, len(vs)):
            lo, hi = list(map(min, lo, vs[i][0])), list(map(max, hi, vs[i][0]))
            if i - start >= 4 and (i - start) % 2 == 0 and i + 2 < len(vs) and math.dist(lo, hi) > size:
                end = i                             # an even cut keeps the winding
                break
        out.append((typ, vs[start:end]))
        if end == len(vs):
            return out
        start = end - 2


def spatial_chunks(prims, k):
    """Split [(material, type, verts)] into at most k spatially compact groups (order kept within each).

    The game culls a track chunk as a whole, by its bounding sphere, so what it submits per frame is
    polygons x the chance that the sphere is in view: split the group with the largest polygons x box
    diagonal, each time at the x, z or size cut that lowers that sum the most (size: a few huge polygons
    would otherwise keep all their small neighbours in view)."""
    items = []
    for i, (_, typ, wv) in enumerate(prims):
        ps, nv = [v[0] for v in wv], len(wv)
        lo, hi = [min(q[a] for q in ps) for a in range(3)], [max(q[a] for q in ps) for a in range(3)]
        npoly = max(1, (nv // 3, nv // 4, nv - 2, (nv - 2) // 2)[typ])
        items.append((i, npoly, lo, hi))

    def sweep(seq):                                 # cost of every prefix
        lo, hi, npoly, out = [math.inf] * 3, [-math.inf] * 3, 0, []
        for _, c, l, h in seq:
            lo, hi, npoly = list(map(min, lo, l)), list(map(max, hi, h)), npoly + c
            out.append(npoly * math.dist(lo, hi))
        return out

    groups = [(sweep(items)[-1], items)]
    while len(groups) < k:
        j = max((g for g in range(len(groups)) if len(groups[g][1]) > 1), key=lambda g: groups[g][0], default=None)
        if j is None:
            break
        best = None
        for key in (lambda it: it[2][0] + it[3][0], lambda it: it[2][2] + it[3][2], lambda it: math.dist(it[2], it[3])):
            o = sorted(groups[j][1], key=key)
            left, right = sweep(o), sweep(o[::-1])[::-1]
            for c in range(1, len(o)):
                if best is None or left[c - 1] + right[c] < best[0]:
                    best = (left[c - 1] + right[c], (left[c - 1], o[:c]), (right[c], o[c:]))
        groups[j:j + 1] = best[1:]
    return [[prims[i] for i in sorted(it[0] for it in g)] for _, g in groups]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('track')
    ap.add_argument('mods')
    ap.add_argument('--name')
    ap.add_argument('--base', default='ff_easy')
    ap.add_argument('--slot', type=int)
    ap.add_argument('--chunks', type=int, default=32, help='track chunks = sections (the game holds 32)')
    ap.add_argument('--scale', type=float, default=20.0)
    ap.add_argument('--colours', type=int, default=256, choices=(16, 256))
    ap.add_argument('--reverse', action='store_true')
    ap.add_argument('--view', type=float, default=3.2, help='view distance / fog, x M&M\'s own')
    ap.add_argument('--allvis', action='store_true', help='every section draws every chunk')
    ap.add_argument('--wall', type=float, default=20.0, help='edge wall height, model units')
    a = ap.parse_args()
    name = a.name or f'xp_mm_{a.track}'[:19]
    S = a.scale
    out_dir = os.path.join(a.mods, 'Tracks', name)
    os.makedirs(out_dir, exist_ok=True)

    # --- collision + nav
    main_tris = coll_mesh(a.track)
    typed = {k: coll_mesh(a.track, '_' + k) for k in ('boosts', 'jumps', 'slides', 'slowdowns')}
    floors_m = [t for t in main_tris + sum(typed.values(), []) if abs(tri_normal(t)[1]) >= 0.45]
    nav, navw, edges = build_nav(a.track, floors_m, S, a.reverse)
    walls = read_walls(a.track)
    segs = wall_segments(walls)
    nav, navw, _ = build_nav(a.track, floors_m, S, a.reverse, fit_route(edges, segs, floors_m))
    K = max(1, min(a.chunks, 32))
    n = len(nav)
    chunk_of_nav = [i * K // n for i in range(n)]

    def chunk_at(pw):
        return chunk_of_nav[nearest_index(navw, pw)]

    ctris = []
    for t in main_tris + sum(typed.values(), []):
        nrm = tri_normal(t)
        w = [mul(p, S) for p in t]
        c = mul(add(add(w[0], w[1]), w[2]), 1 / 3)
        if abs(nrm[1]) >= 0.45:                     # floor: winding so the normal points up
            if nrm[1] < 0:
                w = [w[0], w[2], w[1]]
            surf = chunk_at(c)
        else:                                       # wall: normal towards the road
            near = navw[nearest_index(navw, c)]
            if dot(tri_normal(w), sub(near, c)) < 0:
                w = [w[0], w[2], w[1]]
            surf = 0x1FE
        ctris.append((tuple(tuple(round(v * FX) for v in p) for p in w), surf))
    # Walls: M&M's own (its collision mesh is floor only). A loop's segment faces the nearest route point
    # in sight (one rule per loop is wrong where the track crosses itself: alien, abstract); obstacles in
    # the road face outwards. An open line is a barrier with a face on each side.
    def add_wall(p0, p1, face, lo, hi):
        q = [mul(v, S) for v in ((p0[0], p0[1] - lo, p0[2]), (p1[0], p1[1] - lo, p1[2]),
                                 (p1[0], p1[1] + hi, p1[2]), (p0[0], p0[1] + hi, p0[2]))]
        for t in ((q[0], q[1], q[2]), (q[0], q[2], q[3])):
            if dot(tri_normal(t), face) < 0:
                t = (t[0], t[2], t[1])
            ctris.append((tuple(tuple(round(v * FX) for v in p) for p in t), 0x1FE))

    route = [mul(p, 1 / S) for p in navw]
    walls = walls + outline_gaps(walls, segs, route)
    wall_floors = [t for t in floors_m if abs(tri_normal(t)[1]) > 0.3]
    n_walls = n_blind = 0
    for g, pts in walls:
        obstacle = g >= 0 and not any(in_loop(p, pts) for p in route)
        for p0, p1, _ in wall_segments([(g, pts)]):
            ln = math.dist((p0[0], p0[2]), (p1[0], p1[2]))
            if ln < 1e-3:
                continue
            out = ((p1[2] - p0[2]) / ln, 0.0, -(p1[0] - p0[0]) / ln)
            # a road may pass over the wall (bridges): stop the wall under that floor
            hi = a.wall
            for k in range(int(ln / 3) + 2):
                q = add(p0, mul(sub(p1, p0), k / (int(ln / 3) + 1)))
                for off in (-1.5, 1.5):
                    x, z = q[0] + out[0] * off, q[2] + out[2] * off
                    ys = (height_at(t, x, z) for t in wall_floors
                          if min(v[0] for v in t) <= x <= max(v[0] for v in t) and min(v[2] for v in t) <= z <= max(v[2] for v in t))
                    hi = min([hi] + [y - q[1] - 1 for y in ys if y is not None and y > q[1] + 4])
            if g >= 0:
                m = add(mul(add(p0, p1), 0.5), mul(out, 0.05))
                if obstacle:
                    flip = in_loop(m, pts)
                else:
                    see = next((p for p in sorted(route, key=lambda p: math.dist((p[0], p[2]), (m[0], m[2])))[:60]
                                if abs(p[1] - m[1]) < 8 and not any(
                                    (c, d) != (p0, p1) and abs((c[1] + d[1]) / 2 - m[1]) < 8
                                    and cross_param(add(m, mul(sub(p, m), 0.02)), p, c, d) is not None for c, d, _ in segs)), None)
                    if see is None:
                        flip = in_loop(m, pts) != (sum(in_loop(p, pts) for p in route) * 2 > n)
                        n_blind += 1
                    else:
                        flip = dot(sub(see, m), out) < 0
                if flip:
                    out = mul(out, -1)
                add_wall(p0, p1, out, 4, hi)
            else:
                for o in (out, mul(out, -1)):
                    add_wall(add(p0, mul(o, 0.5)), add(p1, mul(o, 0.5)), o, 4, hi)
            n_walls += 1
    # Where M&M has no wall between the road and the control-line ends, those ends stop the kart.
    n_edge_walls = 0
    for side in (0, 1):
        for i in range(len(edges)):
            p0, p1 = edges[i][side], edges[(i + 1) % len(edges)][side]
            if math.dist((p0[0], p0[2]), (p1[0], p1[2])) > 60:   # gaps (start/finish wrap) stay open
                continue
            m, near = mul(add(p0, p1), 0.5), route[i]
            if any(cross_param(near, m, c, d) is not None and abs((c[1] + d[1]) / 2 - near[1]) < 10 for c, d, _ in segs):
                continue
            add_wall(p0, p1, sub(near, m), 2, a.wall)
            n_edge_walls += 1
    # Apron floor: the control-line strip itself, just under the mesh floor, so the gaps between
    # the modelled road and the edge walls (verges, turn run-off) cannot be fallen through.
    n_apron = 0
    for i in range(len(edges)):
        e0, e1 = edges[i], edges[(i + 1) % len(edges)]
        if max(math.dist((e0[k][0], e0[k][2]), (e1[k][0], e1[k][2])) for k in (0, 1)) > 60:
            continue
        q = [mul((v[0], v[1] - 0.3, v[2]), S) for v in (e0[0], e0[1], e1[1], e1[0])]
        surf = chunk_at(mul(add(q[0], q[2]), 0.5))
        for t in ((q[0], q[1], q[2]), (q[0], q[2], q[3])):
            if tri_normal(t)[1] < 0:
                t = (t[0], t[2], t[1])
            ctris.append((tuple(tuple(round(v * FX) for v in p) for p in t), surf))
            n_apron += 1
    tris = [(p[0], p[1], p[2], surf, 0x4210) for p, surf in ctris]
    tc_raw = tc_build.build(tris, tc_build.corner_flags(nav), [(0, n)], [])
    open(os.path.join(out_dir, 'tc'), 'wb').write(tc_build.lz11_compress(tc_raw))


    # --- render model -> chunks
    models, texs, pals = nsbmd.load(os.path.join(MM, f'{a.track}_track.bin'))
    model = models[0]
    mats, bank_tex, bank_pal = materials(model, texs, pals, a.colours)
    prims = []
    for mi, me in sbc_material_order(model.render):
        mat = mats[mi] if mi is not None else None
        if mat is None:
            continue
        for typ, vs in mesh_prims(model.meshes[me].dl, model.up_scale, mat['tscale'], mat['dif'], mat['amb']):
            prims += [(mat, ty, [(mul(p, S), st, c) for p, st, c in part]) for ty, part in cut_strip(typ, vs, STRIP_MAX)]
    # Chunks are spatial, sections follow the route: the game only links them through the `se` masks.
    chunks = []
    for group in spatial_chunks(prims, K):
        ch = {}
        for mat, typ, wv in group:
            ch.setdefault(id(mat), (mat, []))[1].append((typ, wv))
        chunks.append(ch)
    chunks += [dict() for _ in range(K - len(chunks))]
    # One vertex scale for all chunks, so vertices shared across a chunk edge round alike (no cracks).
    amax = max(abs(c) for _, _, wv in prims for v in wv for c in v[0])
    vshift = max(0, math.ceil(math.log2(max(1.0, amax * FX / 32000))))
    # --- sections: section s draws every chunk that reaches out of the solid fog around the section's
    # route; what is behind or beside the camera is left to the game's own per-chunk frustum culling.
    fog_start, fog_slope, fog_solid = fog_params(S * a.view)
    view = (fog_solid if MM_SKY.get(a.track, (0, 0, 1))[2] else MM_COLLOS_FAR * S * a.view) * 1.05
    spheres = []
    for ch in chunks:
        sp = []
        for _, prims in ch.values():
            for _, wv in prims:
                ps = [v[0] for v in wv]
                c = mul(ps[0], 0.0)
                for q in ps:
                    c = add(c, q)
                c = mul(c, 1 / len(ps))
                sp.append((c, max(math.dist(c, q) for q in ps)))
        spheres.append(sp)
    masks = []
    for s in range(K):
        pts = [navw[i] for i in range(n) if chunk_of_nav[i] == s]
        m = 1 << s                                  # the game always shows chunk s in section s
        for c in range(K):
            if a.allvis or any(math.dist(p, cc) - r <= view for cc, r in spheres[c] for p in pts):
                m |= 1 << c
        masks.append(m)
    open(os.path.join(out_dir, 'se'), 'wb').write(struct.pack('<%dI' % (K + 2), K, *masks, 0))
    nvis = sum(bin(m).count('1') for m in masks)
    print(f'sections: {nvis}/{K * K} chunk draws (view distance {view:.0f})')
    pkg = [f'Track_texture\tTracks/{name}/tt', f'TrackCol\tTracks/{name}/tc', f'Entities\tTracks/{name}/en',
           f'Sections\tTracks/{name}/se']
    total_dl = 0
    for k, ch in enumerate(chunks):
        batches = list(ch.values())
        if not batches:                              # keep every chunk loadable: a degenerate triangle
            m0 = next(m for m in mats if m)
            p = navw[[i for i in range(n) if chunk_of_nav[i] == k][0]]
            batches = [(m0, [(0, [(p, (0, 0), 0x7FFF)] * 3)])]
        tnd, tnm, bbox, sph = write_tnd(batches, vshift)
        total_dl += len(tnd)
        open(os.path.join(out_dir, f't{k + 1}d'), 'wb').write(tc_build.lz11_compress(tnd))
        open(os.path.join(out_dir, f't{k + 1}m'), 'wb').write(tnm)
        pkg += [f'Track{k + 1}\tTracks/{name}/t{k + 1}d', f'Track{k + 1}_remap\tTracks/{name}/t{k + 1}m']
    if a.track in MM_SKY:
        pkg += write_sky(out_dir, name, MM_SKY[a.track][0])
    tt = write_tt(bank_tex, bank_pal)
    open(os.path.join(out_dir, 'tt'), 'wb').write(tc_build.lz11_compress(tt))

    # --- entities
    base_ents, _ = track_en.parse(open(os.path.join(xp_pack.find_ci(os.path.join(ROOT, 'extract', 'files', 'Tracks'), a.base), 'en'), 'rb').read())
    H = lambda s: track_en.sthash(s.encode())
    ents = [e for e in base_ents if e['type'] == H('LevelProperties')][:1]
    intro_prop = None
    for e in base_ents:
        if e['type'] == H('ReplayCamera') and e['props']:
            intro_prop = e['props'][0]
            break

    def ent(typ, nm, pos, props=()):
        return dict(type=H(typ), name=H(nm), mode=-1, pos=tuple(round(c * FX) for c in pos), rot=(0, 0, 0),
                    props=list(props))
    navp = [((v[0] / FX, v[1] / FX, v[2] / FX), (v[6] / FX, v[7] / FX, v[8] / FX), v[9]) for v in nav]
    for r, frac in enumerate((0.15, 0.45, 0.75)):           # item box rows across the road
        p, side, width = navp[int(frac * n)]
        for j in range(4):
            off = (j - 1.5) / 4 * width * 0.8
            ents.append(ent('Pickup', f'{name}_box{r}_{j}', (p[0] + side[0] * off, p[1] + 70, p[2] + side[2] * off)))
    boosts = typed['boosts']
    gap = 150                                                # one pad per boost face cluster
    while True:
        seen = []
        for t in boosts:
            c = mul(mul(add(add(t[0], t[1]), t[2]), 1 / 3), S)
            if all(math.dist(c, s) > gap for s in seen):
                seen.append(c)
        if len(seen) <= MAX_BOOST_PADS:
            break
        gap *= 1.1
    ents += [ent('BoostPad', f'{name}_boost{i + 1}', c) for i, c in enumerate(seen)]
    for i in range(12):                                      # replay cameras beside the road
        p, side, width = navp[i * n // 12]
        pos = (p[0] + side[0] * width * 0.9, p[1] + 180, p[2] + side[2] * width * 0.9)
        props = [intro_prop] if (intro_prop and i in (0, 4, 8)) else []
        ents.append(ent('ReplayCamera', f'{name}_cam{i}', pos, props))
    sky = MM_SKY.get(a.track)
    if sky and ents:                                         # the track's own sky (see MM_SKY)
        clear, fog, fog_on = sky
        set_props(ents[0], H, [('FogEnabled', 5, fog_on), ('FogColour', 3, fog), ('BackgroundColour', 3, clear),
                               ('FogOffset', 0, fog_start), ('FogSlope', 0, fog_slope)])
    open(os.path.join(out_dir, 'en'), 'wb').write(track_en.build(ents))
    mpx = write_minimap(a.mods, name, a.base, [p for p, _, _ in navp])
    print(f'minimap: BG/{name}, {mpx}')

    open(os.path.join(out_dir, 'Track.pkg'), 'wb').write(('\r\n'.join(pkg) + '\r\n').encode())
    xp_pack.register(a.mods, name, a.base)
    if a.slot is not None:
        print(f'slot {a.slot}: {xp_pack.set_slot(a.mods, a.slot, name)} -> {name}')
    texb = sum(len(d) for _, _, d in bank_tex) + sum(len(d) for _, d in bank_pal)
    lap = nav[-1][12] / FX
    print(f'{name}: {len(ctris)} collision tris ({n_walls} wall segments, {n_blind} facing by loop, {n_edge_walls} at control-line ends, {n_apron} apron), {n} nav points, '
          f'lap {lap:.0f}, {K} chunks, display lists {total_dl} bytes, textures {len(bank_tex)} = {texb} bytes, '
          f'{len(ents)} entities')
    # Budgets. Main memory: with a mod folder that adds files the game heap moves to expansion RAM
    # (runtime/src/hle/heap.c, race arena 1.78 MB + 8 MB), so the DS's ~690 KB limit for track
    # data no longer applies (M&M city, 1.1 MB, races). Textures: the bank goes to its own extended
    # texture page (512 KB image + 128 KB palette), see write_tt.
    budget = total_dl + texb + len(tc_raw)
    if budget > 8 * 1024 * 1024:
        print(f'WARNING: {budget // 1024} KB of track data: more than the expansion heap holds')
    palb = sum(len(d) + 15 & ~15 for _, d in bank_pal)
    if texb - palb > 512 * 1024 or palb > 128 * 1024:
        print(f'WARNING: textures {(texb - palb) // 1024} KB / palettes {palb // 1024} KB exceed one extended '
              f'texture page (512 / 128 KB): try --colours 16')


if __name__ == '__main__':
    main()
