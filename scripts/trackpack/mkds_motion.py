"""Moving hazards of Mario Kart DS courses: the game's own update rules, run here step by step (60 a second).

Each function follows the decompilation (github.com/SMarioMan/mkds; USA names quoted) and returns the poses of one loop of
the motion, one per step; mkds_objects.write samples them into tables that the port plays (track_objects.c). What the game
draws at random comes from a fixed seed. A pose is (x, y, z, yaw, pitch, roll, width, height, texture), MKDS units and
degrees, relative to the object's position, or None while it is hidden; a negative width mirrors."""
import functools
import math
import random
import struct
from collections import namedtuple

FX = 4096
GRAVITY = 0x400 / FX
Point = namedtuple('Point', 'pos index flag wait kind far')       # POIT entry: +0, +0xC, +0xD, +0xE, +0x10, +0x12

add = lambda a, b: tuple(x + y for x, y in zip(a, b))
sub = lambda a, b: tuple(x - y for x, y in zip(a, b))
mul = lambda a, k: tuple(x * k for x in a)
dot = lambda a, b: sum(x * y for x, y in zip(a, b))
heading = lambda dx, dz: math.degrees(math.atan2(dx, dz))


def pose(x=0.0, y=0.0, z=0.0, yaw=0.0, pitch=0.0, roll=0.0, wide=1.0, high=1.0, texture=0):
    return x, y, z, yaw, pitch, roll, wide, high, texture


def unit(v):
    n = math.sqrt(dot(v, v))
    return (mul(v, 1 / n), n) if n else (v, 0.0)


class Segment:
    """BuildSegment: a cubic between two points, its length an estimate from the bends."""
    def __init__(self, before, a, b, after):
        d, n = unit(sub(b, a))
        self.a, self.b, self.p, self.q, self.length = a, b, a, b, n
        if not n:
            return
        if before:
            s, _ = unit(sub(b, before))
            extra = n * (1 - dot(d, s)) / 2
            self.p = add(a, mul(s, (n + extra) / 3))
            self.length += extra
        if after:
            s, _ = unit(sub(after, a))
            extra = n * (1 - dot(d, s)) / 2
            self.q = sub(b, mul(s, (n + extra) / 3))
            self.length += extra

    def curve(self, t):
        u = 1 - t
        w = u**3, 3*u*u*t, 3*u*t*t, t**3
        return tuple(w[0]*self.a[k] + w[1]*self.p[k] + w[2]*self.q[k] + w[3]*self.b[k] for k in range(3))

    def line(self, t):
        return add(self.a, mul(sub(self.b, self.a), t))


class Path:
    """BuildGroupPath."""
    def __init__(self, points, wraps):
        n = len(points)
        at = lambda i: points[i % n].pos if wraps or 0 <= i < n else None
        self.points, self.wraps, self.count = points, wraps, n if wraps else n - 1
        self.segments = [Segment(at(i-1) if n > 2 else None, at(i), at(i+1), at(i+2) if n > 2 else None) for i in range(self.count)]


def paths(s):
    out, at = [], 0
    for _, wraps, count in struct.iter_unpack('<BBH', s[b'PATH']):
        pts = []
        for k in range(at, at + count):
            x, y, z, i, flag, wait, kind, far = struct.unpack_from('<3i2B3h', s[b'POIT'], 20 * k)
            pts.append(Point((x / FX, y / FX, z / FX), i, flag, wait, kind, far))
        out.append(Path(pts, wraps))
        at += count
    return out


class Follower:
    """GroupFollower: goes along a path; closed ones go round, open ones there and back."""
    def __init__(self, path, speed, entry=0, forward=True):
        self.path, self.speed = path, speed
        self.setup(entry, forward)

    def setup(self, entry, forward=True):
        p = self.path
        if p.wraps:
            if not entry and not forward:
                entry = p.count
        elif not entry and not forward:
            forward = True
        elif entry == p.count:
            forward = False
        self.segment = entry if forward else entry - 1
        self.t, self.forward = (0.0 if forward else 1.0), forward
        n = len(p.points)
        self.origin, self.target = p.points[entry % n], p.points[(entry + (1 if forward else -1)) % n]

    def advance(self):
        """True when it reached a point; origin and target are the new stretch's."""
        p, was = self.path, p_length(self)
        self.t += (self.speed / was if was else 1.0) * (1 if self.forward else -1)
        if 0 < self.t < 1 or (self.forward and self.t <= 0) or (not self.forward and self.t >= 1):
            return False
        over = (self.t - 1 if self.forward else -self.t) * was
        n = len(p.points)
        self.origin = self.target
        if not p.wraps and self.segment == (p.count - 1 if self.forward else 0):
            self.t = 1.0 if self.forward else 0.0
            self.forward = not self.forward
            self.target = p.points[self.segment if not self.forward else 1]
            return True
        self.segment = (self.segment + (1 if self.forward else -1)) % p.count
        self.target = p.points[(self.segment + 1) % n if self.forward else self.segment]
        rest = over / (p_length(self) or 1)
        self.t = rest if self.forward else 1 - rest
        return True

    curve = property(lambda self: self.path.segments[self.segment].curve(self.t))
    line = property(lambda self: self.path.segments[self.segment].line(self.t))

    @property
    def curve_line(self):
        """GetGroupFollowerCurveXzLinearY."""
        x, _, z = self.curve
        return x, self.line[1], z


