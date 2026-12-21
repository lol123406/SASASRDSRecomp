"""DS texture formats: decode to RGBA (Pillow) and encode palettized textures.

Formats (TEXIMAGE_PARAM bits 26-28): 1 A3I5, 2 4-colour, 3 16-colour, 4 256-colour, 5 4x4 block
compressed (texel words + a u16 index word per block), 6 A5I3, 7 direct RGB555 + alpha bit.
Palettes are RGB555 words. colour0: index 0 transparent (formats 2-4).
"""
import struct
from PIL import Image


def rgb555(c):
    r, g, b = c & 31, (c >> 5) & 31, (c >> 10) & 31
    return (r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2)


def to555(rgb):
    r, g, b = rgb[:3]
    return (r >> 3) | (g >> 3) << 5 | (b >> 3) << 10


def pal_colours(pal):
    return [rgb555(c) for c in struct.unpack_from('<%dH' % (len(pal) // 2), pal)]


def decode(fmt, w, h, data, pal=b'', idx=b'', color0=False):
    """-> RGBA Image."""
    px = [(0, 0, 0, 0)] * (w * h)
    cols = pal_colours(pal) if pal else []

    def col(i):
        return cols[i] if i < len(cols) else (255, 0, 255)

    if fmt in (2, 3, 4):
        bpp = {2: 2, 3: 4, 4: 8}[fmt]
        per = 8 // bpp
        mask = (1 << bpp) - 1
        for i in range(w * h):
            v = (data[i // per] >> ((i % per) * bpp)) & mask
            px[i] = (0, 0, 0, 0) if (color0 and v == 0) else col(v) + (255,)
    elif fmt in (1, 6):
        ib, ab = (5, 3) if fmt == 1 else (3, 5)
        for i in range(w * h):
            v = data[i]
            ci, a = v & ((1 << ib) - 1), v >> ib
            a = (a * 255) // ((1 << ab) - 1)
            px[i] = col(ci) + (a,)
    elif fmt == 7:
        for i in range(w * h):
            v = struct.unpack_from('<H', data, 2 * i)[0]
            px[i] = rgb555(v) + (255 if v & 0x8000 else 0,)
    elif fmt == 5:
        bw = w // 4
        for b in range(len(data) // 4):
            word = struct.unpack_from('<I', data, 4 * b)[0]
            iw = struct.unpack_from('<H', idx, 2 * b)[0]
            base, mode = (iw & 0x3FFF) * 2, iw >> 14
            c0, c1 = col(base), col(base + 1)
            if mode == 0:
                p = [c0, c1, col(base + 2), None]
            elif mode == 1:
                p = [c0, c1, tuple((a + b_) // 2 for a, b_ in zip(c0, c1)), None]
            elif mode == 2:
                p = [c0, c1, col(base + 2), col(base + 3)]
            else:
                p = [c0, c1, tuple((5 * a + 3 * b_) // 8 for a, b_ in zip(c0, c1)),
                     tuple((3 * a + 5 * b_) // 8 for a, b_ in zip(c0, c1))]
            bx, by = (b % bw) * 4, (b // bw) * 4
            for y in range(4):
                row = (word >> (8 * y)) & 0xFF
                for x in range(4):
                    c = p[(row >> (2 * x)) & 3]
                    if by + y < h and bx + x < w:
                        px[(by + y) * w + bx + x] = (0, 0, 0, 0) if c is None else c + (255,)
    else:
        raise ValueError(f'texture format {fmt}')
    im = Image.new('RGBA', (w, h))
    im.putdata(px)
    return im


def encode_pal(im, colours):
    """RGBA image -> (fmt, texel bytes, palette bytes, colour0) with 16 or 256 colours.
    Pixels with alpha < 128 become index 0 (colour0 transparent)."""
    w, h = im.size
    rgba = list(im.getdata())
    trans = any(p[3] < 128 for p in rgba)
    n = colours - (1 if trans else 0)
    rgb = Image.new('RGB', (w, h))
    rgb.putdata([p[:3] for p in rgba])
    q = rgb.quantize(colors=n, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    qpal = q.getpalette()[:3 * n]
    ncol = len(qpal) // 3
    off = 1 if trans else 0
    idxs = [0 if rgba[i][3] < 128 else q.getpixel((i % w, i // w)) + off for i in range(w * h)]
    used = max(idxs) + 1 if idxs else 1
    palw = [0] * off + [to555(qpal[3 * i:3 * i + 3]) for i in range(ncol)]
    palw = palw[:max(used, 1)]
    if colours == 16:
        palw += [0] * (16 - len(palw))
        tex = bytes((idxs[i] & 15) | (idxs[i + 1] & 15) << 4 for i in range(0, w * h, 2))
        fmt = 3
    else:
        palw += [0] * (-len(palw) % 4)              # 8-byte aligned palette size
        tex = bytes(idxs)
        fmt = 4
    return fmt, tex, struct.pack('<%dH' % len(palw), *palw), trans


def size_bits(n):
    """8 << k = n -> k."""
    k = 0
    while 8 << k < n:
        k += 1
    assert 8 << k == n, n
    return k
