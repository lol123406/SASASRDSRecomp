"""Shiny mode: a sun for each track that lays the trees' shadows across the road (docs/SHINY_MODE.md).

  .venv/Scripts/python.exe scripts/shiny_sun.py TRACK...|all [--write] [--tracks PACK/Tracks]    (needs extract/files/Tracks)
Tries 36 directions at a few heights: the shadow of every tree, fence and object beside the road is laid out by the rules of
the shadow map (platform/gl/shiny_draw.c), and the direction that shades the most places along the road wins, a high sun
before a low one that is hardly better. --write puts "sun X Y Z" into data/lights/shiny_<track>.txt.
"""
import math, os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, 'analysis')]
import glow_audit, track_tc     # noqa: E402

OUT = os.path.join(os.path.dirname(HERE), 'data', 'lights')
MARK = '# lays the tree shadows across the road (scripts/shiny_sun.py)'
DEFAULT = (0.45, 1.0, 0.30)
HEIGHTS = (35, 40, 45, 50)              # degrees over the horizon; the game's loader allows 30 and up
MOST = 35                               # percent of the road: patches of shade, not a dark road
PROP_PAD, CUT_PAD, CUT_HIGH = 80, 300, 40
CELL = 400


def casters(folder):
    """[(sample points, lowest road height the shadow reaches, area of one sample)]"""
    im, chunks, props, fmt = glow_audit.load(folder)
    holes = {}
    for t, i in im.items():
        a = i.convert('RGBA').getchannel('A').histogram()
        holes[t] = fmt[t] not in (1, 6) and sum(a[:128]) > 0.05 * sum(a)
    out = []

    def add(q, floor):
        e = [math.dist(q[k], q[(k + 1) % len(q)]) for k in range(len(q))]
        pts = []
        if len(q) == 4:
            a, b, c, d = q
            for u in (.2, .5, .8):
                for v in (.15, .5, .85):
                    pts.append([(a[i] * (1 - u) + b[i] * u) * (1 - v) + (d[i] * (1 - u) + c[i] * u) * v for i in range(3)])
        else:
            m = [sum(v[i] for v in q) / 3 for i in range(3)]
            pts = [m] + [[(m[i] + v[i]) / 2 for i in range(3)] for v in q]
        out.append((pts, floor, max(e) * min(e) / len(pts)))
    for t, _, q, _, alpha, *_ in chunks:
        if holes.get(t) and alpha == 31 and max(v[1] for v in q) - min(v[1] for v in q) >= CUT_HIGH:
            add(q, min(v[1] for v in q) - CUT_PAD)
    for ss, ball, _ in props.values():
        if not 6 <= ball[3] <= 1500:
            continue
        ss = [s for s in ss if s[4] == 31 and fmt.get(s[0]) not in (1, 6)]
        if ss:
            low = min(v[1] for s in ss for v in s[2])
            for s in ss:
                add(s[2], low - PROP_PAD)
    return out


def search(folder):
    nav = track_tc.parse_tc(glow_audit.read(os.path.join(glow_audit.TRACKS, folder, 'tc')))['nav']
    road = []
    for a, b in zip(nav, nav[1:]):      # every ~60 units
        p, q = [v / 4096 for v in a[:3]], [v / 4096 for v in b[:3]]
        n = max(1, min(12, int(math.dist(p, q) / 60))) if math.dist(p, q) < 900 else 1
        road += [([p[c] + (q[c] - p[c]) * k / n for c in range(3)], min(250, a[9] / 2)) for k in range(n)]        # the field is the way between the walls, huge in the open
    grid = {}
    for i, (p, _) in enumerate(road):
        grid.setdefault((int(p[0] // CELL), int(p[2] // CELL)), []).append(i)

    def under(x, z, y):
        """The road point below a place: nearest on the level, not above y."""
        best, at = 1e9, None
        cx, cz = int(x // CELL), int(z // CELL)
        for i in (i for a in (-1, 0, 1) for b in (-1, 0, 1) for i in grid.get((cx + a, cz + b), ())):
            p = road[i][0]
            if p[1] > y + 10:
                continue
            d = math.hypot(p[0] - x, p[2] - z)
            if d < best:
                best, at = d, i
        return at, best
    cast = []
    for pts, floor, area in casters(folder):
        for p in pts:
            i, d = under(p[0], p[2], p[1])
            if i is not None and road[i][0][1] >= floor:
                cast.append((p, floor, area))
    if len(cast) > 6000:                # thinned evenly: the ranking stays, the search takes seconds
        k = len(cast) / 6000
        cast = [(p, f, a * k) for p, f, a in (cast[int(j * k)] for j in range(6000))]

    def score(sun):
        hit = {}
        for p, floor, area in cast:
            y = road[under(p[0], p[2], p[1])[0]][0][1]
            for _ in range(2):          # the road where the shadow lands may lie higher or lower
                t = (p[1] - y) / sun[1]
                x, z = p[0] - sun[0] * t, p[2] - sun[2] * t
                i, d = under(x, z, p[1])
                if i is None:
                    break
                y = road[i][0][1]
            if i is not None and d < road[i][1] and y >= floor:
                hit[i] = hit.get(i, 0) + area
        return 100 * sum(min(1, a / 4000) for a in hit.values()) / len(road)
    best = None
    for h in HEIGHTS:
        for a in range(0, 360, 10):
            s = (math.cos(math.radians(a)), math.tan(math.radians(h)), math.sin(math.radians(a)))
            v = score(s)
            v = min(v, 2 * MOST - v) * (1 + 0.008 * (h - HEIGHTS[0]))
            if not best or v > best[0]:
                best = (v, s, h, a)
    return score(DEFAULT), score(best[1]), best, len(cast)


def run(track, folder, write):
    old, new, (_, sun, h, a), n = search(folder)
    use = min(new, 2 * MOST - new) >= min(old, 2 * MOST - old) + 1.95
    print('%-18s casters %5d  road shaded: default sun %5.1f %%, best %5.1f %% at %d deg high, towards %d  %s' %
          (track, n, old, new, h, a, '' if use else "default kept"))
    path = os.path.join(OUT, 'shiny_%s.txt' % track)
    before = open(path).read().splitlines() if os.path.exists(path) else []
    if write and (use or MARK in before):
        rest = [l for l in before if l != MARK and not (MARK in before and l.startswith('sun '))]
        lines = [MARK, 'sun %.2f %.2f %.2f' % sun] * use + rest
        if not lines:
            os.remove(path)
            return
        with open(path, 'w', newline='\n') as f:
            f.write('\n'.join(lines) + '\n')


if __name__ == '__main__':
    args = glow_audit.options(sys.argv)
    folders = {n.lower(): n for n in os.listdir(glow_audit.TRACKS) if os.path.exists(os.path.join(glow_audit.TRACKS, n, 'tt')) and n.lower() not in ('testtrack', 'phystest')}
    want = [a.lower() for a in args[1:] if a[0] != '-']
    for t in (sorted(folders) if want == ['all'] else want):
        run(t, folders[t], '--write' in sys.argv)