def p_length(f):
    return f.path.segments[f.segment].length


class WithSpeeds(Follower):
    """GroupFollowerWithSpeeds: points name a share of `unit` as speed (0: `share`)."""
    def __init__(self, path, unit_speed, share):
        self.per, self.default = unit_speed / 100, unit_speed * share / 100
        super().__init__(path, self.default)
        self.begin()

    def begin(self, entry=0):
        """SetupGroupFollowerWithSpeeds."""
        self.setup(entry)
        self.a, self.b = self.of(self.origin), self.of(self.target)
        self.speed = self.a

    def of(self, point):
        return self.per * point.wait if point.wait else self.default

    def advance(self):
        crossed = super().advance()
        if crossed:
            self.a, self.b = self.b, self.of(self.target)
        t = self.t if self.forward else 1 - self.t
        self.speed = self.a * (1 - t) + self.b * t
        return crossed


@functools.lru_cache(maxsize=None)
def box(path, percent):
    """UpdateGroupItemBox -> (places of one round, None where the box is out of reach, {entry: step it is there})."""
    f = WithSpeeds(path, 3.0, percent)
    out, at, last = [], {0: 0}, len(path.points) - 1
    while len(out) < 40000:
        ends = not path.wraps and f.segment == path.count - 1 and f.forward
        if f.advance():
            if f.origin.kind:               # from here back to the start
                f.begin()
            if f.forward and not f.segment and (len(out) > 1 or path.count > 1):
                break
            if f.forward:
                at.setdefault(f.segment, len(out))
            elif ends:
                at.setdefault(last, len(out))
        x, y, z = f.curve
        out.append(None if f.origin.flag and f.target.flag else (x, y + 16, z))
    return tuple(out), at


def turn(yaw, to, share):
    return yaw + ((to - yaw + 180) % 360 - 180) * share


@functools.lru_cache(maxsize=None)
def drive(path, percent):
    """func_020e2630 (cars, trucks, buses) -> (poses of one round, {entry: step it is there})."""
    f = Follower(path, percent * 3 / 100)
    out, at, yaw, share = [], {0: 0}, None, percent * 0xFA / 100 / FX
    old = f.path.segments[-1].curve(0.999)
    for lap in range(3):                    # the first rounds settle the turning
        out, at = [], {f.segment: 0}
        while True:
            crossed = f.advance()
            if crossed and not f.segment and out:
                break
            if crossed:
                at[f.segment] = len(out)
            new = f.curve_line
            dx, dy, dz = sub(new, old)
            level = math.hypot(dx, dz)
            to = heading(dx, dz) if level > 1e-3 else yaw or 0
            yaw = to if yaw is None else turn(yaw, to, share)
            a = f.path.segments[f.segment]
            slope = math.degrees(math.atan2(a.b[1] - a.a[1], math.hypot(a.b[0] - a.a[0], a.b[2] - a.a[2])))
            out.append([*new, yaw, -slope])
            old = new
    n, smooth = len(out), []
    for i in range(n):                      # the ground's slope, evened out over the vehicle's length
        smooth.append(pose(*out[i][:4], sum(out[(i + k) % n][4] for k in range(-8, 9)) / 17))
    return tuple(smooth), at


def loop(step, state, longest=40000):
    """Runs step() until state() was seen before -> (poses, length of the way in)."""
    seen, out = {state(): 0}, []
    while len(out) < longest:
        out.append(step())
        k = state()
        if k in seen:
            return out[seen[k]:]
        seen[k] = len(out)
    return out


def thwomp(path, entry, slow, size):
    """UpdateDossun: patrols, shivers, drops, waits below, goes back up; what comes next is named by each point."""
    f = Follower(path, 0.75 if slow else 3.0, entry)
    high = size * 45
    first = {0: 0, 1: 2, 2: 5}
    v = dict(state=first.get(f.origin.kind, 0), timer=f.origin.wait, angle=0, fall=0.0, base=f.line[1] + high, pos=add(f.line, (0, high, 0)))

    def step():
        s = v['state']
        if s in (0, 5):
            v['timer'] -= 1
            if v['timer'] < 0:
                v['state'] += 1
                f.speed = (0.75 if slow else 3.0) if s == 0 else size * 2
            return pose(*v['pos'])
        if s == 2:
            v['timer'] -= 1
            if v['timer'] < 0 and v['angle'] < 0x1555:
                v['state'], v['fall'] = 3, -size * 15
            else:
                v['angle'] = (v['angle'] + 0x1555) & 0xFFFF
                v['pos'] = v['pos'][0], v['base'] + size * 3 * math.sin(v['angle'] * math.tau / 65536), v['pos'][2]
            return pose(*v['pos'])
        if s == 3:
            v['fall'] += size
            v['pos'] = v['pos'][0], v['pos'][1] - v['fall'], v['pos'][2]
            if v['pos'][1] < v['base']:
                v['state'] = 4
            return pose(*v['pos'])
        if s == 4 and v['fall'] < 20:
            v['fall'] += 1
            f.speed = v['fall']
        if f.advance():
            v['state'] = first.get(f.origin.kind, 0)
            if v['state'] == 2:
                v['base'], v['angle'] = v['pos'][1], 0
            v['timer'] = f.origin.wait
            if v['timer']:
                f.t = 0.0 if f.forward else 1.0
        v['pos'] = add(f.line, (0, high, 0))
        return pose(*v['pos'])
    return loop(step, lambda: (v['state'], v['timer'], v['angle'], f.segment, f.forward, round(f.t, 5), round(v['fall'], 3)))


