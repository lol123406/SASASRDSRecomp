"""Sumo "Siff" UI resources (menus, HUD): decode to JSON + PNG, and rebuild.

Every DS menu screen and the race HUD is a pair of files:
  <Screen>.dat  LZ10-compressed chunk stream (INFO PTEX KFRM OBJS SCNE FONT TEXT)
  <Screen>.rel  per-chunk pointer fixup lists
Base files (<Screen>.dat) hold the layout; <Screen>_<LANG>.dat hold the strings
(and a few localized textures/fonts). Format notes: docs/SIFF_UI_FORMAT.md.

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\ui\\siff.py unpack [src ...] [--out extract\\ui]
      src = .dat/.rel base path or directory; default = every Siff file in extract\\files
  .venv\\Scripts\\python.exe -I scripts\\ui\\siff.py pack <decoded dir ...> [--out build\\ui_mod]
      writes <out>/<original NitroFS path>.dat/.rel
  .venv\\Scripts\\python.exe -I scripts\\ui\\siff.py verify [src ...]
      decode -> encode every file in memory, require byte-identical .rel and
      decompressed .dat, and check the LZ10 encoder round-trips
  .venv\\Scripts\\python.exe -I scripts\\ui\\siff.py hash <name ...>

Hash fields are shown as names when scripts/ui/siff_names.txt knows them,
otherwise as "0x%08x". When packing, either form is accepted: a name is hashed
with Sumo's lookup2 (seed 0x04C11DB7), so new objects can simply be given names.
"""
import argparse
import hashlib
import io
import json
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MARK = 0x44332211
SCREEN_W, SCREEN_H = 256.0, 192.0   # keyframe coordinates are fx12 fractions of this
M32 = 0xFFFFFFFF

# --------------------------------------------------------------------------- hash

def lookup2(k: bytes, initval: int = 0x04C11DB7) -> int:
    """Bob Jenkins lookup2, as used by Sumo for every name in these files."""
    def mix(a, b, c):
        a = (a - b - c) & M32; a ^= c >> 13
        b = (b - c - a) & M32; b ^= (a << 8) & M32
        c = (c - a - b) & M32; c ^= b >> 13
        a = (a - b - c) & M32; a ^= c >> 12
        b = (b - c - a) & M32; b ^= (a << 16) & M32
        c = (c - a - b) & M32; c ^= b >> 5
        a = (a - b - c) & M32; a ^= c >> 3
        b = (b - c - a) & M32; b ^= (a << 10) & M32
        c = (c - a - b) & M32; c ^= b >> 15
        return a, b, c
    a = b = 0x9E3779B9
    c = initval
    i, n = 0, len(k)
    while n - i >= 12:
        a = (a + int.from_bytes(k[i:i + 4], 'little')) & M32
        b = (b + int.from_bytes(k[i + 4:i + 8], 'little')) & M32
        c = (c + int.from_bytes(k[i + 8:i + 12], 'little')) & M32
        a, b, c = mix(a, b, c)
        i += 12
    c = (c + n) & M32
    t = k[i:] + b'\0' * 12
    a = (a + int.from_bytes(t[0:4], 'little')) & M32
    b = (b + int.from_bytes(t[4:8], 'little')) & M32
    c = (c + (int.from_bytes(t[8:11], 'little') << 8)) & M32
    return mix(a, b, c)[2]


NAMES = {}


def load_names(path=os.path.join(HERE, 'siff_names.txt')):
    if not os.path.exists(path):
        return
    for line in open(path, encoding='utf-8'):
        line = line.rstrip('\r\n')
        if not line or line.startswith('#'):
            continue
        NAMES.setdefault(lookup2(line.encode('utf-8')), line)


def hname(h):
    return NAMES.get(h, '0x%08x' % h)


def hparse(v):
    if isinstance(v, int):
        return v & M32
    if v.startswith('0x') and len(v) == 10:
        try:
            return int(v, 16)
        except ValueError:
            pass
    return lookup2(v.encode('utf-8'))

# --------------------------------------------------------------------------- LZ10

def lz10_decompress(d):
    if d[0] != 0x10:
        raise ValueError('not LZ10')
    n = d[1] | d[2] << 8 | d[3] << 16
    o = bytearray()
    i = 4
    while len(o) < n:
        f = d[i]; i += 1
        for bit in range(8):
            if len(o) >= n:
                break
            if f & (0x80 >> bit):
                x = d[i] << 8 | d[i + 1]; i += 2
                ln, disp = (x >> 12) + 3, (x & 0xFFF) + 1
                for _ in range(ln):
                    o.append(o[-disp])
            else:
                o.append(d[i]); i += 1
    return bytes(o)


