"""Mario Kart DS animated course textures (course_model*.nsbta / .nsbtp).

nsbta slides a material's texture (all of MKDS's courses: a looping translation, constant scale, no rotation; some CTGP courses
also turn or flip one), nsbtp swaps its texture. Both advance one frame per 60 Hz step. They become entries of a table
behind the display list (write_table), which the port plays when the list is drawn (track_registry.c, anim_play)."""
import copy
import math
import struct

MAGIC = 0x4D4E4154          # 'TANM'
ENV_MAGIC = 0x564E4554      # 'TENV'
TURN_MAGIC = 0x4E525554     # 'TURN'
LONGEST = 1 << 18           # 1/16 texels; the table holds 20.12 numbers


def _sets(d):
    """The entries of a file's first animation -> (offset, frames, [(material name, entry offset)])."""
    u16, u32 = (lambda o: struct.unpack_from('<H', d, o)[0]), (lambda o: struct.unpack_from('<I', d, o)[0])
    b = u32(16)
    o = b + u32(b + 8 + u16(b + 14) + 4)
    k = o + (8 if d[o:o+4] in (b'M\0AT', b'M\0AM') else 12)
    e = k + u16(k + 6)
    size, names = u16(e), u16(e + 2)
    return o, u16(o + 4), [(d[e+names+16*i:e+names+16*i+16].rstrip(b'\0').decode(), e + 4 + size * i) for i in range(d[k+1])]


def _value(d, base, info, v, frame):
    """GetTexSRTAnmVectorVal_ (0x02015AA0): a constant, or samples every 1, 2 or 4 frames; past `last` one per frame."""
    if info & 1 << 29:
        return struct.unpack('<i', struct.pack('<I', v))[0] / 4096
    return _sample(lambda i: struct.unpack_from('<h', d, base + v + 2 * i)[0] if info & 1 << 28 else
                   struct.unpack_from('<i', d, base + v + 4 * i)[0], info, frame)


