"""Quick look at an OBJ exported by forest.py: z-buffered, textured (nearest), lambert-lit software
render to a PNG. For checking the decoder, not for speed.

Usage: python -I scripts/apkgfx/preview.py <file.obj> <out.png> [--size 512] [--yaw 35] [--pitch 20]
       [--views 4]  (several yaws side by side)
"""
import argparse
import math
import os
from PIL import Image


def load_obj(path):
    d = os.path.dirname(path)
    V, T, faces, mats, cur = [], [], [], {}, None
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'mtllib':
            name = None
            for ml in open(os.path.join(d, p[1])):
                q = ml.split()
                if q and q[0] == 'newmtl':
                    name = q[1]
                    mats[name] = None
                elif q and q[0] == 'map_Kd':
                    mats[name] = Image.open(os.path.join(d, q[1])).convert('RGBA')
        elif p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p[0] == 'vt':
            T.append(tuple(map(float, p[1:3])))
        elif p[0] == 'usemtl':
            cur = mats.get(p[1])
        elif p[0] == 'f':
            idx = [tuple(int(x) - 1 if x else -1 for x in (c.split('/') + [''])[:2]) for c in p[1:4]]
            faces.append((idx, cur))
    return V, T, faces


def render(V, T, faces, size, yaw, pitch):
    xs, ys, zs = zip(*V)
    c = [(max(a) + min(a)) / 2 for a in (xs, ys, zs)]
    r = max(max(a) - min(a) for a in (xs, ys, zs)) / 2 or 1
    cy, sy, cp, sp = math.cos(yaw), math.sin(yaw), math.cos(pitch), math.sin(pitch)
    P = []
    for x, y, z in V:
        x, y, z = x - c[0], y - c[1], z - c[2]
        x, z = x * cy + z * sy, -x * sy + z * cy
        y, z = y * cp - z * sp, y * sp + z * cp
        P.append((size / 2 + x / r * size * 0.45, size / 2 - y / r * size * 0.45, z))
    img = Image.new('RGB', (size, size), (40, 44, 52))
    px = img.load()
    zb = [[-1e30] * size for _ in range(size)]
    light = (0.4, 0.7, 0.6)
    for (ia, ib, ic), tex in ((f[0], f[1]) for f in faces):
        a, b, cc = P[ia[0]], P[ib[0]], P[ic[0]]
        wa, wb, wc = V[ia[0]], V[ib[0]], V[ic[0]]
        ux, uy, uz = wb[0] - wa[0], wb[1] - wa[1], wb[2] - wa[2]
        vx, vy, vz = wc[0] - wa[0], wc[1] - wa[1], wc[2] - wa[2]
        n = (uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx)
        ln = math.sqrt(sum(k * k for k in n)) or 1
        shade = 0.45 + 0.55 * abs(sum(n[i] / ln * light[i] for i in range(3)))
        area = (b[0] - a[0]) * (cc[1] - a[1]) - (b[1] - a[1]) * (cc[0] - a[0])
        if abs(area) < 1e-9:
            continue
        x0, x1 = max(int(min(a[0], b[0], cc[0])), 0), min(int(max(a[0], b[0], cc[0])) + 1, size - 1)
        y0, y1 = max(int(min(a[1], b[1], cc[1])), 0), min(int(max(a[1], b[1], cc[1])) + 1, size - 1)
        ta = T[ia[1]] if ia[1] >= 0 and T else None
        tb = T[ib[1]] if ib[1] >= 0 and T else None
        tc = T[ic[1]] if ic[1] >= 0 and T else None
        tw, th = tex.size if tex else (1, 1)
        tpx = tex.load() if tex else None
        for y in range(y0, y1 + 1):
            for x in range(x0, x1 + 1):
                w0 = ((b[0] - x) * (cc[1] - y) - (b[1] - y) * (cc[0] - x)) / area
                w1 = ((cc[0] - x) * (a[1] - y) - (cc[1] - y) * (a[0] - x)) / area
                w2 = 1 - w0 - w1
                if w0 < 0 or w1 < 0 or w2 < 0:
                    continue
                z = w0 * a[2] + w1 * b[2] + w2 * cc[2]
                if z <= zb[y][x]:
                    continue
                col = (200, 200, 200)
                if tpx and ta and tb and tc:
                    u = w0 * ta[0] + w1 * tb[0] + w2 * tc[0]
                    v = w0 * ta[1] + w1 * tb[1] + w2 * tc[1]
                    t = tpx[int(u * tw) % tw, int((1 - v) * th) % th]
                    if t[3] < 64:
                        continue
                    col = t[:3]
                zb[y][x] = z
                px[x, y] = tuple(int(k * shade) for k in col)
    return img


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('obj')
    ap.add_argument('out')
    ap.add_argument('--size', type=int, default=400)
    ap.add_argument('--yaw', type=float, default=35)
    ap.add_argument('--pitch', type=float, default=20)
    ap.add_argument('--views', type=int, default=1)
    a = ap.parse_args()
    V, T, faces = load_obj(a.obj)
    imgs = [render(V, T, faces, a.size, math.radians(a.yaw + k * 360 / a.views), math.radians(a.pitch)) for k in range(a.views)]
    out = Image.new('RGB', (a.size * len(imgs), a.size))
    for k, im in enumerate(imgs):
        out.paste(im, (k * a.size, 0))
    out.save(a.out)
    print('wrote', a.out)


if __name__ == '__main__':
    main()
