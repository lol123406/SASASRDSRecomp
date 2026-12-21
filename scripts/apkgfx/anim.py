"""Sumo SuAnimation decoder for Forest trees (reference for runtime/src/forest.c; format notes in
docs/APK_FOREST_FORMAT.md "Animation"). Decoded from libssasrsa.so (ELF addresses; Ghidra shows +0x10000).

Tree +0x4C anim count, +0x50 list of {u32 anim offset (forest-relative), u32 ptr, u32 name hash}.
The track trees play the anim with hash 0xF7050A5B ("default"), looping, 1 frame per 60 Hz logic tick
(VisManager::CreateInstances / SuInstanceAnimator::Update: time += ticks * speed, time -= numFrames).

Anim header (the file memory is the object; word 0 = type before the ctor writes the vtable):
  +0 type (1 = SuCubicAnimation16, 4 = SuCubicAnimation16Reduced2; tracks use only these two)
  +4 numFrames   +8 nbones (= tree branch count)   +0xC ntex (animated texture transforms)
  +0x14 coefficient block offset (forest-relative, like every Forest pointer)
Flags: one nibble per bone, bit 0 translation, 1 rotation, 2 scale, 3 a stream without coefficients;
then one nibble per texture transform (bit 0 offset uv, 1 angle, 2 scale uv). Flag words: Cubic16 after
a per-bone table {u32 stream offset, u32 coefficient index (16-byte units)} at +0x18; Reduced2 directly
at +0x18. HandleGetPose reads both types sequentially: every bone's streams (T R S V) and coefficients
(T R S) in order, then every texture transform's (T R S); the Cubic16 table agrees with that walk.
Streams start after the flag area, (P + (ntex + nbones) * 4 + 31) / 32 words long (P = tree +0x54).
A stream: u16 loop length (frames), u16 key count n, u16 key frames[n] (segment end frames).
frame f (int) = int(time) mod loop; segment i = find_seg (first key > f when they ascend), prev = key[i-1] or 0;
u = (f - prev + frac(time)) / (key[i] - prev).
Cubic16: segment = per component 4 floats a b c d, v = a u^3 + b u^2 + c u + d (T, S: 48 B, R: 64 B).
  Coefficients of one bone: T (n_T segs), then R, then S, from coef + 16 * index.
Reduced2: no table, bones packed in order; per channel n segments of [d, c, b] then one end point:
  v = d + c u + b u^2 + (next d - d - c - b) u^3 (T/S: 3 floats each, n*36+12 B; R: 4, (3n+1)*16 B).
Rotations are quaternions (x y z w), normalised after evaluation.
Texture transforms (SuTextureTransform, 20 bytes: u, v, angle, su, sv; tree +0x1C count, +0x48 defaults):
channel T = 2 floats, R = 1, S = 2 (Cubic16 32/16/32 bytes per segment, Reduced2 (3n+1)*8/4/8).
SuRenderTree::CalculateTextureTransforms turns one into a column-major GL texture matrix (tex_matrix);
SuRenderMaterial::Set loads matrix [primitive +0x60 byte 0] (0xFF = identity).
"""
import struct

DEFAULT_HASH = 0xF7050A5B


