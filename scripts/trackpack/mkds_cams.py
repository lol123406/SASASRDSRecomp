"""Places for a converted track's ReplayCameras (pre-race shots, the camera after a race): beside the road, where the
track's own geometry leaves the best view of it. The game's tracks have 16-37 of them, mostly 20-140 units above
the road and 80-180 to the side; the game turns them itself (rotation is unused)."""
import math

COUNT = 24
INTROS = 3
REACH = 700                 # stretch of road a camera should see, each way
SIDES = (90, 130, 180)      # from the middle of the road
HEIGHTS = (45, 80, 130)
CLEAR = 30                  # free space wanted behind the camera


def triangles(prims):
    """(type, vertices) primitives of a display list -> triangles."""
    for typ, vs in prims:
        p = [v[0] for v in vs]
        if typ == 0:
            yield from (p[i:i+3] for i in range(0, len(p) - 2, 3))
        elif typ == 1:
            for i in range(0, len(p) - 3, 4):
                yield p[i:i+3]
                yield [p[i], p[i+2], p[i+3]]
        else:
            yield from (p[i:i+3] for i in range(len(p) - 2))


def prepare(tris):
    out = []
    for a, b, c in tris:
        e, f = [b[k] - a[k] for k in range(3)], [c[k] - a[k] for k in range(3)]
        out.append((a, e, f, [min(a[k], b[k], c[k]) for k in range(3)], [max(a[k], b[k], c[k]) for k in range(3)]))
    return out


def blocked(p, q, tris):
    d = [q[k] - p[k] for k in range(3)]
    lo, hi = [min(p[k], q[k]) for k in range(3)], [max(p[k], q[k]) for k in range(3)]
    for a, e, f, tlo, thi in tris:
        if tlo[0] > hi[0] or thi[0] < lo[0] or tlo[2] > hi[2] or thi[2] < lo[2] or tlo[1] > hi[1] or thi[1] < lo[1]:
            continue
        h = (d[1]*f[2] - d[2]*f[1], d[2]*f[0] - d[0]*f[2], d[0]*f[1] - d[1]*f[0])
        det = e[0]*h[0] + e[1]*h[1] + e[2]*h[2]
        if abs(det) < 1e-9:
            continue
        s = (p[0] - a[0], p[1] - a[1], p[2] - a[2])
        u = (s[0]*h[0] + s[1]*h[1] + s[2]*h[2]) / det
        if u < 0 or u > 1:
            continue
        r = (s[1]*e[2] - s[2]*e[1], s[2]*e[0] - s[0]*e[2], s[0]*e[1] - s[1]*e[0])
        v = (d[0]*r[0] + d[1]*r[1] + d[2]*r[2]) / det
        if v < 0 or u + v > 1:
            continue
        if 0 < (f[0]*r[0] + f[1]*r[1] + f[2]*r[2]) / det < 1:
            return True
    return False


def place(points, tris):
    """points = the route (world positions, closed loop) -> [(position, intro shot?)] in lap order."""
    tris = prepare(tris)
    n = len(points)
    steps = [math.dist(points[i], points[(i + 1) % n]) for i in range(n)]
    at = [0]
    for s in steps:
        at.append(at[-1] + s)
    lap = at[-1]
    out = []
    for c in range(COUNT):
        want = lap * (c + 0.5) / COUNT
        i = max(k for k in range(n) if at[k] <= want)
        p, q = points[i], points[(i + 1) % n]
        size = math.hypot(q[0] - p[0], q[2] - p[2]) or 1
        side = ((q[2] - p[2]) / size, (p[0] - q[0]) / size)
        road = [(x[0], x[1] + 20, x[2]) for k, x in enumerate(points)
                if min(abs(at[k] - want), lap - abs(at[k] - want)) < REACH]
        reach = REACH + max(SIDES)
        near = [t for t in tris if all(t[3][k] < p[k] + reach and t[4][k] > p[k] - reach for k in (0, 2))]
        eye = (p[0], p[1] + 30, p[2])
        best = (-1, 0, (p[0], p[1] + HEIGHTS[0], p[2]))      # nothing free: over the road
        for s in (1, -1):
            for w in SIDES:
                for h in HEIGHTS:
                    cam = (p[0] + s*w*side[0], p[1] + h, p[2] + s*w*side[1])
                    far = math.dist(eye, cam)
                    behind = tuple(cam[k] + (cam[k] - eye[k]) * CLEAR / far for k in range(3))
                    if blocked(eye, behind, near):
                        continue
                    seen = sum(not blocked(cam, x, near) for x in road) / len(road)
                    best = max(best, (round(seen, 1), -abs(w - 130) - abs(h - 80), cam))
        if best[0] < 0:                                      # inside a tunnel: under its roof
            top = next((h for h in (60, 45, 30) if not blocked((p[0], p[1] + 10, p[2]), (p[0], p[1] + h + 10, p[2]), near)), 20)
            best = (0, 0, (p[0], p[1] + top, p[2]))
        out.append(best)
    intro = {max(range(k * COUNT // INTROS, (k + 1) * COUNT // INTROS), key=lambda i: out[i][:2]) for k in range(INTROS)}
    return [(cam, i in intro, seen) for i, (seen, _, cam) in enumerate(out)]
