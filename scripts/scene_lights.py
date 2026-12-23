"""Scene lighting: first draft of a track's light file (data/lights/<track>.txt, docs/SCENE_LIGHTING.md).

Usage: python scripts/scene_lights.py SAMPLES_DIR TRACKS_DIR OUT_DIR TRACK...
SAMPLES_DIR/<track>/ = an autopilot lap of the host with `-dump` every 100 frames and
`-light 2 -lightdir <files with only "ambient 1 1 1"> -lightpick "-100:X,Y;..."` (log.txt + frame_*_gl.bmp):
pairs each sampled point's colour with its world position. Along the racing line (`tc`) one light goes
every `step` units, where the strongest colour of the track's palette shows, pulled towards the road.
`hand` lights are written as they are, first; no light is made close to one.
"""
import colorsys, glob, math, os, re, sys
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.join(HERE, 'analysis'), os.path.join(HERE, 'research')]
import track_tc                            # noqa: E402
from nds_extract import lz_decompress      # noqa: E402

# name: hue from, to (degrees), colour, radius, animation
HUES = {
    'red':    (345, 18,  (0.95, 0.07, 0.03)), 'orange': (18, 42,   (0.64, 0.36, 0.03)),
    'yellow': (42, 66,   (0.95, 0.65, 0.10)), 'green':  (80, 160,  (0.10, 0.80, 0.18)),
    'cyan':   (165, 200, (0.08, 0.75, 0.85)), 'blue':   (205, 250, (0.10, 0.25, 1.00)),
    'violet': (255, 300, (0.60, 0.12, 1.00)), 'pink':   (300, 345, (1.00, 0.14, 0.60)),
}
PULSE, BEAT, FIRE, LAVA = 'pulse 120 0.60', 'beat 60 0.45', 'flicker 6 0.72', 'pulse 170 0.65'


def spec(title, ambient, gain=0.9, pal=(), step=900, radius=1000, sat=0.55, val=0.45, need=6.0, height=230, hand=(), steps=24, keep=None, fill=()):
    return dict(title=title, ambient=ambient, gain=gain, pal=pal, step=step, radius=radius, sat=sat, val=val,
                need=need, height=height, hand=hand, steps=steps, keep=keep, fill=fill)


NEON = {'red': PULSE, 'orange': '', 'yellow': BEAT, 'green': PULSE, 'cyan': PULSE, 'blue': '', 'violet': PULSE, 'pink': BEAT}
CASINO = ('violet', 'cyan', 'pink', 'yellow')
T = {
    # night and indoors: the full effect
    'cp_easy': spec('Casino Park pinball table. Night: every neon sign spills its colour', (0.60, 0.54, 0.80), 1.9, NEON, need=2.0, fill=CASINO),
    'cp_medium': spec('Roulette Road. Night: gold trim, red curtains, green felt', (0.60, 0.54, 0.80), 1.9, NEON, need=2.0, sat=0.45, val=0.35, fill=CASINO),
    'cp_hard': spec('Bingo Party. Night: lit windows, cyan kerbs, orange plazas', (0.60, 0.54, 0.80), 1.9, NEON, need=2.0, sat=0.45, val=0.35, fill=CASINO),
    'hotd_easy': spec('Curien Mansion gardens. Dusk: street lamps, burning sky', (0.84, 0.78, 0.96), 1.35,
                      {'orange': FIRE, 'yellow': FIRE, 'red': LAVA}, val=0.32, sat=0.40, need=1.0),
    'hotd_medium': spec('Sewer Scrapes. Glowing slime, torches; red dusk outside', (0.84, 0.80, 0.94), 1.35,
                        {'orange': FIRE, 'yellow': FIRE, 'green': PULSE, 'red': LAVA}, val=0.35, need=1.0),
    'hotd_hard': spec('Deadly Route. Lamps and candles in the mansion, cold cellar', (0.86, 0.80, 0.94), 1.35,
                      {'orange': FIRE, 'yellow': FIRE, 'red': LAVA, 'cyan': PULSE}, val=0.30, sat=0.40, need=1.0),
    'hotd_arena': spec('Mansion gardens arena. Lamps, burning sky', (0.84, 0.78, 0.96), 1.35,
                       {'orange': FIRE, 'yellow': FIRE}, val=0.32, sat=0.40, need=0.8, step=1000, fill=('orange',)),
    'jsrf_hard': spec('Highway Zero. Night: neon in green, violet and orange', (0.78, 0.76, 0.92), 1.5,
                      {'red': '', 'orange': '', 'yellow': '', 'green': PULSE, 'cyan': PULSE, 'violet': PULSE, 'pink': BEAT}, val=0.25, need=1.0),
    'bh_hard': spec('Lava Lair. The lava lights the rock from below', (0.82, 0.70, 0.70), 1.8,
                    {'red': LAVA, 'orange': LAVA, 'yellow': FIRE}, sat=0.70, val=0.45, height=60, need=1.0),
    # daylight with one dark or special stretch
    'bh_easy': spec('Icicle Valley. Clear day; crystals glow in the ice cave', (1.00, 1.00, 1.00), 1.3,
                    {'violet': PULSE, 'pink': PULSE, 'cyan': PULSE}, sat=0.25, val=0.35, need=1.0,
                    keep=lambda c: c[0] > 1500 and c[2] < 600, fill=('violet', 'cyan')),
    'sda_easy': spec('Sunshine Tour. Sunny streets; stage lights in the TV studio', (1.00, 1.00, 1.00), 1.5, NEON,
                     need=1.0, step=700, height=350, keep=lambda c: c[0] > 5600, fill=('pink', 'yellow', 'cyan')),
    'ssh_easy': spec('Ocean Ruin. Sunny; blue light moving under water', (1.00, 1.00, 1.00), 1.3,
                     {'cyan': PULSE, 'blue': PULSE}, sat=0.35, val=0.40, need=1.0, step=1200, radius=1300,
                     keep=lambda c: c[1] < -450, fill=('cyan', 'blue')),
    # Not here, on purpose: courses in open daylight, also with a torch hall (smb_medium) or a tunnel (jsrf_medium).
    # Tried 2026-12-23: no visible gain, or a slightly duller picture, at full cost.
}