def _sample(at, info, frame):
    step, last = {0: 1, 1: 2, 2: 4}[info >> 30], info & 0xFFFF
    i, r = divmod(frame, step)
    if step > 1 and frame > last:
        return at(last // step + frame % step) / 4096
    return (at(i) if not r else (at(i) * (step - r) + at(i + 1) * r) / step) / 4096


def _keys(points):
    """[(s, t)] per frame -> [(frame, s, t)] that give the same within 1/32 texel when joined by straight lines."""
    out, a = [(0, *points[0])], 0
    while a < len(points) - 1:
        b, step = a + 1, 1
        good = lambda e: all(abs(points[a][k] + (points[e][k] - points[a][k]) * (f - a) / (e - a) - points[f][k]) <= 0.5
                             for f in range(a + 1, e) for k in (0, 1))
        while step:                                     # gallop, then close in
            if b + step < len(points) and good(b + step):
                b += step
                step *= 2
            else:
                step //= 2
        a = b
        out.append((a, *points[a]))
    return out


def _spin(d, base, ch, frames):
    """The rotation of a texture -> (angle, angle per frame, frames), in turns."""
    if ch[4] >> 29 & 1:
        s, c = struct.unpack('<2h', struct.pack('<I', ch[5]))
        return math.atan2(s, c) / math.tau, 0.0, 1
    if ch[4] >> 30:
        raise ValueError('rotation every other frame')
    a = [math.atan2(*struct.unpack_from('<2h', d, base + ch[5] + 4 * f)) / math.tau for f in range(frames)]
    steps = [(q - p + 0.5) % 1 - 0.5 for p, q in zip(a, a[1:])]
    if max(steps) - min(steps) > 0.001:
        raise ValueError('uneven rotation')
    return a[0], sum(steps) / len(steps), frames


def _turns(d, base, ch, frames, w, h):
    """A texture that turns or changes its size -> its matrix per frame: (s from s, t from s, s from t, t from t, s, t), the last
    two in 1/16 texels. Maya's, turning about the middle: 0x01FF9828; sine and cosine are read as GetTexSRTAnmSinCosVal_ does."""
    out = []
    for f in range(frames):
        if ch[4] & 1 << 29:
            sn, cs = (v / 4096 for v in struct.unpack('<2h', struct.pack('<I', ch[5])))
        else:
            sn, cs = (_sample(lambda i: struct.unpack_from('<h', d, base + ch[5] + 4 * i + k)[0], ch[4], f) for k in (0, 2))
        ss, st, ts, tt = (_value(d, base, ch[k], ch[k + 1], f) for k in (0, 2, 6, 8))
        out.append((ss * cs, -st * sn * h / w, ss * sn * w / h, st * cs,
                    8 * w * (ss - ss * sn - ss * cs) - 16 * w * ss * ts, 8 * h * (st * sn - st * cs - st + 2) + 16 * h * st * tt))
    return out


def slides(path, model):
    """nsbta -> {material index: (frames, [(frame, s, t)])}, in 1/16 texels. Turning textures: the material's `turns`."""
    if not path.exists():
        return {}
    d = path.read_bytes()
    base, frames, entries = _sets(d)
    names, out = [mt.name for mt in model.mats], {}
    for name, e in entries:
        if name not in names:
            continue
        mt = model.mats[names.index(name)]
        ch = struct.unpack_from('<10I', d, e)
        if mt.teximage >> 30 == 2:              # a picture of the surroundings: may turn (a CTGP course)
            mt.spin = _spin(d, base, ch, frames)
            continue
        if not (ch[0] & ch[2] & ch[4] & 1 << 29) or ch[5] != 0x10000000:
            mt.turns = _turns(d, base, ch, frames, mt.width, mt.height)     # some CTGP courses
            mt.tscale, mt.toff = (1.0, 1.0), 0.0            # all of it is in the matrix
            continue
        size = [_value(d, base, ch[k], ch[k+1], 0) for k in (0, 2)]
        if any(abs(a - b) > 0.01 for a, b in zip(size, mt.tscale)):     # the animation's scale replaces the material's
            mt.tscale, mt.toff = tuple(size), (1 - size[1]) * mt.height if mt.toff or mt.tscale[1] == 1 else 0.0
        # Maya matrix, 0x01FF96CC: s - S * transS * width, t + T * transT * height
        ks, kt = -size[0] * mt.width * 16, size[1] * mt.height * 16
        points = [(ks * _value(d, base, ch[6], ch[7], f), kt * _value(d, base, ch[8], ch[9], f)) for f in range(frames)]
        # far slides (a CTGP course) go back by whole, even repeats
        points = [tuple(v if abs(v) < LONGEST else math.fmod(v, n * 32) for v, n in zip(p, (mt.width, mt.height))) for p in points]
        if any(p != points[0] for p in points):
            out[names.index(name)] = frames, _keys(points)
    return out


def shifts(path, width, height):
    """nsbta of an object -> [(S scale, S shift, T shift)] per frame, shifts in 1/16 texels."""
    d = path.read_bytes()
    base, frames, entries = _sets(d)
    if not entries:
        return []
    ch = struct.unpack_from('<10I', d, entries[0][1])
    v = lambda k, f: _value(d, base, ch[k], ch[k+1], f)
    return [(v(0, f), -v(0, f) * v(6, f) * width * 16, math.fmod(v(8, f), 1) * height * 16) for f in range(frames)]


def flames(path, width=64, height=64):
    """The same of a flame, which slides up and widens at the same time, cut to its loop."""
    out = shifts(path, width, height)
    frames = len(out)
    same = lambda a, b: abs(a[0] - b[0]) < 0.01 and abs(a[1] - b[1]) < 8 and abs((a[2] - b[2] + height * 8) % (height * 16) - height * 8) < 8
    loop = next(n for n in range(2, frames + 1, 2) if frames % n == 0 and all(same(out[f], out[f % n]) for f in range(frames)))
    return out[:loop]


def fades(path):
    """nsbma -> {material: [opacity, 0 to 31, per frame]}: the fifth of a material's tracks; the colours of MKDS's stand still."""
    d = path.read_bytes()
    base, frames, entries = _sets(d)
    out = {}
    for name, e in entries:
        info = struct.unpack_from('<5I', d, e)[4]
        if info >> 29 & 1:
            out[name] = [info & 31] * frames
        elif info >> 30:
            raise ValueError(f'{path.name}: opacity every other frame')
        else:
            out[name] = list(d[base + (info & 0xFFFF):][:frames])
    return out


def swaps(path, model):
    """nsbtp -> {material index: (frames, [(frame, index of a material with that texture)])}; adds those materials."""
    if not path.exists():
        return {}
    d = path.read_bytes()
    base, frames, entries = _sets(d)
    ntex, npal, texs, pals = struct.unpack_from('<2B2H', d, base + 6)
    name = lambda o, i: d[base+o+16*i:base+o+16*i+16].rstrip(b'\0').decode()
    names, out, made = [mt.name for mt in model.mats], {}, {}
    for mat, e in entries:
        if mat not in names:
            continue
        i, keys = names.index(mat), []
        n, _, o = struct.unpack_from('<IhH', d, e)
        for k in range(n):
            frame, t, p = struct.unpack_from('<H2B', d, base + o + 4 * k)
            key = i, t, p
            if key not in made:
                mt = copy.copy(model.mats[i])
                mt.tex = name(texs, t)
                if p != 255:
                    mt.pal = name(pals, p)
                made[key] = len(model.mats)
                model.mats.append(mt)
            keys.append((frame, made[key]))
        out[i] = frames, keys
    return out


def load(stem, model):
    """Before m.materials(): reads <stem>.nsbta / .nsbtp and adds the swapped textures' materials to the model."""
    return slides(stem.with_suffix('.nsbta'), model), swaps(stem.with_suffix('.nsbtp'), model)


def attach(anims, mats):
    """After m.materials(): marks the animated materials for m.write_tnd."""
    for i, a in anims[0].items():
        mats[i]['slide'] = a
    for i, (frames, keys) in anims[1].items():
        mats[i]['swap'] = frames, [(f, mats[j]) for f, j in keys]


def write_table(slides, swaps, envs=(), turns=()):
    """slides: [(offset of the matrix's s, t in the list, frames, keys)]; swaps: [(offsets of the texture and palette
    parameters, frames, [(frame, offsets of the parameters to copy)])]; envs: [(offset of the matrix, material)];
    turns: [(offset of the matrix, [matrix per frame])] -> bytes to put behind the display list."""
    out = bytearray(struct.pack('<3I', MAGIC, len(slides), len(swaps)))
    for dst, frames, keys in slides:
        out += struct.pack('<3I', dst, frames, len(keys))
        for f, s, t in keys:
            out += struct.pack('<I2i', f, round(s * 4096), round(t * 4096))
    for (tex, pal), frames, keys in swaps:
        out += struct.pack('<4I', tex, pal, frames, len(keys))
        for f, (t, p) in keys:
            out += struct.pack('<3I', f, t, p)
    if envs:
        out += struct.pack('<2I', ENV_MAGIC, len(envs))
        for dst, mat in envs:
            angle, step, frames = mat['env']
            turn = lambda v: round(v * 2**32) & 0xFFFFFFFF
            out += struct.pack('<6I', dst, mat['w'], mat['h'], turn(angle), turn(step), frames)
    if turns:
        out += struct.pack('<2I', TURN_MAGIC, len(turns))
        for dst, frames in turns:
            out += struct.pack('<2I', dst, len(frames))
            for f in frames:
                out += struct.pack('<6i', *(round(v * 4096) for v in f))
    return bytes(out)


def joints(path, model):
    """nsbca -> [model.nodes] per frame, or None without a file. Reads what NNS_G3dAnmCalcNsBca does: per node constant or sampled
    translation, rotation (indices of packed matrices) and scale; what a node lacks comes from the model."""
    if not path.exists():
        return None
    d = path.read_bytes()
    u16, u32 = (lambda o: struct.unpack_from('<H', d, o)[0]), (lambda o: struct.unpack_from('<I', d, o)[0])
    b = u32(16)
    o = b + u32(b + 8 + u16(b + 14) + 4)
    frames, count, rot3, rot5 = u16(o + 4), u16(o + 6), o + u32(o + 12), o + u32(o + 16)
    s16 = lambda a, n: struct.unpack_from(f'<{n}h', d, a)

    def matrix(i):
        if i & 0x8000:                  # a +-1 and the 2x2 left over
            a = rot3 + 6 * (i & 0x7FFF)
            flags, (p, q) = u16(a), (v / 4096 for v in s16(a + 2, 2))
            one = flags & 15
            r0, r1 = (k for k in range(3) if k != one // 3)
            c0, c1 = (k for k in range(3) if k != one % 3)
            m = [[0.0] * 3 for _ in range(3)]
            m[one // 3][one % 3] = -1.0 if flags & 16 else 1.0
            m[r0][c0], m[r0][c1] = p, q
            m[r1][c0], m[r1][c1] = -q if flags & 32 else q, -p if flags & 64 else p
            return m
        v = s16(rot5 + 10 * i, 5)
        last = 0
        for k in (4, 0, 1, 2, 3):
            last = last << 3 | v[k] & 7
        last = (last & 0x1FFF ^ 0x1000) - 0x1000
        a, c = [(v[k] >> 3) / 4096 for k in range(3)], [(v[3] >> 3) / 4096, (v[4] >> 3) / 4096, last / 4096]
        return [a, c, [a[1]*c[2] - a[2]*c[1], a[2]*c[0] - a[0]*c[2], a[0]*c[1] - a[1]*c[0]]]

    def track(info, get):
        """Samples every 1, 2 or 4 frames; past `last` one per frame."""
        shift, last = info >> 30, info >> 16 & 0x1FFF

        def at(f):
            if not shift:
                return get(f)
            if f >= last:
                return get((last >> shift) + (f & (1 << shift) - 1))
            i, r = f >> shift, (f & (1 << shift) - 1) / (1 << shift)
            return get(i) if not r else [x + (y - x) * r for x, y in zip(get(i), get(i + 1))]
        return at

    nodes = [[] for _ in range(frames)]
    for n in range(count):
        p = o + u16(o + 20 + 2 * n)
        tag, p = u32(p), p + 4
        name, move, rows, size, flags = model.nodes[tag >> 24 if tag >> 24 < len(model.nodes) else n]
        T = [lambda f, v=v: [v] for v in move]
        R, Z = (lambda f, v=[x for r in rows for x in r]: v), [lambda f, v=v: [v] for v in size]
        if tag & 1:
            T, R, Z = [lambda f: [0.0]] * 3, lambda f: [1, 0, 0, 0, 1, 0, 0, 0, 1], [lambda f: [1.0]] * 3
        else:
            def values(first, pair):
                nonlocal p
                out = []
                for k in range(3):
                    if tag >> first + k & 1:
                        out.append(lambda f, v=struct.unpack_from('<i', d, p)[0] / 4096: [v])
                    else:
                        info, a, wide = u32(p), o + u32(p + 4), 2 if u32(p) & 1 << 29 else 4
                        out.append(track(info, lambda i, a=a, wide=wide: [int.from_bytes(d[a + i*wide*pair:a + i*wide*pair + wide], 'little', signed=True) / 4096]))
                    p += 8 if pair == 2 or not tag >> first + k & 1 else 4
                return out
            if tag & 2:
                T = [lambda f: [0.0]] * 3
            elif not tag & 4:
                T = values(3, 1)
            if tag & 0x40:
                R = lambda f: [1, 0, 0, 0, 1, 0, 0, 0, 1]
            elif not tag & 0x80:
                flat = lambda i: [x for r in matrix(i) for x in r]
                if tag & 0x100:
                    R = lambda f, v=flat(u32(p) & 0xFFFF): v
                    p += 4
                else:
                    R = track(u32(p), lambda i, a=o + u32(p + 4): flat(u16(a + 2 * i)))
                    p += 8
            if tag & 0x200:
                Z = [lambda f: [1.0]] * 3
            elif not tag & 0x400:
                Z = values(11, 2)
        for f in range(frames):
            r = R(f)
            nodes[f].append((name, tuple(t(f)[0] for t in T), [r[:3], r[3:6], r[6:]], tuple(z(f)[0] for z in Z), flags))
    return nodes