class Anim:
    def __init__(self, d, ao, tree_p, base):
        """d = sif bytes, ao = absolute offset of the anim, tree_p = tree +0x54, base = forest start."""
        self.d, self.ao = d, ao
        self.type, self.nframes, self.nb, self.ntex, _, coef = struct.unpack_from('<6I', d, ao)
        self.coef = base + coef
        flag0 = ao + 0x18 + (self.nb * 8 if self.type == 1 else 0)
        nbits = tree_p + (self.ntex + self.nb) * 4
        self.stream0 = flag0 + ((nbits + 31) // 32) * 4
        self.flags = [(struct.unpack_from('<I', d, flag0 + (b >> 3) * 4)[0] >> ((b & 7) * 4)) & 15
                      for b in range(self.nb)]
        self.chan = []            # per bone: {'T'|'R'|'S': (stream offset, coef offset, components)}
        self.tex = []             # per texture transform: same, T = uv, R = angle, S = uv scale
        tflags = [(struct.unpack_from('<I', d, flag0 + (j >> 3) * 4)[0] >> ((j & 7) * 4)) & 15
                  for j in range(self.nb, self.nb + self.ntex)]
        s, c = self.stream0, self.coef
        for fl, out in ([(f, (3, 4, 3)) for f in self.flags], self.chan), \
                              ([(f, (2, 1, 2)) for f in tflags], self.tex):
            for f, cm in fl:
                ch = {}
                for k, comp, bit in (('T', cm[0], 1), ('R', cm[1], 2), ('S', cm[2], 4), ('V', 0, 8)):
                    if not f & bit or (k == 'V' and out is self.tex):
                        continue
                    n = struct.unpack_from('<H', d, s + 2)[0]
                    if comp:
                        ch[k] = (s, c, comp)
                        c += n * comp * 16 if self.type == 1 else (3 * n + 1) * comp * 4
                    s += 4 + 2 * n
                out.append(ch)
        if self.type == 1:                    # the random-access table must agree with the walk
            for b in range(self.nb):
                so, ci = struct.unpack_from('<2I', d, ao + 0x18 + 8 * b)
                first = next(iter(self.chan[b].values()), None)
                if first and (first[0] != self.stream0 + so or first[1] != self.coef + 16 * ci):
                    raise ValueError('bone %d table disagrees with the sequential layout' % b)
        elif self.type != 4:
            raise ValueError('anim type %d not supported' % self.type)

    def keys(self, s):
        loop, n = struct.unpack_from('<2H', self.d, s)
        return loop, list(struct.unpack_from('<%dH' % n, self.d, s + 4))

    def channel(self, b, k, time):
        """Value of channel k ('T', 'R', 'S') of bone b at time (frames); None = not animated."""
        return self._eval(self.chan[b], k, time, k == 'R')

    def tex_channel(self, j, k, time):
        """Value of channel k ('T' uv, 'R' [angle], 'S' uv) of texture transform j; None = not animated."""
        return self._eval(self.tex[j], k, time, False)

    def _eval(self, chans, k, time, quat):
        if k not in chans:
            return None
        s, c, comp = chans[k]
        loop, keys = self.keys(s)
        fi = int(time)
        f = fi % loop if loop else 0
        i = find_seg(keys, f)
        prev = keys[i - 1] if i else 0
        span = keys[i] - prev
        u = (f - prev + (time - fi)) / span if span else 0.0
        if self.type == 1:
            co = struct.unpack_from('<%df' % (4 * comp), self.d, c + i * comp * 16)
            v = [co[4 * j] * u ** 3 + co[4 * j + 1] * u * u + co[4 * j + 2] * u + co[4 * j + 3] for j in range(comp)]
        else:
            seg = struct.unpack_from('<%df' % (4 * comp), self.d, c + i * 3 * comp * 4)
            dd, cc, bb, nx = seg[0:comp], seg[comp:2 * comp], seg[2 * comp:3 * comp], seg[3 * comp:4 * comp]
            v = [dd[j] + cc[j] * u + bb[j] * u * u + (nx[j] - dd[j] - cc[j] - bb[j]) * u ** 3 for j in range(comp)]
        if quat:
            l = sum(x * x for x in v) ** 0.5
            v = [x / l for x in v] if l > 0 else [0.0, 0.0, 0.0, 1.0]
        return v


def find_seg(keys, f):
    """CommonFindFrameIndex<u16>: <= 4 keys scan from the start; more: guess f * n // last key, then
    scan forward or back. = the first key > f (else the last) when the keys ascend; some texture
    channels repeat their keys (Turbine Loop: 1000 1006 1000 1006 ...) and need this exact search.
    (The guess is clamped; the game would read past the keys when the loop is longer.)"""
    n, g = len(keys), 0
    if n > 4:
        g = min(max(f * n // keys[-1] if keys[-1] > 0 else 0, 0), n - 1)
        if f < keys[g]:
            return next((i for i in range(g, 0, -1) if f >= keys[i - 1]), 0)
    return next((i for i in range(g, n) if f < keys[i]), n - 1)


def tex_matrix(u, v, a, su, sv):
    """SuRenderTree::CalculateTextureTransforms: column-major 4x4 (only m0 m1 m4 m5 m12 m13 vary)."""
    import math
    c, s = math.cos(a), math.sin(a)
    m = [0.0] * 16
    m[0], m[1], m[4], m[5], m[10], m[15] = su * c, -su * s, sv * s, sv * c, 1.0, 1.0
    m[12] = 0.5 + c * (u - 0.5) - s * (v - 0.5) - sv * s
    m[13] = 0.5 - s * (u - 0.5) - c * (v - 0.5) - sv * c
    return m


def tree_tex_defaults(m, tree_off):
    """[(u, v, angle, su, sv)] default texture transforms of a tree."""
    n, p = m.u32(tree_off + 0x1C), m.u32(tree_off + 0x48)
    return [m.vec(p + 20 * j, 5) for j in range(n)]


def tree_anims(m, tree_off):
    """[(hash, Anim)] of a Forest tree (m = forest.Mem)."""
    n, lst, p = m.u32(tree_off + 0x4C), m.u32(tree_off + 0x50), m.u32(tree_off + 0x54)
    out = []
    for k in range(n):
        ao, _, h = struct.unpack_from('<3I', m.d, m.b + lst + 12 * k)
        out.append((h, Anim(m.d, m.b + ao, p, m.b)))
    return out
