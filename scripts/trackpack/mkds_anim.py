"""Mario Kart DS animated course textures (course_model*.nsbta / .nsbtp).

nsbta slides a material's texture (all of MKDS's courses: a looping translation, constant scale, no rotation), nsbtp swaps its
texture. Both advance one frame per 60 Hz step. They become entries of a table behind the display list (write_table),
which the port plays when the list is drawn (track_registry.c, anim_play)."""
import copy
import math
import struct

MAGIC = 0x4D4E4154          # 'TANM'
LONGEST = 1 << 18           # 1/16 texels; the table holds 20.12 numbers


def _sets(d):
    """The entries of a file's first animation -> (offset, frames, [(material name, entry offset)])."""
    u16, u32 = (lambda o: struct.unpack_from('<H', d, o)[0]), (lambda o: struct.unpack_from('<I', d, o)[0])
    b = u32(16)
    o = b + u32(b + 8 + u16(b + 14) + 4)
    k = o + (8 if d[o:o+4] == b'M\0AT' else 12)
    e = k + u16(k + 6)
    size, names = u16(e), u16(e + 2)
    return o, u16(o + 4), [(d[e+names+16*i:e+names+16*i+16].rstrip(b'\0').decode(), e + 4 + size * i) for i in range(d[k+1])]


def _value(d, base, info, v, frame):
    """GetTexSRTAnmVectorVal_ (0x02015AA0): a constant, or samples every 1, 2 or 4 frames; past `last` one per frame."""
    if info & 1 << 29:
        return struct.unpack('<i', struct.pack('<I', v))[0] / 4096
    at = lambda i: struct.unpack_from('<h', d, base + v + 2 * i)[0] if info & 1 << 28 else \
        struct.unpack_from('<i', d, base + v + 4 * i)[0]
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


def slides(path, model):
    """nsbta -> {material index: (frames, [(frame, s, t)])}, in 1/16 texels."""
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
        if not (ch[0] & ch[2] & ch[4] & 1 << 29) or ch[5] != 0x10000000:
            print(f'{path.parent.name}: {name}: turning or resizing texture stays still')    # some CTGP courses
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


def write_table(slides, swaps):
    """slides: [(offset of the matrix's s, t in the list, frames, keys)]; swaps: [(offsets of the texture and palette
    parameters, frames, [(frame, offsets of the parameters to copy)])] -> bytes to put behind the display list."""
    out = bytearray(struct.pack('<3I', MAGIC, len(slides), len(swaps)))
    for dst, frames, keys in slides:
        out += struct.pack('<3I', dst, frames, len(keys))
        for f, s, t in keys:
            out += struct.pack('<I2i', f, round(s * 4096), round(t * 4096))
    for (tex, pal), frames, keys in swaps:
        out += struct.pack('<4I', tex, pal, frames, len(keys))
        for f, (t, p) in keys:
            out += struct.pack('<3I', f, t, p)
    return bytes(out)
