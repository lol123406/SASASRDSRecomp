"""Nitro 2D graphics (NCLR palette, NCGR tiles, NSCR screen, NCER cells) -> Pillow images.

Used for donor minimaps (M&M Kart Racing data/maps/mapN.*). Uncompressed files only.
  python scripts/trackpack/nitro2d.py <base path without extension> <out.png>   (NSCR + NCGR + NCLR)
"""
import struct
import sys

from PIL import Image


def _block(d, magic):
    """The first block with this (file-order, reversed) magic: (offset of its data, block size)."""
    hdr = struct.unpack_from('<H', d, 0xC)[0]
    o = hdr
    while o + 8 <= len(d):
        m, size = d[o:o + 4], struct.unpack_from('<I', d, o + 4)[0]
        if m == magic:
            return o + 8, size
        o += size
    raise ValueError('block %r not found' % magic)


def read_nclr(path):
    d = open(path, 'rb').read()
    o, _ = _block(d, b'TTLP')
    depth, _, size, off = struct.unpack_from('<IIII', d, o)
    raw = d[o + off:o + off + size]     # off is relative to the block data (0x10)
    cols = [struct.unpack_from('<H', raw, i)[0] for i in range(0, len(raw) - 1, 2)]
    return [((c & 31) * 255 // 31, (c >> 5 & 31) * 255 // 31, (c >> 10 & 31) * 255 // 31) for c in cols]


def read_ncgr(path):
    """-> (bpp, list of tiles; each tile = 64 palette indices)."""
    d = open(path, 'rb').read()
    o, _ = _block(d, b'RAHC')
    th, tw, depth = struct.unpack_from('<HHI', d, o)
    size, off = struct.unpack_from('<II', d, o + 0x10)
    raw = d[o + 0x18:o + 0x18 + size]
    bpp = 4 if depth == 3 else 8
    tiles = []
    step = 32 if bpp == 4 else 64
    for t in range(0, len(raw) - step + 1, step):
        b = raw[t:t + step]
        if bpp == 4:
            px = [v for x in b for v in (x & 15, x >> 4)]
        else:
            px = list(b)
        tiles.append(px)
    return bpp, tiles


def read_nscr(path):
    """-> (width px, height px, list of u16 entries)."""
    d = open(path, 'rb').read()
    o, _ = _block(d, b'NRCS')
    w, h, _, size = struct.unpack_from('<HHII', d, o)
    ent = list(struct.unpack_from('<%dH' % (size // 2), d, o + 0xC))
    return w, h, ent


def render_bg(base, transparent0=True):
    """base = path without extension: <base>.NSCR/.NCGR/.NCLR -> RGBA image."""
    pal = read_nclr(base + '.NCLR')
    bpp, tiles = read_ncgr(base + '.NCGR')
    w, h, ent = read_nscr(base + '.NSCR')
    im = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    px = im.load()
    cols = w // 8
    for i, e in enumerate(ent):
        tx, ty = (i % cols) * 8, (i // cols) * 8
        if ty >= h:
            break
        tile, hf, vf, pn = e & 0x3FF, e >> 10 & 1, e >> 11 & 1, e >> 12
        if tile >= len(tiles):
            continue
        t = tiles[tile]
        for y in range(8):
            for x in range(8):
                v = t[(7 - y if vf else y) * 8 + (7 - x if hf else x)]
                if v == 0 and transparent0:
                    continue
                ci = pn * 16 + v if bpp == 4 else (pn * 256 + v if len(pal) > 256 else v)   # 8bpp: extended palette slot
                c = pal[ci] if ci < len(pal) else (255, 0, 255)
                px[tx + x, ty + y] = c + (255,)
    return im


if __name__ == '__main__':
    render_bg(sys.argv[1]).save(sys.argv[2])
