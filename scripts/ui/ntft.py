"""Sumo loose textures: <name>.ntft (texels, LZ11) + <name>.ntfp (palette, raw BGR555).

The front-end scripts load these into a TXTR object of a Siff scene at run time (native n0_26
(object, "Resource/SumoToolResources/texture/<name>"), e.g. the top-screen pictures
Topboximg_*). The file holds texels only: format and size are the scene texture's (the object's
texture in the scene's PTEX), so a new picture must match the texture it is loaded into
(Topboximg_*: pal256, 256x128; the GP cup grid icons: pal256, 64x64).

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\ui\\ntft.py png <base path without extension> <w> <h> <out.png>
  .venv\\Scripts\\python.exe -I scripts\\ui\\ntft.py make <in.png> <out base path>   (pal256, size of the PNG)
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'research'))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'trackpack'))
from nds_extract import lz_decompress  # noqa: E402
from tc_build import lz11_compress  # noqa: E402
from PIL import Image  # noqa: E402


def bgr555(v):
    r, g, b = v & 31, (v >> 5) & 31, (v >> 10) & 31
    return (r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2)


def to_bgr555(rgb):
    r, g, b = (min(31, (c + 4) >> 3) for c in rgb[:3])
    return r | g << 5 | b << 10


def load(base, w, h):
    """pal256 picture -> RGBA image (index 0 transparent)."""
    tex = open(base + '.ntft', 'rb').read()
    raw = lz_decompress(tex)
    if raw is None:
        raw = tex
    pal = open(base + '.ntfp', 'rb').read()
    cols = [bgr555(v) for v in struct.unpack('<%dH' % (len(pal) // 2), pal[:len(pal) // 2 * 2])]
    img = Image.new('RGBA', (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            i = raw[y * w + x]
            px[x, y] = (0, 0, 0, 0) if i == 0 else cols[i] + (255,) if i < len(cols) else (255, 0, 255, 255)
    return img


def save(img, base, colors=255):
    """RGBA image -> pal256 .ntft (LZ11) + .ntfp. Alpha < 128 = index 0 (transparent)."""
    img = img.convert('RGBA')
    w, h = img.size
    rgb = Image.new('RGB', (w, h))
    rgb.paste(img, mask=img.split()[3])
    q = rgb.quantize(colors=colors, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    pal = q.getpalette()[:colors * 3]
    alpha = img.split()[3].load()
    qp = q.load()
    texels = bytearray(w * h)
    used = 0
    for y in range(h):
        for x in range(w):
            if alpha[x, y] >= 128:
                texels[y * w + x] = qp[x, y] + 1
                used = max(used, qp[x, y] + 1)
    cols = [0] + [to_bgr555(pal[i * 3:i * 3 + 3]) for i in range(used)]
    os.makedirs(os.path.dirname(base) or '.', exist_ok=True)
    open(base + '.ntft', 'wb').write(lz11_compress(bytes(texels)))
    open(base + '.ntfp', 'wb').write(struct.pack('<%dH' % len(cols), *cols))


def main(argv):
    if len(argv) >= 5 and argv[0] == 'png':
        load(argv[1], int(argv[2]), int(argv[3])).save(argv[4])
    elif len(argv) >= 3 and argv[0] == 'make':
        save(Image.open(argv[1]), argv[2])
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