def goomba(path, percent, entry, frames):
    """UpdateKuribo: 40 steps a stride, on the move in the second half of each foot's 20."""
    f, k = Follower(path, percent / 200, entry), [0]
    y = path.points[entry].pos[1]

    def step():
        k[0] = (k[0] + 1) % 40
        if k[0] % 20 >= 10:
            f.advance()
        x, ground, z = f.curve
        return pose(x, ground, z, wide=1 if k[0] < 20 else -1, texture=texture(frames, k[0] % 20))
    out = loop(step, lambda: (k[0], f.segment, f.forward, round(f.t, 4)), 6000)
    return out if len(out) < 6000 else closed(out)


def texture(frames, at):
    """Which key of an nsbtp shows at a frame."""
    return max((i for i, f in enumerate(frames) if f <= at), default=0)


def closed(out, least=1200):
    """Cuts a motion that never quite repeats where it comes closest to its start."""
    end = min(range(least, len(out)), key=lambda i: math.dist(out[i][:3], out[0][:3]) + 100 * (i % 40 != 0) + 9 * (out[i][8] != out[0][8]))
    return out[:end]


def rock(path, row, size):
    """UpdateRock: rolls down the path's ground plan, bounces, grows; again after a rest. -> (poses, first wait)"""
    rest, share, bounce, grow, limit, first = row[:6]
    f = WithSpeeds(path, 3.0, share)
    side = []
    for a, b in zip(path.points, path.points[1:] + path.points[:1]):
        d, _ = unit((b.pos[2] - a.pos[2], 0, a.pos[0] - b.pos[0]))
        side.append(d)
    out, scale, limit, grow = [None] * rest, size, limit / 1000 + 1, grow / 60000
    base = f.curve
    y, up, left, ox, oz, vx, vz, spin = path.points[0].pos[1], 8.0, True, 0.0, 0.0, 0.0, 0.0, 0.0
    while len(out) < 6000:
        old = base
        f.advance()
        if not f.forward:
            break
        base = f.curve_line
        dx, dz = base[0] - old[0] + vx, base[2] - old[2] + vz
        ox, oz = ox + vx, oz + vz
        x, z = base[0] + ox, base[2] + oz
        ox, oz = ox * 63 / 64, oz * 63 / 64
        radius = 30 * scale
        if base[1] > y - radius:
            y = base[1] + radius
            if up < 0:
                if up >= -2:
                    up = 0.0
                else:
                    up, left = -up * bounce / 100, not left
                    vx = vz = 0.0
                    if up > 4:
                        up = 4.0
                        d = side[f.segment]
                        vx, vz = (d[0] * 2, d[2] / 2) if left else (-d[0] / 2, -d[2] / 2)
        up -= GRAVITY
        y += up
        if grow and scale < limit:
            scale += grow
        spin += math.degrees(math.hypot(dx, dz) / radius)
        out.append(pose(x, y, z, heading(dx, dz), spin, 0, scale, scale))
        if y < 0:
            break
    return out, first


def mole(start, rest):
    """UpdateChoropu: peeps out, goes down, jumps up. -> (poses, first wait)"""
    out, y = [], -18.0
    while y <= -18 + 0x11199 / FX:
        out.append(pose(y=y)); y += 1
    out += [pose(y=-18 + 0x11199 / FX)] * 20
    while y >= -18:
        out.append(pose(y=y)); y -= 1
    y, up = -18.0, 4.5
    while y >= -24:
        out.append(pose(y=y, texture=1))
        up -= 0x266 / FX
        y += up
    return out + [None] * rest, start


def cheep(seed, size):
    """UpdatePukupukuState0: jumps out of the water about its place."""
    r = random.Random(seed)
    lift = 10 * size
    x = y = z = up = vx = vz = 0.0
    big, out = 4, []
    away = lambda c: -0.8 if c > 20 else 0.8 if c < -20 else r.uniform(-0.8, 0.8)
    while len(out) < 4000:
        up -= 0x385 / FX
        x, y, z = x + vx, y + up, z + vz
        if y < 0:
            y, big = 0.0, big - 1
            if big:
                up = 2 + r.uniform(0, 0.5)
            else:
                up, big = 0x3199 / FX, r.randrange(3) + 4
            vx, vz = away(x), away(z)
            if len(out) > 1500 and math.hypot(x, z) < 3:
                break
        out.append(pose(x, y + lift, z))
    return out