def lz10_compress(src):
    """LZ10 with an optimal parse (shortest output for the matches found).

    VRAM-safe like Sumo's encoder: no back-reference with displacement 1. The game
    decompresses with 16-bit writes, and a disp-1 copy reads a byte not yet stored
    (seen in game: a repack with disp-1 copies broke the title screen)."""
    n = len(src)
    # longest match (len, disp) at every position, via hash chains
    head, prev = {}, [-1] * n
    mlen, mdisp = [0] * n, [0] * n
    for i in range(n):
        if i + 3 <= n:
            k = src[i:i + 3]
            cand = head.get(k, -1)
            maxl = min(18, n - i)
            tries = 0
            while cand >= 0 and i - cand <= 0x1000 and tries < 256:
                if i - cand < 2:
                    cand = prev[cand]; continue
                ln = 3
                while ln < maxl and src[cand + ln] == src[i + ln]:
                    ln += 1
                if ln > mlen[i]:
                    mlen[i], mdisp[i] = ln, i - cand
                    if ln == maxl:
                        break
                cand = prev[cand]; tries += 1
            prev[i] = head.get(k, -1)
            head[k] = i
    # cost in bits from position i to the end; literal 9, match 17
    cost = [0] * (n + 1)
    choice = [0] * n
    for i in range(n - 1, -1, -1):
        best, bl = cost[i + 1] + 9, 0
        for ln in range(3, mlen[i] + 1):
            c = cost[i + ln] + 17
            if c < best:
                best, bl = c, ln
        cost[i], choice[i] = best, bl
    out = bytearray([0x10, n & 0xFF, n >> 8 & 0xFF, n >> 16 & 0xFF])
    i = 0
    while i < n:
        flag_pos = len(out); out.append(0)
        flags = 0
        for bit in range(8):
            if i >= n:
                break
            ln = choice[i]
            if ln:
                flags |= 0x80 >> bit
                x = (ln - 3) << 12 | (mdisp[i] - 1)
                out += bytes([x >> 8, x & 0xFF])
                i += ln
            else:
                out.append(src[i]); i += 1
        out[flag_pos] = flags
    return bytes(out)


# --------------------------------------------------------------------------- container

def align(n, a):
    return (n + a - 1) // a * a


def read_chunks(data):
    """[(tag, payload)] from a decompressed .dat or a .rel."""
    out, p = [], 0
    while p + 16 <= len(data):
        tag = data[p:p + 4]
        size, used, mark = struct.unpack_from('<III', data, p + 4)
        if size == 0 or mark != MARK:
            break
        out.append((tag.decode('ascii'), data[p + 16:p + 16 + used]))
        p += size
    return out


def write_chunks(chunks, block=512):
    o = bytearray()
    for tag, pl in chunks:
        size = align(16 + len(pl), 64)
        o += tag.encode('ascii') + struct.pack('<III', size, len(pl), MARK) + pl
        o += bytes(size - 16 - len(pl))
    o += bytes(align(len(o), block) - len(o))
    return bytes(o)


