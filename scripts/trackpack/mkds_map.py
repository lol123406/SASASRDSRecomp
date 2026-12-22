"""Course maps of Mario Kart DS as SASR minimaps: the picture is the donor's own (Map2D/global*, 256x256), its place
over the track is fitted here, since the donor keeps it in code. Used by mkds_convert.py."""
import math

from PIL import Image

import mkds_menu

YELLOW = (255, 230, 0)               # the start mark


def shape(folder):
    """-> (road pixels of the map picture, middle of the start mark) or None."""
    d = folder / 'Map2D'
    if not (d / 'global1.NSCR').exists():
        return None
    im = mkds_menu.background(d / 'global', d / 'global1', d / 'global').convert('RGB')
    if im.size != (256, 256):            # CTGP's own maps: other layouts
        return None
    px = im.load()
    ink = {(x, y) for y in range(256) for x in range(256) if px[x, y] != (0, 0, 0)}
    start = [p for p in ink if px[p] == YELLOW]
    if not start:
        return None
    # Pieces without road grey are the START label
    road, todo = set(), set(ink)
    while todo:
        piece, edge = set(), [todo.pop()]
        while edge:
            x, y = edge.pop()
            piece.add((x, y))
            for q in ((x+a, y+b) for a in (-1, 0, 1) for b in (-1, 0, 1)):
                if q in todo:
                    todo.remove(q)
                    edge.append(q)
        if any(px[p] != (255, 255, 255) and px[p] != YELLOW and sum(px[p]) > 300 for p in piece):
            road |= piece
    x0, x1 = min(p[0] for p in start), max(p[0] for p in start)
    y0, y1 = min(p[1] for p in start), max(p[1] for p in start)
    for x in range(x0, x1 + 1):          # the mark's black squares
        for y in range(y0, y1 + 1):
            if (x, y) not in ink and sum(q in ink for q in ((x+1, y), (x-1, y), (x, y+1), (x, y-1))) > 2:
                road.add((x, y))
    return road, ((x0 + x1) / 2, (y0 + y1) / 2)


def fit(road, start, line):
    """Lay the route (x, z) on the picture's road -> (quarter turns, (k, tx, ty), share of the route on the road):
    picture = k * (x, z) turned + (tx, ty)."""
    pts = [line[0]]
    for p, q in zip(line, line[1:] + line[:1]):
        n = max(1, round(math.dist(p, q) / 60))
        pts += [(p[0] + (q[0]-p[0])*i/n, p[1] + (q[1]-p[1])*i/n) for i in range(n)]
    pts = pts[::max(1, len(pts) // 220)]
    some = sorted(road)[::max(1, len(road) // 350)]
    size = lambda v: math.hypot(max(p[0] for p in v) - min(p[0] for p in v), max(p[1] for p in v) - min(p[1] for p in v))
    scale = size(some) / size(line)
    best = None
    for turn in range(8):
        a, b = scale * math.cos(turn * math.pi / 4), scale * math.sin(turn * math.pi / 4)
        x, z = line[0]
        tx, ty = start[0] - a*x + b*z, start[1] - b*x - a*z
        for step in range(25):
            put = [(a*x - b*z + tx, b*x + a*z + ty) for x, z in pts]
            # every road pixel belongs to the nearest route point; the start mark holds the two starts together
            pairs = [(pts[min(range(len(put)), key=lambda i: (put[i][0]-u)**2 + (put[i][1]-v)**2)], (u, v)) for u, v in some]
            pairs += [(line[0], start)] * (len(some) // 6)
            n = len(pairs)
            mx, mz = sum(p[0][0] for p in pairs) / n, sum(p[0][1] for p in pairs) / n
            mu, mv = sum(p[1][0] for p in pairs) / n, sum(p[1][1] for p in pairs) / n
            sa = sum((x-mx)*(u-mu) + (z-mz)*(v-mv) for (x, z), (u, v) in pairs)
            sb = sum((x-mx)*(v-mv) - (z-mz)*(u-mu) for (x, z), (u, v) in pairs)
            ss = sum((x-mx)**2 + (z-mz)**2 for (x, z), _ in pairs)
            old = a, b
            a, b = sa / ss, sb / ss
            tx, ty = mu - a*mx + b*mz, mv - b*mx - a*mz
            if abs(a - old[0]) + abs(b - old[1]) < scale * 1e-4:
                break
        miss = sum(min((a*x - b*z + tx - u)**2 + (b*x + a*z + ty - v)**2 for u, v in some) for x, z in pts) / len(pts)
        away = sum(min((a*x - b*z + tx - u)**2 + (b*x + a*z + ty - v)**2 for x, z in pts) for u, v in some) / len(some)
        if best is None or miss + away < best[0]:
            best = miss + away, (a, b, tx, ty)
    a, b, tx, ty = best[1]
    # The donor only turns its maps by quarters. Then shift and size it until the route lies on the road.
    quarter = round(math.atan2(b, a) / (math.pi / 2)) % 4
    c, s = ((1, 0), (0, 1), (-1, 0), (0, -1))[quarter]
    k = math.hypot(a, b)
    mx, mz = sum(p[0] for p in pts) / len(pts), sum(p[1] for p in pts) / len(pts)
    u0, v0 = a*mx - b*mz + tx, b*mx + a*mz + ty
    far = {}

    def off(u, v):
        key = round(u), round(v)
        if key not in far:
            far[key] = min((math.hypot(key[0]-p[0], key[1]-p[1]) for d in range(7) for p in ring[d](key) if p in road), default=9)
        return far[key]
    ring = [lambda q, d=d: [(q[0]+i, q[1]+j) for i in range(-d, d+1) for j in range(-d, d+1) if max(abs(i), abs(j)) == d]
            for d in range(7)]

    def cost(k, u0, v0):
        put = [(u0 + k*(c*(x-mx) - s*(z-mz)), v0 + k*(s*(x-mx) + c*(z-mz))) for x, z in [line[0]] + pts]
        return sum(off(*p) for p in put[1:]) / len(pts) + math.dist(put[0], start) / 8

    now, step = cost(k, u0, v0), 2.0
    while step > 0.1:
        tries = [(k * (1 + e*step/100), u0 + i*step, v0 + j*step) for e in (-1, 0, 1) for i in (-1, 0, 1) for j in (-1, 0, 1)]
        new, at = min((cost(*t), t) for t in tries)
        if new < now - 1e-6:
            now, (k, u0, v0) = new, at
        else:
            step /= 2
    a, b = k*c, k*s
    tx, ty = u0 - a*mx + b*mz, v0 - b*mx - a*mz
    on = sum((round(a*x - b*z + tx), round(b*x + a*z + ty)) in road for x, z in pts) / len(pts)
    return quarter, (k, tx, ty), on


def picture(road):
    im = Image.new('L', (256, 256))
    for p in road:
        im.putpixel(p, 255)
    return im
