"""Compares the two pictures of each dumped frame of a host run with -fps120 -interptest: the second is
interpolated between the 3D lists before and after the first one's, so they should look the same.
A third column gives the difference to the next frame's picture (= what 60 fps shows), as a scale.
Usage: interp_check.py DIR [--sheet OUT.png]"""
import sys
from pathlib import Path
from PIL import Image, ImageChops, ImageStat


def rms(a, b):
    s = ImageStat.Stat(ImageChops.difference(a, b))
    return (sum(v * v for v in s.rms) / 3) ** 0.5


d = Path(sys.argv[1])
rows = []
for p2 in sorted(d.glob('frame_*_gl2.bmp')):
    n = int(p2.name[6:12])
    a, b = (Image.open(p).convert('RGB') for p in (d / f'frame_{n:06d}_gl.bmp', p2))
    nx = d / f'frame_{n + 1:06d}_gl.bmp'
    step = rms(a, Image.open(nx).convert('RGB')) if nx.exists() else float('nan')
    print(f'{n}: interpolated vs real {rms(a, b):6.2f}   one step of motion {step:6.2f}')
    rows.append((a, b, ImageChops.difference(a, b).point(lambda v: min(255, v * 4))))
if '--sheet' in sys.argv and rows:
    w, h = rows[0][0].size
    w2, h2 = w * 2 // 3, h * 2 // 3
    sh = Image.new('RGB', (w2 * 3, h2 * len(rows)))
    for y, r in enumerate(rows):
        for x, im in enumerate(r):
            sh.paste(im.resize((w2, h2)), (x * w2, y * h2))
    sh.save(sys.argv[sys.argv.index('--sheet') + 1])
