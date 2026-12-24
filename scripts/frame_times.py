"""When each picture of the app reached the screen, from `adb shell dumpsys SurfaceFlinger --latency '<layer>'`.
Usage: frame_times.py FILE   (FILE: one or more such dumps; the last with pictures is used)"""
import sys
from collections import Counter

blocks, cur, period = [], [], 0
for l in open(sys.argv[1]):
    f = l.split()
    if len(f) == 1 and f[0].isdigit():
        cur = []
        blocks.append((int(f[0]), cur))
    elif len(f) == 3 and all(x.isdigit() for x in f) and 0 < int(f[1]) < 1 << 62:
        cur.append(int(f[1]))
period, t = next((b for b in reversed(blocks) if len(b[1]) > 20), (0, []))
d = [b - a for a, b in zip(t, t[1:])]
if not d:
    sys.exit('no frames')
print(f'refresh {period / 1e6:.2f} ms, {len(t)} pictures in {(t[-1] - t[0]) / 1e6:.0f} ms = {len(d) * 1e9 / (t[-1] - t[0]):.1f} per second')
print('refreshes each stayed on screen:', dict(sorted(Counter(round(x / period) for x in d).items())))