def bubble(rest):
    """UpdateMkdEfBubbleState0/1: a lava bubble leaps, turning over at the top."""
    out, y, up = [], -16.0, 0x4B33 / FX
    while y >= -16:
        roll = 0 if up >= 1.2 else 180 if up <= -1.2 else (1.2 - up) / 2.4 * 180
        up = max(up - 0.1, -3.0)
        y += up
        out.append(pose(y=y, roll=roll))
    return out + [None] * rest


def burner(on, off):
    """UpdateMkdEfBurner -> flame sizes: grows, burns, shrinks, rests."""
    if not on and not off:
        return [pose()]
    grow = [min((k + 1) * 0x7B / FX, 1) for k in range(34)]
    shrink = [max(1 - k * 0x29 / FX, 0) for k in range(1, 101)]
    return [pose(y=0, wide=w, high=w) if w > 0.02 else None for w in grow + [1] * on + shrink + [0] * off]


def crab(path, seed):
    """UpdateCrab: sideways along its path, a rest at every point."""
    f, r = Follower(path, 0.5), random.Random(seed)
    out, k = [], 0
    for _ in range(4 if len(path.points) < 8 else 2):
        for _ in range(path.count * (1 if path.wraps else 2)):
            out += [pose(*f.line)] * (r.randrange(60) + 30)
            while not f.advance():
                k += 1
                out.append(pose(*f.line, texture=k // 8 % 2))
    return out


def chomp(path, percent, size):
    """UpdateWanwan, state 5: hops along its path without a chain."""
    f = WithSpeeds(path, 3.0, percent)
    ground, old, y, up, yaw, tip = path.points[0].pos[1] - 7 + 30 * size, f.curve, 0.0, 0.0, None, 0.0
    out = []
    for lap in range(2):
        out = []
        while True:
            crossed = f.advance()
            if crossed and not f.segment and out:
                break
            new = f.curve
            dx, dz = new[0] - old[0], new[2] - old[2]
            old = new
            if math.hypot(dx, dz) > 1e-3:
                yaw = heading(dx, dz) if yaw is None else turn(yaw, heading(dx, dz), 0x700 / FX)
            up -= GRAVITY
            y += up
            if y < 0:
                y, up = 0.0, 2.75
            tip += (-up / 2 * FX - tip) / 16
            out.append(pose(new[0], ground + y, new[2], yaw or 0, (0x555 + tip) * 360 / 65536))
    return out


def tethered(reach, size, seed=196):
    """UpdateWanwan, state 0: roams about its stake (it also lunges at karts in MKDS, which it does not here)."""
    r, reach = random.Random(seed), reach * 0.75
    spots = []
    while len(spots) < 14:
        a, d = r.uniform(0, math.tau), 45 + r.uniform(0, max(reach - 45, 0))
        p = (d * math.sin(a), 0.0, d * math.cos(a))
        if not spots or math.dist(p, spots[-1]) > 90 and (len(spots) < 13 or math.dist(p, spots[0]) > 90):
            spots.append(p)
    return chomp(Path([Point(p, 0, 0, 0, 0, 0) for p in spots], 1), 50, size)


def bullet(path):
    """UpdateNsKiller1/2 -> (cannon poses, bullet poses): the cannon goes from point to point and fires a bullet at each."""
    f, cannon, shots = Follower(path, 2.0), [], []
    first = None
    for _ in range(400):
        cannon += [pose(*f.line)] * 76
        while not f.advance():
            cannon.append(pose(*f.line))
        cannon += [pose(*f.origin.pos)] * 46
        shots.append((len(cannon), f.origin.pos))
        key = f.segment, f.forward
        if first is None:
            first = key, len(cannon), len(shots)
        elif key == first[0]:
            break
    begin = first[1]
    return cannon[begin:], [(t - begin, p) for t, p in shots[first[2]:]]


def ball(path, row, bumps, seed):
    """UpdateIronBall: a pinball; its points name speeds, falls, bumper and flipper hits and where to go on.
    -> (poses, first wait)"""
    percent, first, rest, hidden = row[:4]
    if not percent:
        return [pose()], 0
    fast, slow, r = percent * 10 / 100, percent * 5 / 100, random.Random(seed)
    f = Follower(path, fast)
    out, speed, high, up, y0 = [], fast, 0.0, 0.0, 0.0
    at = path.points[0].pos
    while len(out) < 9000:
        f.speed = speed
        if f.advance():
            p = f.origin
            if not f.forward:
                if p.kind < 0:
                    break
                f.setup(p.kind); p = f.origin
            elif p.kind >= 0 and r.randrange(5):
                f.setup(p.kind); p = f.origin
            v = p.wait
            if v in (0, 1): speed = fast
            elif v in (2, 3): speed = slow
            elif v in (10, 11):
                high, speed, up = at[1], (8.0 if v == 10 else 5.0), (10.0 if v == 10 else -3.0)
                f.setup((path.points.index(p) + 1) % len(path.points))
                high -= f.line[1] + 1
            elif 100 <= v < 200:
                speed = 15.0
                bumps.append((len(out), v - 100))
            elif 200 <= v < 300 and v != f.target.wait:
                speed = 30.0
        if high > 0 or up:
            up -= 1
            high += up
            if high <= 0:
                up = up * -0.5
                if up < 1:
                    up = 0.0
                high = up
        v = f.origin.wait
        if v >= 100:
            speed = max(speed - 0.1, 10.0)
        at = add(f.curve if v in (0, 2) else f.line, (0, 1, 0))
        out.append(pose(at[0], at[1] + high, at[2], roll=5 * (len(out) % 2)))
    return out + [None] * max(rest + hidden, 60), first


def firebar(spokes, radius, percent, rows, turned):
    """UpdateFireball2 -> [(poses, first wait)] of the bar's fireballs, relative to its hub; turned = the hub's axes."""
    period = round(65536 / abs(percent * 0x16C / 100))
    out = []
    ring = lambda n: [pose(*add(mul(turned[0], n * math.cos(a)), mul(turned[1], n * math.sin(a))), roll=k * 7.17 % 360)
                      for k in range(period) for a in [-math.tau * k / period]]
    rows += 1
    for i in range(rows):
        n = radius - i * radius / rows
        poses = ring(n)
        out += [(poses, period - round(period * j / spokes)) for j in range(spokes)]
    if rows > 1:
        out.append(([pose()], 0))
    return out


def pokey(path, percent, piece):
    """UpdateSanbo: sways as it goes, each part 20 steps after the one below. piece 0-3, sideways in the card's plane."""
    f, wait, k = Follower(path, percent / 100), 0, 0
    out = []
    goal = path.count * (1 if path.wraps else 2)
    while goal:
        if wait <= 0:
            if f.advance():
                goal -= 1
                wait = f.origin.wait
        else:
            wait -= 1
        out.append(f.curve if path.wraps else f.line)
    beat = 65536 / 0x2D8                    # 90 steps a sway: fit whole ones into the round
    beat = len(out) / max(1, round(len(out) / beat))
    poses = []
    for k, (x, y, z) in enumerate(out):
        roll, sx, sy = 0.0, 0.0, 10.0
        for i in range(piece + 1):
            if i:
                a = math.radians(roll)
                sx, sy = sx - 20 * math.sin(a), sy + 20 * math.cos(a)
            roll += 10 * math.sin(math.tau * (k - 20 * i) / beat)
        poses.append((pose(x, y + sy, z, roll=roll), sx))
    return poses


def walker(path, percent):
    """UpdateMoveTree: a tree that walks from point to point and waits there."""
    f, out = Follower(path, percent / 100), []
    for _ in range(path.count * (1 if path.wraps else 2)):
        out += [pose(*f.line)] * (f.origin.wait + 1)
        while not f.advance():
            out.append(pose(*f.line))
    return out


def airship(path, percent):
    """UpdateAirship: round its path, rising and falling gently."""
    f, old, out = Follower(path, percent * 5 / 100), path.segments[-1].curve(0.999), []
    while True:
        crossed = f.advance()
        if crossed and not f.segment and out:
            break
        new = f.curve
        out.append((new, heading(new[0] - old[0], new[2] - old[2])))
        old = new
    waves = max(1, round(len(out) / 360))
    return [pose(*add(p, (0, 40 - 40 * math.cos(math.tau * waves * k / len(out)), 0)), yaw) for k, (p, yaw) in enumerate(out)]


def manhole(rest, seed):
    """UpdateCoverPooHole -> (mole poses, cover poses): peeps out twice under the lid, the second time all the way."""
    r = random.Random(seed)
    lid, out = 2.0, []
    show = lambda t: out.append((lid, t))
    for _ in range(4):
        for _ in range(max(rest + r.randrange(60) - 30, 1)): show(None)
        while lid < 7.5: lid += 0.25; show(0)
        for _ in range(30 + r.randrange(30)): show(0)
        while lid > 2: lid -= 0.25; show(0)
        for _ in range(15 + r.randrange(15)): show(None)
        while lid < 0x124CD / FX: lid += 0.75; show(1)
        for _ in range(90 + r.randrange(90)): show(1)
        while lid > 2: lid -= 0.75; show(1)
        lid = 2.0
    return [None if t is None else pose(y=h - 15, texture=t) for h, t in out], [pose(y=h) for h, _ in out]


def throw(balls, n, start, flight, rest=60):
    """Adds a flight to the balls of a loop of n steps: one that is long gone flies again."""
    for whole in balls:
        if len(flight) + 2 * rest < n and all(whole[(start + k) % n] is None for k in range(-rest, len(flight) + rest)):
            break
    else:
        balls.append(whole := [None] * n)
    for k, p in enumerate(flight):
        whole[(start + k) % n] = p


def piranha(home, facing, lanes, seed):
    """UpdatePakkun and its fireballs (func_0209905c): bobs, turns to one of its paths, lifts its head, swells, spits a ball that hops
    along the path. -> (poses of the mouth, its animation's frames, poses of the head's ball and of the body, [poses of balls])"""
    r, step = random.Random(seed), 360 / 65536
    aim = [round(((heading(*(sub(p.segments[0].b, p.segments[0].a)[k] for k in (0, 2))) - facing + 180) % 360 - 180) / step) for p in lanes]
    lane, state, timer, yaw, pitch, bob, up, bobs, size, grow, frame = 0, 0, 0, aim[0], 0, 0x1000, -0x52, True, 0x1000, 0, 0
    out, shots, spat, began, spit = [], [], set(), None, False
    while True:
        if state == 0:                  # every loop starts and ends here
            if began is None and shots:
                began, shots, out, spat, first = 0, [], [], set(), (lane, yaw)
            elif began is not None and spit and len(spat) == len(lanes) and (lane, yaw) == first:
                break
            spit = False
            lane, state = (lane + r.randrange(max(len(lanes) - 1, 1)) + 1) % len(lanes), 1
        if state == 1:
            yaw += max(-0x6D, min(0x6D, aim[lane] - yaw))
            if yaw == aim[lane]:
                state = 2 if r.random() < 0.5 else 0
        elif state == 2:
            if abs(up) <= 4:
                timer, state = 0x1E, 3
        elif state == 3:
            timer -= 1
            if timer >= 0:
                pitch += 0xA4
            elif bob >= 0xFFC:
                bob, bobs, grow, state = 0x1000, False, 0x7B, 4
        elif state == 4:
            size, grow = size + grow, grow - 8
            if grow <= 0 and size <= 0x119A:
                state = 5
        elif state == 5:
            size, grow = size + grow, grow - 8
            if size <= 0x1000:
                size, bobs = 0x1000, True
            frame = (frame + 1) % 30
            if frame == 10:
                shots.append((len(out), lane))
                spat.add(lane)
            elif not frame:
                timer, state = 0x1E, 6
        else:
            timer -= 1
            if timer >= 0:
                pitch -= 0xA4
            else:
                state, spit = 0, True
        if bobs:
            bob, up = bob + up, up + 4
            if bob >= 0x1000:
                up = -0x52
        out.append((yaw * step, pitch * step, bob / FX, size / FX, frame))
        if len(out) > 20000:
            raise ValueError('a Piranha Plant that never ends')
    n, balls = len(out), []
    for start, i in shots:
        path = lanes[i]
        f, high, fall, flight = Follower(path, 7.5), home[1] - path.points[0].pos[1] + 70, -5.0, []
        while len(flight) < n - 1:
            high, fall = high + fall, fall - 1
            if high <= 0:
                high, fall = 0.0, 5.5
            if f.advance() and not f.forward:
                break
            size = 0.98 + 0.26 * math.sin(math.pi * (len(flight) % 20) / 20)
            flight.append(pose(*add(f.line, (0, high + 15, 0)), roll=-22.5 * len(flight) % 360, wide=size, high=size))
        throw(balls, n, start, flight)
    high = [(bob + size - 1) * 47 + size * 23 for _, _, bob, size, _ in out]
    return [pose(y=h, yaw=y, pitch=p, wide=s, high=s) for h, (y, p, _, s, _) in zip(high, out)], [f for *_, f in out], \
        [pose(y=h, wide=s, high=s) for h, (_, _, _, s, _) in zip(high, out)], \
        [pose(wide=3 - bob - s, high=bob + s - 1) for _, _, bob, s, _ in out], balls


def turner(speed, run, ramp, rest, back):
    """Gears, rolling log, rotating room, clock hands (func_020e4474 ...): speeds up, runs, slows down, rests, then the other way
    round. run 0: turns for ever. -> yaw per step."""
    w = int(speed * 0x80 / 100) * (-1 if back else 1)
    if not run:
        rounds = min(range(1, 9), key=lambda k: abs(k * 65536 / w - round(k * 65536 / w)))
        n = abs(round(rounds * 65536 / w))
        return [math.copysign(360 * rounds * k / n, w) for k in range(n)]
    out, a, gain = [], 0, 0x1000 // ramp if ramp else 0
    for way in (w, -w):
        for k in range(ramp + 1):
            a += gain * (k + 1) * way / FX
            out.append(a)
        for k in range(run + 1):
            a += way
            out.append(a)
        for k in range(ramp + 1):
            a += (FX - gain * (k + 1)) * way / FX
            out.append(a)
        out += [a] * (rest + 1)
    # The two ways differ by a step's worth: spread it, so that the loop closes.
    return [(v - out[-1] * (k + 1) / len(out)) * 360 / 65536 for k, v in enumerate(out)]


def block(path, percent):
    """UpdateKoopaBlock: along its path and back, a rest at each point."""
    f, out = Follower(path, percent / 100), []
    for _ in range(path.count * (1 if path.wraps else 2)):
        while not f.advance():
            out.append(pose(*f.line))
        out += [pose(*f.line)] * (f.origin.wait + 1)
    return out


def drawbridge(top, steps, rest_up, rest_down):
    """UpdateBridge -> angle per step, degrees up."""
    half, w = top / 2, 0x10000 // steps // 2
    out, a = [], 0
    while a < 0x10000:
        out.append(half + half * math.sin(a * math.tau / 65536))
        a += w
        if 0x4000 <= a < 0x4000 + w:
            out += [2 * half] * rest_up
        elif 0xC000 <= a < 0xC000 + w:
            out += [0.0] * rest_down
    return out


def pendulum(speed, swing):
    """UpdatePendulum -> roll per step."""
    n = round(65536 / (0x640000 // speed // 0xF0))
    return [swing * 0x1111 / 100 * 360 / 65536 * math.sin(math.tau * k / n) for k in range(n)]


def flipper(seed, rounds=12):
    """UpdateFlipper without karts: waits, 29 steps up, 29 down -> [(share of the swing, swinging)]."""
    r, out = random.Random(seed), [(0, False)] * 30
    for _ in range(rounds):
        out += [(k, True) for k in range(1, 30)] + [(k, k >= 15) for k in range(28, 0, -1)]
        out += [(0, False)] * (20 * r.randrange(12) + 1)
    return out


def drums(fast, run, ramp, rest, slow, seed, rounds=6):
    """UpdateDram*: three drums start together at speeds that change places, slow down, creep to a face (a tenth) -> pitch of each."""
    r, out = random.Random(seed), ([], [], [])
    speeds = [fast * 0x80 // 100, (fast * 0x80 // 100 + slow * 0x80 // 100) // 2, slow * 0x80 // 100]
    angle = [0, 0, 0]
    for turn_ in range(rounds):
        order = r.choice(((0, 1, 2), (2, 0, 1), (1, 2, 0), (0, 2, 1), (1, 0, 2), (2, 1, 0)))
        spins = []
        for i in range(3):
            v, a, spin = speeds[order[i]], angle[i], [angle[i]] * (rest + 1)
            for k in range(ramp + 1):
                a += v * (k + 1) / ramp
                spin.append(a)
            for _ in range(run + 1):
                a += v
                spin.append(a)
            for k in range(ramp + 1):
                a += max(v * (1 - (k + 1) / ramp), 0x96)
                spin.append(a)
            face = 0x10000 if turn_ == rounds - 1 else 0x1999
            stop = math.ceil(a / face) * face
            while a < stop:
                a = min(a + 0x96, stop)
                spin.append(a)
            angle[i] = stop
            spins.append(spin)
        longest = max(map(len, spins))
        for i in range(3):
            out[i].extend(spins[i] + [spins[i][-1]] * (longest - len(spins[i])))
    return [[a * 360 / 65536 for a in one] for one in out]


FLAPS = 0, 3, 5, 7, 9, 11       # basabasa.nsbtp, 13 frames


def bats(shots, seed, whole, lanes, ahead, spread, slow, up, lean, delay, coast, dive):
    """StartBasabasa / UpdateBasabasa: a swarm from a point; the camera sees each as a picture that rocks and flaps.
    shots: steps at which one leaves; ahead, spread: heading and its scatter (65536 a turn); slow: least speed of 0..1 more; up: least
    rise of 0..0.25 more; lean: how far from the point (x, y, z); delay, coast: steps of the dive and of the level flight; dive:
    height at which it is gone. -> [poses of each lane], the first pose of all hidden."""
    r, out, busy = random.Random(seed), [[None] * whole for _ in range(lanes)], [1] * lanes
    for t in shots:
        a = (ahead + r.uniform(-spread, spread)) * math.tau / 65536
        v = slow + r.random()
        x, y, z = (r.uniform(-k, k) for k in lean)
        vx, vy, vz = v * math.sin(a), up + r.uniform(0, 0.25), v * math.cos(a)
        fx, fz = math.sin(ahead * math.tau / 65536) * 0.1, math.cos(ahead * math.tau / 65536) * 0.1
        t += r.randrange(30)
        lane = next((i for i in range(lanes) if busy[i] <= t), None)
        if lane is None:                # MKDS has only so many as well
            continue
        state, left, rock, gain, left_side = 0, delay + r.randrange(max(delay // 16, 1)), r.uniform(0, 0x1FE0), 0, r.random() < 0.5
        k = 0
        while t + k < whole and (state < 3 or y < dive):
            rock, gain = rock + gain, gain + 0x3C
            if rock >= 0x1FE0:
                rock, gain, left_side = 0x1FE0, 0x3C - gain, not left_side
            if rock <= 0:
                rock, gain = 0, 0x3C
            if state == 0:
                vx, vy, vz, left = vx + fx, vy - 0.1, vz + fz, left - 1
                if left < 0:
                    state = 1
            elif state == 1:
                vx, vy, vz = vx + fx, vy + 0.1, vz + fz
                if vy > 0:
                    vy, state, left = 0.0, 2, coast + r.randrange(max(coast // 16, 1))
            elif state == 2:
                left -= 1
                if left < 0:
                    state = 3
            else:
                vx, vy, vz = vx - fx / 2, vy + 1, vz - fz / 2
            x, y, z = x + vx, y + vy, z + vz
            tilt = (0x1FE0 - rock) * 360 / 65536
            out[lane][t + k] = pose(x, y, z, roll=-tilt if left_side else tilt, texture=texture(FLAPS, k % 13))
            k += 1
        busy[lane] = t + k + 8
    return [p for p in out if any(p)]


def leap(rest=0x708):
    """UpdateBakubaku: the fish jumps out of the water along its z axis -> (y, z, pitch) poses, hidden below the water."""
    y, z, up, out = -50.0, 0.0, 12.0, [None]
    while y > -50 or up > 0:
        up -= 0.25
        y, z = y + up, z + 12
        out.append(pose(y=y, z=z, pitch=math.degrees(math.atan2(-up, 12))) if y > 0 else None)
    return out + [None] * rest


def haunts(seed, levels, lives=5):
    """StartTeresa / UpdateTeresa in the player's view: fades in, floats about, fades out -> poses relative to the player (z: where
    the camera looked when it appeared; y: over the object); texture = share of its opacity, of levels."""
    r, out = random.Random(seed), []
    for _ in range(lives):
        out += [None] * (5 + r.randrange(0x4B))
        middle, swing, speed = r.uniform(-60, 60), 22.5 * r.uniform(1, 2), 0x60 + r.randrange(0x30)
        away, high, bob, beat = r.uniform(60, 120), r.uniform(25, 50), r.uniform(10, 20), 0x100 + r.randrange(0x80)
        d, a = r.uniform(0, 10), r.uniform(0, math.tau)
        ox, oz, angle = d * math.sin(a), d * math.cos(a), r.randrange(65536)
        top, step, alpha, life, k = r.uniform(14, 26), r.uniform(0.25, 0.375), 0.0, 300 + r.randrange(0x96), 0
        while life > 0 or alpha > 0:
            if life > 0:
                alpha += step
                if alpha >= top or alpha <= 2 and step < 0:
                    alpha, step = max(min(alpha, top), 2), -step
                k += 1
            else:
                alpha -= 1
            life -= 1
            side = math.radians(middle + swing * math.sin((angle + speed * k) * math.tau / 65536))
            y = high + bob / 2 * (1 - math.cos(beat * k * math.tau / 65536))
            out.append(pose(ox + away * math.sin(side), y, oz + away * math.cos(side), texture=min(int(max(alpha, 0) / 26 * levels), levels - 1)))
    return out


def sun(path, seed, floor):
    """UpdateSun and UpdateSunFireball: from place to place; at some it waits for a racer (the port does), swings round and drops
    two fireballs that hop about for a while. floor(x, y, z) -> height of the ground below. -> (poses of a round, [the steps at which
    it waits], [(step, 0 or 1: every other round, poses) of each fireball])"""
    f, r, out, shots, stops = Follower(path, 60.0), random.Random(seed), [], [], []

    def stay(n, circle=None):
        for k in range(n):
            out.append(pose(*f.line) if circle is None else circle(k))
    while True:
        while not f.advance():
            stay(1)
        stay(1)
        if f.origin.wait:
            stops.append(len(out) - 1)
            at, grow, turn_ = f.line, 0, 0

            def circle(k):
                nonlocal grow, turn_
                turn_, grow = turn_ + 0xE39, min(grow + 0x222, 0x10000)
                t = 20 - 20 * math.cos(grow * math.tau / 65536)
                return pose(at[0], at[1] + t * math.sin(turn_ * math.tau / 65536), at[2], yaw=t * math.cos(turn_ * math.tau / 65536))
            for turn_about in range(2):
                aim = r.uniform(0, math.tau)
                shots += [(stops[-1] + 6, turn_about, at, aim), (stops[-1] + 37, turn_about, at, aim + math.pi)]
            stay(37 + 60 + 30, circle)
        if not f.segment and len(out) > 1:
            break
    balls = []
    for t, turn_about, at, aim in shots:
        x, y, z = at[0], at[1] - 30, at[2]
        start, vx, vy, vz, rest, left, flight = (x, z), 2 * math.sin(aim), 0.0, 2 * math.cos(aim), 0, 450, []
        while left > 0:
            if rest > 0:
                rest -= 1
            else:
                left -= 1
                vy = max(vy - 0.1, -8.0)
                x, y, z = x + vx, y + vy, z + vz
                ground = floor(x, y + 40, z) if left > 120 and vy < 0 else None
                if ground is not None and y < ground + 10:
                    y, vy, rest = ground + 10, 2.75, 60
                    if math.dist((x, z), start) < 100:
                        a = r.uniform(0, math.tau)
                        vx, vz = 1.5 * math.sin(a), 1.5 * math.cos(a)
                    else:
                        vx, vz = -vx, -vz
            size = 1 + 0.15 * math.sin(math.pi * (len(flight) % 50) / 50)       # effect 0x35
            flight.append(pose(x, y, z, roll=-7.2 * len(flight) % 360, wide=size, high=size))
        balls.append((t, turn_about, flight))
    return out, stops, balls