def parse_rel(data):
    rel = {}
    for tag, pl in read_chunks(data):
        assert tag == 'RELO', tag
        ctag = pl[:4].decode('ascii')
        words = struct.unpack_from('<%dI' % ((len(pl) - 4) // 4), pl, 4)
        offs = []
        for k, off in zip(words[0::2], words[1::2]):
            if k == 0:
                break
            assert k == 1, 'unknown fixup kind %d' % k
            offs.append(off)
        rel[ctag] = offs
    return rel


def build_rel(chunk_relocs):
    blocks = []
    for tag, offs in chunk_relocs:
        pl = tag.encode('ascii') + b''.join(struct.pack('<II', 1, o) for o in offs) + bytes(8)
        blocks.append(('RELO', pl))
    return write_chunks(blocks)


class Writer:
    """Payload builder that records pointer fields (payload-relative offsets)."""

    def __init__(self):
        self.b = bytearray()
        self.relocs = []

    def u32(self, v):
        self.b += struct.pack('<I', v & M32)

    def ptr(self, v):
        self.relocs.append(len(self.b)); self.u32(v)

    def pad(self, a):
        self.b += bytes(align(len(self.b), a) - len(self.b))

    def put(self, at, v, reloc=False):
        struct.pack_into('<I', self.b, at, v & M32)
        if reloc:
            self.relocs.append(at)


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def s32(b, o):
    return struct.unpack_from('<i', b, o)[0]

# --------------------------------------------------------------------------- value helpers

def color_out(v):   # stored as bytes R,G,B,A
    return '#%02X%02X%02X%02X' % (v & 0xFF, v >> 8 & 0xFF, v >> 16 & 0xFF, v >> 24)


def color_in(s):
    s = s.lstrip('#')
    r, g, b = int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16)
    a = int(s[6:8], 16) if len(s) >= 8 else 255
    return r | g << 8 | b << 16 | a << 24


def fx_out(v, unit):      # fixed-point (1.0 = 0x1000) * unit -> float, exact for unchanged data
    v = v - (1 << 32) if v & 0x80000000 else v
    f = v * unit / 4096.0
    return int(f) if f == int(f) else f


def fx_in(f, unit):
    return int(round(f * 4096.0 / unit)) & M32


def deg_out(v):
    v = v - (1 << 32) if v & 0x80000000 else v
    return v / 4096.0 * 180.0 / math.pi


def deg_in(d):
    return int(round(d * math.pi / 180.0 * 4096.0)) & M32


def extra_out(d, b, off, skip, size):
    """Unknown words of a record: only non-zero ones are written, as 'uXX'."""
    for o in range(0, size, 4):
        if o not in skip and u32(b, off + o):
            d['u%02x' % o] = u32(b, off + o)


def extra_in(d, o):
    return d.get('u%02x' % o, 0)

# --------------------------------------------------------------------------- PTEX

FMT_NAMES = {1: 'a3i5', 2: 'pal4', 3: 'pal16', 4: 'pal256', 5: 'tex4x4', 6: 'a5i3', 7: 'direct'}
FMT_BPP = {1: 8, 2: 2, 3: 4, 4: 8, 6: 8, 7: 16}
FMT_COLORS = {1: 32, 2: 4, 3: 16, 4: 256, 6: 8}


def bgr555(c):
    r, g, b = c & 31, c >> 5 & 31, c >> 10 & 31
    return (r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2)


def to555(rgb):
    r, g, b = rgb[:3]
    return (r >> 3) | (g >> 3) << 5 | (b >> 3) << 10


def tex_indices(fmt, tex, w, h):
    bpp = FMT_BPP[fmt]
    if bpp == 8:
        return list(tex[:w * h])
    per = 8 // bpp; mask = (1 << bpp) - 1
    out = []
    for byte in tex[:w * h // per]:
        for k in range(per):
            out.append(byte >> (k * bpp) & mask)
    return out


def tex_decode(fmt, c0t, pal, tex, w, h):
    """-> (PIL image, is_paletted). Paletted formats give mode 'P' images."""
    from PIL import Image
    cols = [bgr555(u) for u in struct.unpack_from('<%dH' % (len(pal) // 2), pal)]
    if fmt == 7:
        px = struct.unpack_from('<%dH' % (w * h), tex)
        img = Image.new('RGBA', (w, h))
        img.putdata([bgr555(c) + ((255 if c & 0x8000 else 0),) for c in px])
        return img, False
    idx = tex_indices(fmt, tex, w, h)
    if fmt in (1, 6):
        ib, ab = (5, 3) if fmt == 1 else (3, 5)
        img = Image.new('RGBA', (w, h))
        data = []
        for v in idx:
            i, a = v & ((1 << ib) - 1), v >> ib
            a5 = (a << 2 | a >> 1) if ab == 3 else a
            rgb = cols[i] if i < len(cols) else (0, 0, 0)
            data.append(rgb + (a5 * 255 // 31,))
        img.putdata(data)
        return img, False
    img = Image.new('P', (w, h))
    img.putdata(idx)
    flat = []
    for c in cols:
        flat += c
    img.putpalette(flat or [0, 0, 0])
    if c0t:
        img.info['transparency'] = 0
    return img, True


def tex_encode(fmt, c0t, img):
    """PIL image -> (palette bytes, texel bytes). Keeps the format; quantizes if needed."""
    from PIL import Image
    w, h = img.size
    cap = FMT_COLORS[fmt]
    if img.mode == 'P' and fmt in (2, 3, 4):
        idx = list(img.getdata())
        flat = img.getpalette() or []
        n = max(idx) + 1 if idx else 1
        if n <= cap:
            cols = [tuple(flat[3 * i:3 * i + 3]) if 3 * i + 2 < len(flat) else (0, 0, 0) for i in range(n)]
            return pack_pal(cols), pack_idx(fmt, idx)
    rgba = img.convert('RGBA')
    px = list(rgba.getdata())
    transparent = fmt in (2, 3, 4) and c0t
    reserve = 1 if transparent else 0
    keep = [p for p in px if not (transparent and p[3] < 128)]
    uniq = sorted({(r & 0xF8, g & 0xF8, b & 0xF8) for r, g, b, _ in keep})
    if len(uniq) <= cap - reserve:
        cols = uniq
        lut = {c: i for i, c in enumerate(cols)}
        def find(p):
            return lut[(p[0] & 0xF8, p[1] & 0xF8, p[2] & 0xF8)]
    else:
        q = rgba.convert('RGB').quantize(colors=cap - reserve, method=Image.Quantize.MEDIANCUT)
        flat = q.getpalette()[:3 * (cap - reserve)]
        cols = [tuple(flat[i:i + 3]) for i in range(0, len(flat), 3)]
        cache = {}
        def find(p):
            k = p[:3]
            if k not in cache:
                cache[k] = min(range(len(cols)), key=lambda i: sum((a - b) ** 2 for a, b in zip(cols[i], k)))
            return cache[k]
    if transparent:
        cols = [(0, 0, 0)] + list(cols)
        idx = [0 if p[3] < 128 else find(p) + 1 for p in px]
    elif fmt in (1, 6):
        ib = 5 if fmt == 1 else 3
        amax = 7 if fmt == 1 else 31
        idx = [find(p) | (int(round(p[3] * amax / 255)) << ib) for p in px]
    else:
        idx = [find(p) for p in px]
    return pack_pal(cols), pack_idx(fmt, idx)


def pack_pal(cols):
    return b''.join(struct.pack('<H', to555(c)) for c in cols)


def pack_idx(fmt, idx):
    bpp = FMT_BPP[fmt]
    if bpp == 8:
        return bytes(idx)
    per = 8 // bpp
    out = bytearray()
    for i in range(0, len(idx), per):
        v = 0
        for k in range(per):
            v |= (idx[i + k] & ((1 << bpp) - 1)) << (k * bpp)
        out.append(v)
    return bytes(out)


def px_hash(img):
    return hashlib.sha1(img.convert('RGBA').tobytes()).hexdigest()[:16]


def ptex_decode(pl, rel, ctx):
    assert u32(pl, 0) == 0 and u32(pl, 4) == 0
    n = u32(pl, 8)
    ents = []
    for i in range(n):
        e = 12 + 0x30 * i
        f = struct.unpack_from('<12I', pl, e)
        fmt, c0t, wl, hl = pl[e + 4:e + 8]
        iw, ih = struct.unpack_from('<HH', pl, e + 8)
        ents.append(dict(hash=f[0], fmt=fmt, c0t=c0t, wl=wl, hl=hl, iw=iw, ih=ih,
                         pal=f[3], pals=f[4], tex=f[7], texs=f[8], w9=f[9],
                         rest=(f[5], f[6], f[10], f[11])))
    out = []
    for e in sorted(ents, key=lambda e: e['pal']):   # data order
        w, h = 8 << e['wl'], 8 << e['hl']
        pal = pl[e['pal']:e['pal'] + e['pals']]
        tex = pl[e['tex']:e['tex'] + e['texs']]
        name = hname(e['hash'])
        fn = safe_name(name)
        if 'textures/%s.png' % fn in ctx.files:
            fn += '_%08x' % e['hash']
        img, _ = tex_decode(e['fmt'], e['c0t'], pal, tex, w, h)
        ctx.files['textures/%s.png' % fn] = img
        ctx.files['textures/%s.dsraw' % fn] = pal + tex
        d = dict(name=name, format=FMT_NAMES[e['fmt']], color0_transparent=bool(e['c0t']),
                 size=[w, h], image_size=[e['iw'], e['ih']], png='textures/%s.png' % fn,
                 palette_bytes=e['pals'], flag=e['w9'], pixel_hash=px_hash(img))
        if any(e['rest']):
            d['rest'] = list(e['rest'])
        out.append(d)
    return {'textures': out}


def ptex_encode(d, ctx):
    from PIL import Image
    FMT = {v: k for k, v in FMT_NAMES.items()}
    ents = []
    for t in d['textures']:
        fmt = FMT[t['format']]
        c0t = 1 if t.get('color0_transparent') else 0
        img = Image.open(os.path.join(ctx.dir, t['png'])); img.load()
        raw_path = os.path.join(ctx.dir, os.path.splitext(t['png'])[0] + '.dsraw')
        w, h = img.size
        if px_hash(img) == t.get('pixel_hash') and os.path.exists(raw_path):
            raw = open(raw_path, 'rb').read()
            pals = t['palette_bytes']
            pal, tex = raw[:pals], raw[pals:]
        else:
            if fmt not in FMT_COLORS:
                raise ValueError('re-encoding %s textures is not supported' % t['format'])
            if w & (w - 1) or h & (h - 1) or not 8 <= w <= 1024 or not 8 <= h <= 1024:
                raise ValueError('%s: texture size must be a power of two in 8..1024' % t['png'])
            pal, tex = tex_encode(fmt, c0t, img)
            ctx.note('re-encoded %s (%s, %d colours)' % (t['png'], t['format'], len(pal) // 2))
        ents.append((hparse(t['name']), fmt, c0t, w, h, t.get('image_size', [w, h]), pal, tex,
                     t.get('flag', 1), t.get('rest', [0, 0, 0, 0])))
    W = Writer()
    W.u32(0); W.u32(0); W.u32(len(ents))
    index_at = len(W.b)
    W.b += bytes(0x30 * len(ents))
    W.pad(16)
    pos = {}
    for e in ents:   # data order
        pp = len(W.b); W.b += e[6]; W.pad(16)
        tp = len(W.b); W.b += e[7]; W.pad(16)
        pos[e[0]] = (pp, tp)
    if len(W.b) and ents:
        # the last texture is not padded: the chunk's used size ends at its data
        W.b = W.b[:pos[ents[-1][0]][1] + len(ents[-1][7])]
    for i, e in enumerate(sorted(ents, key=lambda e: e[0])):
        h, fmt, c0t, w, hh, isz, pal, tex, flag, rest = e
        o = index_at + 0x30 * i
        struct.pack_into('<IBBBBHH', W.b, o, h, fmt, c0t, int(math.log2(w)) - 3, int(math.log2(hh)) - 3, isz[0], isz[1])
        pp, tp = pos[h]
        W.put(o + 12, pp, True); W.put(o + 16, len(pal)); W.put(o + 20, rest[0]); W.put(o + 24, rest[1])
        W.put(o + 28, tp, True); W.put(o + 32, len(tex)); W.put(o + 36, flag)
        W.put(o + 40, rest[2]); W.put(o + 44, rest[3])
    return W

# --------------------------------------------------------------------------- OBJS

# per type: record size (without GROP child list), named fields {offset: (name, kind)}
OBJ_LAYOUT = {
    'GROP': (0x24, {0x00: ('name', 'h'), 0x10: ('layer', 'i')}),
    'GORD': (0x28, {0x00: ('name', 'h'), 0x1C: ('layer', 'i')}),
    'TXTR': (0x3C, {0x00: ('texture', 'h'), 0x04: ('palette', 'h'), 0x08: ('name', 'h'),
                    0x0C: ('pointer', 'h0'), 0x30: ('layer', 'i')}),
    'TEXT': (0x44, {0x00: ('font', 'h'), 0x04: ('string', 'h'), 0x08: ('name', 'h'),
                    0x0C: ('pointer', 'h0'), 0x10: ('scissor', 'h0'), 0x28: ('text_flags', 'i'),
                    0x38: ('layer', 'i')}),
    'SCIS': (0x10, {0x00: ('name', 'h')}),
    'PNTR': (0x14, {0x00: ('name', 'h'), 0x08: ('layer', 'i')}),
}
FIELD_ORDER = ['name', 'type', 'texture', 'palette', 'font', 'string', 'layer', 'pointer', 'scissor', 'text_flags']


def objs_decode(pl, rel, ctx):
    assert u32(pl, 0) == 0 and u32(pl, 4) == 0
    n = u32(pl, 8)
    idx = []
    for i in range(n):
        h, ty, p, z = struct.unpack_from('<I4sII', pl, 12 + 16 * i)
        assert z == 0
        idx.append((h, ty.decode('ascii'), p))
    objs = []
    for h, ty, p in sorted(idx, key=lambda x: x[2]):
        size, fields = OBJ_LAYOUT[ty]
        d = {}
        for off, (fname, kind) in fields.items():
            v = u32(pl, p + off)
            if kind == 'h' or (kind == 'h0' and v):
                d[fname] = hname(v)
            elif kind == 'i' and (v or fname == 'layer'):
                d[fname] = v
        d['type'] = ty
        skip = set(fields)
        if ty == 'GROP':
            cnt, lp = u32(pl, p + 0x1C), u32(pl, p + 0x20)
            assert lp == p + 0x24, 'GROP child list not inline'
            d['children'] = [hname(u32(pl, lp + 4 * k)) for k in range(cnt)]
            skip |= {0x1C, 0x20}
        extra_out(d, pl, p, skip, size)
        name_off = next(o for o, f in fields.items() if f[0] == 'name')
        assert u32(pl, p + name_off) == h, 'index hash != record name'
        ctx.types[h] = ty
        objs.append({k: d[k] for k in FIELD_ORDER if k in d} | {k: v for k, v in d.items() if k not in FIELD_ORDER})
    return {'objects': objs}


def objs_encode(d, ctx):
    W = Writer()
    objs = d['objects']
    W.u32(0); W.u32(0); W.u32(len(objs))
    index_at = len(W.b)
    W.b += bytes(16 * len(objs))
    where = {}
    for o in objs:
        ty = o['type']
        size, fields = OBJ_LAYOUT[ty]
        p = len(W.b)
        W.b += bytes(size)
        byname = {f[0]: (off, f[1]) for off, f in fields.items()}
        for off in range(0, size, 4):
            W.put(p + off, extra_in(o, off))
        for fname, (off, kind) in byname.items():
            if fname in o:
                W.put(p + off, hparse(o[fname]) if kind.startswith('h') else o[fname])
        h = hparse(o['name'])
        if ty == 'GROP':
            kids = o.get('children', [])
            W.put(p + 0x1C, len(kids))
            W.put(p + 0x20, len(W.b), True)
            for k in kids:
                W.u32(hparse(k))
        if h in where:
            raise ValueError('duplicate object name %s' % o['name'])
        where[h] = (ty, p)
    for i, h in enumerate(sorted(where)):
        ty, p = where[h]
        o = index_at + 16 * i
        W.put(o, h); W.b[o + 4:o + 8] = ty.encode('ascii'); W.put(o + 8, p, True)
    return W

# --------------------------------------------------------------------------- KFRM

def key_out(b, q, corners):
    k = {'name': hname(u32(b, q)), 'frame': u32(b, q + 4), 'color': color_out(u32(b, q + 8)),
         'x': fx_out(u32(b, q + 12), SCREEN_W), 'y': fx_out(u32(b, q + 16), SCREEN_H),
         'scale_x': fx_out(u32(b, q + 20), 1.0), 'scale_y': fx_out(u32(b, q + 24), 1.0),
         'flags': u32(b, q + 28)}
    if u32(b, q + 32):
        k['rotation_deg'] = deg_out(u32(b, q + 32))
    if u32(b, q + 36):
        k['u24'] = u32(b, q + 36)
    if corners:
        k['corner_colors'] = [color_out(u32(b, q + 40 + 4 * i)) for i in range(4)]
    return k


def key_in(W, k, corners):
    W.u32(hparse(k['name'])); W.u32(k.get('frame', 0)); W.u32(color_in(k.get('color', '#FFFFFFFF')))
    W.u32(fx_in(k.get('x', 0), SCREEN_W)); W.u32(fx_in(k.get('y', 0), SCREEN_H))
    W.u32(fx_in(k.get('scale_x', 1), 1.0)); W.u32(fx_in(k.get('scale_y', 1), 1.0))
    W.u32(k.get('flags', 0x10000)); W.u32(deg_in(k.get('rotation_deg', 0))); W.u32(k.get('u24', 0))
    if corners:
        cc = k.get('corner_colors', ['#FFFFFFFF'] * 4)
        for c in cc:
            W.u32(color_in(c))


def kfrm_decode(pl, rel, ctx):
    n = u32(pl, 0)
    ents = [struct.unpack_from('<5I', pl, 4 + 20 * i) for i in range(n)]
    tracks = []
    for h, p, f, w, hh in sorted(ents, key=lambda e: e[1]):
        nk, fl = f & 0xFFFF, f >> 16
        corners = bool(fl & 2)
        ks = 56 if corners else 40
        t = {'object': hname(h), 'width': fx_out(w, SCREEN_W), 'height': fx_out(hh, SCREEN_H)}
        if fl:
            t['flags'] = fl
        t['keys'] = [key_out(pl, p + ks * j, corners) for j in range(nk)]
        tracks.append(t)
    return {'tracks': tracks}


def kfrm_encode(d, ctx):
    W = Writer()
    tr = d['tracks']
    W.u32(len(tr))
    W.b += bytes(20 * len(tr))
    where = {}
    for t in tr:
        fl = t.get('flags', 0)
        p = len(W.b)
        for k in t['keys']:
            key_in(W, k, bool(fl & 2))
        where[hparse(t['object'])] = (p, len(t['keys']) | fl << 16, fx_in(t['width'], SCREEN_W), fx_in(t['height'], SCREEN_H))
    for i, h in enumerate(sorted(where)):
        p, f, w, hh = where[h]
        o = 4 + 20 * i
        W.put(o, h); W.put(o + 4, p, True); W.put(o + 8, f); W.put(o + 12, w); W.put(o + 16, hh)
    return W

# --------------------------------------------------------------------------- SCNE

def scne_decode(pl, rel, ctx):
    n = u32(pl, 0)
    out = []
    ents = [struct.unpack_from('<6I', pl, 4 + 24 * i) for i in range(n)]
    for h, cnt, u, p, w, hh in sorted(ents, key=lambda e: e[3]):   # data order
        s = {'name': hname(h), 'width': fx_out(w, 1.0), 'height': fx_out(hh, 1.0),
             'roots': [hname(u32(pl, p + 4 * k)) for k in range(cnt)]}
        if u:
            s['u08'] = u
        out.append(s)
    return {'scenes': out}


def scne_encode(d, ctx):
    W = Writer()
    sc = d['scenes']
    W.u32(len(sc))
    hdr = len(W.b)
    W.b += bytes(24 * len(sc))
    lists = []
    for s in sc:                     # root lists in data order
        lists.append(len(W.b))
        for r in s['roots']:
            W.u32(hparse(r))
    order = sorted(range(len(sc)), key=lambda i: hparse(sc[i]['name']))
    for slot, i in enumerate(order):  # index sorted by hash
        s = sc[i]
        o = hdr + 24 * slot
        W.put(o, hparse(s['name'])); W.put(o + 4, len(s['roots'])); W.put(o + 8, s.get('u08', 0))
        W.put(o + 12, lists[i], True)
        W.put(o + 16, fx_in(s.get('width', 256), 1.0)); W.put(o + 20, fx_in(s.get('height', 192), 1.0))
    return W

# --------------------------------------------------------------------------- FONT

def font_decode(pl, rel, ctx):
    assert u32(pl, 0) == 0 and u32(pl, 4) == 0
    n = u32(pl, 8)
    fonts = []
    ents = [struct.unpack_from('<8I', pl, 12 + 32 * i) for i in range(n)]
    for h, cnts, gp, kp, u10, m0, m1, m2 in sorted(ents, key=lambda e: e[2]):   # data order
        ng, nk = cnts & 0xFFFF, cnts >> 16
        glyphs = []
        for g in range(ng):
            tex, code, x, y, w, hh, u14, adv, bear, flag = struct.unpack_from('<IHHHHHHhhI', pl, gp + 24 * g)
            gd = {'char': chr(code), 'code': code, 'texture': hname(tex), 'x': x, 'y': y, 'w': w, 'h': hh,
                  'advance': adv, 'baseline': bear}
            if u14:
                gd['u0e'] = u14
            if flag != 1:
                gd['flag'] = flag
            glyphs.append(gd)
        kern = [list(struct.unpack_from('<HHi', pl, kp + 8 * k)) for k in range(nk)]
        f = {'name': hname(h), 'metrics': [m0, m1, m2], 'glyphs': glyphs,
             'kerning': [[chr(a), chr(b), v] for a, b, v in kern]}
        if u10:
            f['u10'] = u10
        fonts.append(f)
    return {'fonts': fonts}


def font_encode(d, ctx):
    W = Writer()
    fonts = d['fonts']
    W.u32(0); W.u32(0); W.u32(len(fonts))
    hdr = len(W.b)
    W.b += bytes(32 * len(fonts))
    W.pad(16)
    gps = []
    for f in fonts:
        gps.append(len(W.b))
        for g in f['glyphs']:
            W.b += struct.pack('<IHHHHHHhhI', hparse(g['texture']), g.get('code', ord(g['char'][0])), g['x'], g['y'],
                               g['w'], g['h'], g.get('u0e', 0), g['advance'], g['baseline'], g.get('flag', 1))
    data_end = len(W.b)
    W.pad(16)
    kps = []
    for f in fonts:
        kps.append(len(W.b))
        for a, b, v in f.get('kerning', []):
            W.b += struct.pack('<HHi', ord(a) if isinstance(a, str) else a, ord(b) if isinstance(b, str) else b, v)
    if not any(f.get('kerning') for f in fonts):
        del W.b[data_end:]      # the used size ends at the glyphs; kern pointers still point past them
    order = sorted(range(len(fonts)), key=lambda i: hparse(fonts[i]['name']))
    for slot, i in enumerate(order):  # index sorted by hash
        f = fonts[i]
        o = hdr + 32 * slot
        W.put(o, hparse(f['name'])); W.put(o + 4, len(f['glyphs']) | len(f.get('kerning', [])) << 16)
        W.put(o + 8, gps[i], True); W.put(o + 12, kps[i], True); W.put(o + 16, f.get('u10', 0))
        for k, m in enumerate(f['metrics']):
            W.put(o + 20 + 4 * k, m)
    return W

# --------------------------------------------------------------------------- TEXT

def text_decode(pl, rel, ctx):
    assert u32(pl, 0) == 0 and u32(pl, 4) == 0
    n = u32(pl, 8)
    ents = [struct.unpack_from('<II', pl, 12 + 8 * i) for i in range(n)]
    out = []
    for h, p in sorted(ents, key=lambda e: e[1]):
        e = pl.index(b'\0', p)
        out.append({'id': hname(h), 'text': pl[p:e].decode('utf-8', 'surrogateescape')})
        ctx.strings[h] = out[-1]['text']
    return {'strings': out}


def text_encode(d, ctx):
    W = Writer()
    st = d['strings']
    W.u32(0); W.u32(0); W.u32(len(st))
    hdr = len(W.b)
    W.b += bytes(8 * len(st))
    W.pad(16)
    where = {}
    for s in st:
        where[hparse(s['id'])] = len(W.b)
        W.b += s['text'].encode('utf-8', 'surrogateescape') + b'\0'
    for i, h in enumerate(sorted(where)):
        W.put(hdr + 8 * i, h); W.put(hdr + 8 * i + 4, where[h], True)
    return W

# --------------------------------------------------------------------------- INFO

def info_decode(pl, rel, ctx):
    return {'words': list(struct.unpack_from('<%dI' % (len(pl) // 4), pl))}


def info_encode(d, ctx):
    W = Writer()
    for v in d['words']:
        W.u32(v)
    return W


CODECS = {'INFO': (info_decode, info_encode), 'PTEX': (ptex_decode, ptex_encode),
          'KFRM': (kfrm_decode, kfrm_encode), 'OBJS': (objs_decode, objs_encode),
          'SCNE': (scne_decode, scne_encode), 'FONT': (font_decode, font_encode),
          'TEXT': (text_decode, text_encode)}
CHUNK_KEY = {'INFO': 'info', 'PTEX': 'textures', 'KFRM': 'keyframes', 'OBJS': 'objects',
             'SCNE': 'scenes', 'FONT': 'fonts', 'TEXT': 'text'}

# --------------------------------------------------------------------------- file level

class Ctx:
    def __init__(self, d=None):
        self.files = {}      # relative path -> PIL image or bytes (decode side)
        self.dir = d         # decoded dir (encode side)
        self.types = {}
        self.strings = {}
        self.notes = []

    def note(self, s):
        self.notes.append(s)


def safe_name(s):
    return ''.join(c if c.isalnum() or c in '._-' else '_' for c in s)


def decode_files(dat, rel):
    data = lz10_decompress(dat)
    rels = parse_rel(rel)
    ctx = Ctx()
    doc = {'format': 'siff-ui 1', 'chunks': []}
    for tag, pl in read_chunks(data):
        dec = CODECS[tag][0]
        body = dec(pl, rels.get(tag, []), ctx)
        doc['chunks'].append(tag)
        doc[CHUNK_KEY[tag]] = body
    doc['_decompressed_size'] = len(data)
    return doc, ctx


def encode_doc(doc, ctx):
    chunks, relocs = [], []
    for tag in doc['chunks']:
        W = CODECS[tag][1](doc[CHUNK_KEY[tag]], ctx)
        chunks.append((tag, bytes(W.b)))
        relocs.append((tag, W.relocs))
    return write_chunks(chunks), build_rel(relocs)


def is_siff(dat_path):
    rel = dat_path[:-4] + '.rel'
    if not os.path.exists(rel):
        return False
    with open(dat_path, 'rb') as f:
        head = f.read(64)
    with open(rel, 'rb') as f:
        rhead = f.read(4)
    return head[:1] == b'\x10' and rhead == b'RELO'


def find_sources(srcs):
    out = []
    for s in srcs:
        if os.path.isdir(s):
            for dp, _, fns in os.walk(s):
                for fn in sorted(fns):
                    if fn.endswith('.dat') and is_siff(os.path.join(dp, fn)):
                        out.append(os.path.join(dp, fn)[:-4])
        else:
            base = s[:-4] if s.endswith(('.dat', '.rel')) else s
            out.append(base)
    return sorted(out)


def nitro_path(base):
    """extract/files/... path -> NitroFS-relative path ('FrontEnd/HUD2/HUD')."""
    p = os.path.abspath(base).replace('\\', '/')
    key = '/extract/files/'
    i = p.find(key)
    return p[i + len(key):] if i >= 0 else os.path.basename(p)

# --------------------------------------------------------------------------- outline

def outline(doc, strings_by_hash):
    """Readable scene tree: which object is which, where it sits, what it shows."""
    objs = {o['name']: o for o in doc.get('objects', {}).get('objects', [])}
    tracks = {t['object']: t for t in doc.get('keyframes', {}).get('tracks', [])}
    lines = []

    def desc(name):
        o = objs.get(name)
        if not o:
            return '%s (missing)' % name
        s = '%s %s' % (o['type'], name)
        if o['type'] == 'TXTR':
            s += ' tex=%s' % o['texture']
        if o['type'] == 'TEXT':
            h = hparse(o['string'])
            txt = strings_by_hash.get(h)
            s += ' str=%s' % o['string'] + (' "%s"' % txt.replace('\n', '\\n') if txt is not None else '')
        t = tracks.get(name)
        if t and t['keys']:
            k = t['keys'][0]
            s += '  @(%g,%g) size %gx%g' % (k['x'], k['y'], t['width'] * k['scale_x'], t['height'] * k['scale_y'])
            names = []
            for kk in t['keys']:
                if kk['name'] not in names:
                    names.append(kk['name'])
            s += '  keys[%d]: %s' % (len(t['keys']), ' '.join(names[:8]) + (' ...' if len(names) > 8 else ''))
        return s

    def walk(name, depth, seen):
        lines.append('  ' * depth + desc(name))
        o = objs.get(name)
        if o and o['type'] == 'GROP' and name not in seen:
            for c in o.get('children', []):
                walk(c, depth + 1, seen | {name})

    for s in doc.get('scenes', {}).get('scenes', []):
        lines.append('SCENE %s  (%gx%g)' % (s['name'], s['width'], s['height']))
        for r in s['roots']:
            walk(r, 1, set())
        lines.append('')
    return '\n'.join(lines) + '\n'


def sibling_strings(base):
    """Strings from the screen's language files (EN preferred) for the outline."""
    out = {}
    for lang in ('US', 'EN'):
        p = base + '_' + lang
        if os.path.exists(p + '.dat') and os.path.exists(p + '.rel'):
            try:
                doc, ctx = decode_files(open(p + '.dat', 'rb').read(), open(p + '.rel', 'rb').read())
                out.update(ctx.strings)
            except Exception:
                pass
    return out

# --------------------------------------------------------------------------- commands

def cmd_unpack(a):
    srcs = find_sources(a.src or [os.path.join(ROOT, 'extract', 'files')])
    for base in srcs:
        doc, ctx = decode_files(open(base + '.dat', 'rb').read(), open(base + '.rel', 'rb').read())
        doc['source'] = nitro_path(base)
        rel = os.path.splitext(doc['source'])[0]
        od = os.path.join(a.out, os.path.basename(rel))
        os.makedirs(os.path.join(od, 'textures'), exist_ok=True)
        for fn, obj in ctx.files.items():
            p = os.path.join(od, fn)
            if isinstance(obj, (bytes, bytearray)):
                open(p, 'wb').write(obj)
            else:
                obj.save(p)
        with open(os.path.join(od, 'siff.json'), 'w', encoding='utf-8') as f:
            json.dump(doc, f, indent=1, ensure_ascii=False)
        if 'scenes' in doc:
            strings = dict(ctx.strings)
            strings.update(sibling_strings(base))
            open(os.path.join(od, 'outline.txt'), 'w', encoding='utf-8').write(outline(doc, strings))
        print('%-40s -> %s' % (doc['source'], od))


def cmd_pack(a):
    for d in a.dirs:
        doc = json.load(open(os.path.join(d, 'siff.json'), encoding='utf-8'))
        ctx = Ctx(d)
        dat, rel = encode_doc(doc, ctx)
        out = os.path.join(a.out, doc['source'])
        os.makedirs(os.path.dirname(out), exist_ok=True)
        open(out + '.dat', 'wb').write(lz10_compress(dat))
        open(out + '.rel', 'wb').write(rel)
        for n in ctx.notes:
            print('  ' + n)
        print('%s -> %s.dat/.rel (%d bytes decompressed)' % (d, out, len(dat)))


def cmd_verify(a):
    import tempfile
    srcs = find_sources(a.src or [os.path.join(ROOT, 'extract', 'files')])
    bad = 0
    for base in srcs:
        dat, relb = open(base + '.dat', 'rb').read(), open(base + '.rel', 'rb').read()
        raw = lz10_decompress(dat)
        doc, ctx = decode_files(dat, relb)
        with tempfile.TemporaryDirectory() as td:
            os.makedirs(os.path.join(td, 'textures'))
            for fn, obj in ctx.files.items():
                p = os.path.join(td, fn)
                open(p, 'wb').write(obj) if isinstance(obj, (bytes, bytearray)) else obj.save(p)
            doc = json.loads(json.dumps(doc, ensure_ascii=False))
            ectx = Ctx(td)
            if a.reencode:   # force the texture encoder: drop the raw sidecars
                for fn in ctx.files:
                    if fn.endswith('.dsraw'):
                        os.remove(os.path.join(td, fn))
            dat2, rel2 = encode_doc(doc, ectx)
        ok = True
        msg = []
        if dat2 != raw:
            ok = False
            i = next((i for i in range(min(len(dat2), len(raw))) if dat2[i] != raw[i]), min(len(dat2), len(raw)))
            msg.append('dat differs at 0x%x (len %d vs %d)' % (i, len(dat2), len(raw)))
        if rel2 != relb:
            ok = False
            msg.append('rel differs')
        if a.lz and lz10_decompress(lz10_compress(raw)) != raw:
            ok = False
            msg.append('lz10 round-trip failed')
        bad += not ok
        if not ok or a.verbose:
            print('%-60s %s %s' % (nitro_path(base), 'OK' if ok else 'FAIL', '; '.join(msg)))
    print('%d files, %d failed' % (len(srcs), bad))
    return 1 if bad else 0


def cmd_hash(a):
    for n in a.names:
        print('0x%08x  %s' % (lookup2(n.encode('utf-8')), n))


def main():
    load_names()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('unpack'); p.add_argument('src', nargs='*'); p.add_argument('--out', default=os.path.join(ROOT, 'extract', 'ui'))
    p = sp.add_parser('pack'); p.add_argument('dirs', nargs='+'); p.add_argument('--out', default=os.path.join(ROOT, 'build', 'ui_mod'))
    p = sp.add_parser('verify'); p.add_argument('src', nargs='*'); p.add_argument('--lz', action='store_true', help='also round-trip the LZ10 encoder (slow)')
    p.add_argument('--reencode', action='store_true', help='re-encode textures from PNG instead of using raw sidecars')
    p.add_argument('-v', '--verbose', action='store_true')
    p = sp.add_parser('hash'); p.add_argument('names', nargs='+')
    a = ap.parse_args()
    return {'unpack': cmd_unpack, 'pack': cmd_pack, 'verify': cmd_verify, 'hash': cmd_hash}[a.cmd](a) or 0


if __name__ == '__main__':
    sys.exit(main())