def samples(d):
    pts, im, cur = [], None, None
    for l in open(os.path.join(d, 'log.txt'), errors='replace'):
        m = re.search(r'pick (\d+) \((\S+) (\S+)\): world (\S+) (\S+) (\S+), (\d+) away', l)
        if not m:
            continue
        f, x, y, away = int(m[1]), float(m[2]), float(m[3]), int(m[7])
        # not the HUD, the player's kart, the sky
        if (y < 0.35 and (x > 0.74 or x < 0.22)) or (y > 0.48 and (x < 0.34 or 0.36 < x < 0.64)) or not 120 < away < 1800:
            continue
        if f != cur:
            p = os.path.join(d, 'frame_%06d_gl.bmp' % f)
            cur, im = f, Image.open(p).convert('RGB') if os.path.exists(p) else None
        if im:
            r, g, b = im.getpixel((min(int(x * im.width), im.width - 1), min(int(y * im.height), im.height - 1)))
            h, s, v = colorsys.rgb_to_hsv(r / 255, g / 255, b / 255)
            pts.append((float(m[4]), float(m[5]), float(m[6]), h * 360, s, v))
    return pts


def in_hue(h, a, b):
    return a <= h < b if a < b else h >= a or h < b


def make(name, sdir, tdir):
    S = T[name]
    folder = next(d for d in os.listdir(tdir) if d.lower() == name)
    nav = track_tc.parse_tc(lz_decompress(open(os.path.join(tdir, folder, 'tc'), 'rb').read()))['nav']
    pts = [p for p in samples(os.path.join(sdir, name)) if p[4] >= S['sat'] and p[5] >= S['val']]
    hand = [[float(v) for v in l.split()[:4]] for l in S['hand']]
    out, stations, last = [], [], None
    for n in nav:
        c = [v / 4096.0 for v in n[:3]]
        if any(math.dist(c, s) < S['step'] for s in stations):
            continue
        stations.append(c)
        if any(math.dist(c, h[:3]) < 0.7 * h[3] for h in hand) or (S['keep'] and not S['keep'](c)):
            continue
        best = None
        for hue in S['pal']:
            a, b, col = HUES[hue]
            near = [(p[4] * p[5] * (1 - d / (1.2 * S['step'])), p) for p in pts if in_hue(p[3], a, b)
                    for d in [math.dist(c, p[:3])] if d < 1.2 * S['step']]
            w = sum(k for k, _ in near) * (0.6 if hue == last else 1.0)
            if near and w >= S['need'] / 3 and (best is None or w > best[0]):
                best = (w, hue, near)
        if not best and not S['fill']:
            continue
        if best:
            w, hue, near = best
        else:       # nothing glows here (or the lap never saw it): the next fill colour, over the road's edge
            hue = S['fill'][len(out) % len(S['fill'])]
            side, k = [v / 4096.0 for v in n[6:9]], (0.6 if len(out) & 1 else -0.6) * n[9]
            near = [(1.0, [c[i] + side[i] * k * 1.5 for i in range(3)])]
        # the brightest spot of that colour, then a third of the way back to the road
        near.sort(key=lambda t: -t[0])
        near = near[:max(3, len(near) // 3)]
        t = sum(k for k, _ in near)
        q = [sum(k * p[i] for k, p in near) / t for i in range(3)]
        q = [c[i] + (q[i] - c[i]) * 0.66 for i in range(3)]
        q[1] = max(q[1], c[1] + S['height'])
        d = math.dist(q, c)
        if d < 330:         # not right above the road: a hot spot there bleaches the karts
            q = [c[i] + (q[i] - c[i]) * 330 / max(d, 1.0) for i in range(3)]
        last = hue
        anim = S['pal'].get(hue, '')
        if anim.startswith(('pulse', 'beat')):
            anim += ' %d' % (len(out) * 37 % int(anim.split()[1]))
        elif anim:
            anim += ' %d' % (len(out) * 5 % 60)
        out.append('light %6.0f %5.0f %6.0f %5.0f   %.2f %.2f %.2f   %s' % (*q, S['radius'], *HUES[hue][2], anim))
    L = ['# %s.' % S['title'], '# Format: runtime/include/sasr/scene_light.h',
         'ambient %.2f %.2f %.2f' % S['ambient'], 'gain %.1f' % S['gain'], 'steps %d' % S['steps'], '']
    L += ['light ' + h for h in S['hand']] + [l.rstrip() for l in out]
    return '\n'.join(L) + '\n', len(out) + len(S['hand']), len(stations)


if __name__ == '__main__':
    sdir, tdir, odir = sys.argv[1:4]
    os.makedirs(odir, exist_ok=True)
    for name in sys.argv[4:]:
        text, n, st = make(name, sdir, tdir)
        with open(os.path.join(odir, name + '.txt'), 'w', newline='\n') as f:
            f.write(text)
        print('%-18s %3d lights at %3d places' % (name, n, st), {h: text.count(' %.2f %.2f %.2f ' % HUES[h][2]) for h in HUES if ' %.2f %.2f %.2f ' % HUES[h][2] in text})
