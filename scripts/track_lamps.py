"""Scene lighting: lights at everything that glows on a track (docs/SCENE_LIGHTING.md "Lamps").

  .venv/Scripts/python.exe scripts/track_lamps.py TRACK...|all [--write] [--tracks PACK/Tracks | --apk DIR]    (needs extract/files/Tracks)
GLOWS names the glowing textures of each track (found with scripts/glow_audit.py). Their surfaces are grouped into lamps,
one light each, written to data/lights/<track>.txt between two marker lines. The rest of a file stays, but a draft light
(scripts/scene_lights.py) gives way to the lamp of its colour nearest to it: it is kept as a "#- light" line. Can be repeated.
--apk DIR: the same for the official APK's course models (DIR = its unpacked tracks/*.sif), which have lamps in other places:
writes data/lights/apk_<track>.txt from the DS file's head and those of its lights that have a surface of their colour there.
"""
import fnmatch, math, os, re, struct, sys
from collections import defaultdict
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, 'analysis'), os.path.join(HERE, 'apkgfx')]
import glow_audit, track_tc     # noqa: E402
from track_en import sthash     # noqa: E402
from PIL import Image           # noqa: E402

OUT = os.path.join(os.path.dirname(HERE), 'data', 'lights')
BEGIN, END = '# lamps (scripts/track_lamps.py)', '# end of lamps'
MAX, HAND = 128, ('ff_easy', 'ff_medium', 'ff_hard')     # lights per file; files placed by hand
NEW = '# %s: open daylight, only its lamps shine.\n# Format: runtime/include/sasr/scene_light.h\nambient 1 1 1\ngain 1.2\nsteps 24\n\n'

AMBER, GOLD, RED, GREEN = (.90, .45, .08), (.95, .65, .15), (.95, .07, .03), (.08, .85, .12)
CYAN, BLUE, PALE, LAVA, VIOLET = (.05, .70, .80), (.10, .35, .95), (.80, .76, .66), (1.0, .28, .04), (.60, .12, 1.0)
JADE = (.08, .85, .35)
FIRE, BEAT, SLOW = 'flicker 6 0.72', 'beat 60 0.45', 'pulse 120 0.60'
# texture: (colour or None = the texture's own, radius, how far one light stands for its surroundings, animation)
candle, lantern, neon, bulbs = (AMBER, 420, 300, FIRE), (GOLD, 480, 300, FIRE), (None, 560, 420, SLOW), (GOLD, 480, 450, '')
strip, lava, slime = (None, 650, 800, ''), (LAVA, 1000, 800, 'pulse 170 0.75'), (GREEN, 560, 600, 'pulse 170 0.70')
window, lamp = (AMBER, 520, 500, ''), (PALE, 520, 400, '')
GLOWS = {
    'bh_hard': {'BHH_LAVA1': lava, 'BHH_LAVA2': lava, 'BHH_LAVA3': lava},
    'cp_easy': {'light': bulbs, 'CPDS_PBT24': bulbs, 'CPDS_PBT27': bulbs, 'CPDS_ACE': neon, 'CP_BOBLU': neon, 'CP_BONLI': bulbs,
                'CPDS_PBT09': neon, 'CPDS_PBT10': neon, 'CPDS_PBT12': strip, 'CPDS_PBT13': neon, 'CPDS_PBT32': neon,
                'CPDS_PBT38': neon, 'CPDS_PBT30': strip, 'CPDS_PBT41': strip, 'CPDS_DOT': neon},
    'cp_medium': {'CPDS_LGT': bulbs, 'CPDS_NULL': bulbs, 'CPDS_PBT45': neon, 'goldeg2': strip, 'goldedge': strip, 'greeneon': neon,
                  'whiteneon': strip, 'sign': bulbs, 'rounum': neon, 'rounum2': neon},
    'cp_hard': {'CPDS_BCRD': neon, 'CPDS_DOT': neon, 'CPDS_PBT24': bulbs, 'CPDS_PBT32': strip, 'CP_GLTL': strip, 'greeneon': neon,
                'sign': bulbs, 'whiteneon': strip},
    'ff_easy': {'glow': (GREEN, 700, 700, ''), 'hex': (GREEN, 800, 900, ''), 'holo2': (GREEN, 1500, 1500, 'flicker 7 0.80'),
                'red2': (RED, 700, 700, 'beat 90 0.15')},
    'ff_medium': {'glow': (GREEN, 800, 800, ''), 'lava': (AMBER, 1000, 800, 'pulse 170 0.75')},
    'ff_hard': {'blue': (CYAN, 700, 600, ''), 'lights': (CYAN, 700, 600, ''), 'glow': (GREEN, 700, 600, ''),
                'red2': (RED, 700, 700, 'beat 90 0.15'), 'redtop': (RED, 600, 600, 'beat 90 0.30')},
    'hotd_easy': {'HOD_GLOW': lantern, 'HOD_ARCH2': window, 'HOD_GOTHWIN': window, 'HOD_CHWL3': window},
    'hotd_medium': {'HOD_GLOW': lantern, 'HOTD_TRCH': candle, 'HOD_CNDLE': candle, 'HOD_FLOW': slime, 'aslime': slime},
    'hotd_hard': {'HOD_CNDLE': candle, 'HOD_GLOW': lantern, 'HOD_BUBS': (GREEN, 520, 350, 'pulse 120 0.60'),
                  'HOD_GLAS1': (CYAN, 520, 500, ''), 'HOD_GLAS2': (CYAN, 520, 500, ''), 'HOD_LABFL': (CYAN, 520, 400, ''),
                  'HOD_WINDW3': window},
    'hotd_arena': {'HOD_GLOW': (AMBER, 800, 300, FIRE), 'afire': (AMBER, 1000, 400, FIRE), 'WINDW2': (AMBER, 700, 600, '')},
    'jsrf_easy': {'JSRDS_LANT': candle, 'JSRDS_LOGSG': neon, 'JSRDS_NEO_*': neon, 'JSRDS_TN01': lamp, 'JSRDS_TUNL': lamp,
                  'JSRDS_SIG11': bulbs, 'JSRDS_TRAF1': (GREEN, 260, 300, '')},
    'jsrf_medium': {'JSRDS_LOGSG': neon, 'JSRDS_NEO_*': neon, 'JSRDS_TN01': lamp, 'JSRDS_SIG11': bulbs},
    'jsrf_hard': {'JSRDS_NEO_*': neon, 'JSR_NEO*': neon, 'achev': (VIOLET, 480, 400, SLOW), 'aglow': lamp, 'alantern': candle,
                  'alava': (GREEN, 700, 600, 'pulse 170 0.75'), 'alight': lamp, 'aneon': neon, 'aneon2': neon, 'asign': neon,
                  'JSRDS_AR02': (GOLD, 520, 600, '')},
    'sda_easy': {'light': lamp, 'alight': lamp, 'aled': (GREEN, 500, 300, 'pulse 60 0.5'), 'adisc': neon, 'aseg': neon,
                 'aexit': (GREEN, 420, 300, '')},
    'sda_medium': {'light': bulbs, 'SDA_LGHT': (None, 620, 600, BEAT)},
    'sda_hard': {'light': lamp, 'SDA_LGHT': (None, 620, 600, BEAT), 'SDA_LIGHTS': bulbs, 'SDA_LAMP': bulbs},
    'smb_medium': {'afire': candle},
    'ssh_medium': {'god': (PALE, 600, 400, '')},
    'ssh_hard': {'god': (PALE, 600, 400, '')},
    # Mario Kart DS pack (--tracks). The shapes of its moving objects (A0.., B0..) are only parked in the course.
    'mk_koopa': {'20nk_yo2': lava},
    'mk_old_koopa_agb': {'12KPyogan.1': lava, '10M_KPkabeA.1': candle},
    'mk_mansion': {'12nl_mansion_w': (AMBER, 700, 500, 'flicker 9 0.80')},
    'mk_old_hyudoro_64': {'09Mhyu_lamp1': lantern},
    'mk_pinball': {'03pin_WarpLine': (CYAN, 600, 700, SLOW), '06pin_arrow3': (BLUE, 560, 600, BEAT), '15pin_okujo1': neon,
                   '25waluigi_pnl': (VIOLET, 700, 500, SLOW)},
    'mk_rainbow': {'09nr_star': (GOLD, 600, 500, SLOW), '11nr_ya': (GOLD, 500, 500, BEAT)},
    'mk_clock': {'15nc_ya2': (RED, 520, 500, BEAT), '04nc_heri4': (GOLD, 480, 700, '')},
    'mk_stadium': {'08nt_den_01': (AMBER, 560, 500, BEAT)},
    'mk_old_kinoko_gc': {'11obg_comp023@20-60': (AMBER, 480, 400, ''), '11obg_comp023@100-140': (JADE, 480, 400, ''),
                         '09mh_roadto_o2@x62-118': (JADE, 520, 400, ''), '09mh_roadto_o2@x118-192': (AMBER, 480, 400, '')},
    'mk_mario': {'21Mmc_tunnel1': (GOLD, 480, 400, '')},
    'mk_ridge': {'05nr_128_256_c@0-64': (GOLD, 480, 450, '')},      # @: the texels that glow, rows or (x) columns; the rest is flowers
}
# The APK's models (--apk): textures are named as on the DS (any case) or else as here; None: does not glow there.
# APK_HEAD: mood lines of its own. keep (bright pixels): it has day skies over Turbine Loop's dark halls and Lava Lair; ambient:
# many of the DS track's signal lamps and torches are missing there.
APK_GLOWS = {
    'bh_hard': {'BHIP_LAVA': lava, 'BHIP_VOLAVA': lava, 'BHIP_LAVAED': lava, 'BHIP_LAVAED02': lava, 'BHIP_VOLCANO': lava},
    'ff_easy': {'FFIP_GLOW01': (GREEN, 700, 700, ''), 'HEX': (GREEN, 800, 900, ''), 'FFIP_EGGMANHOLO': (GREEN, 1500, 1500, 'flicker 7 0.80'),
                'FFIP_WINSUP': (GOLD, 800, 900, ''), 'FFIP_WIN': ((.35, .50, .70), 1000, 1300, ''),
                'FFIP_LIGHT02': ((.55, .45, .95), 600, 500, '')},
    'ff_hard': {'FFIP_COLLIGHT': (CYAN, 700, 600, ''), 'FFIP_ARC': ((.60, .40, 1.0), 900, 700, 'flicker 5 0.25')},
    'hotd_medium': {'HODIP_GLOW': lantern, 'HOD_SCNC': candle, 'HOD_ATWIN': window, 'HOD_WINDW3': window, 'HODIP_WATER': slime,
                    'HODIP_WATER2': slime},
    'hotd_hard': {'HODIP_GLOW': lantern, 'HOD_SCNC': candle, 'HOD_ATWIN': window},
    'hotd_arena': {'HODIP_GLOW': (AMBER, 800, 300, FIRE), 'HODIP_WINDOW1': (AMBER, 700, 600, '')},
    'jsrf_easy': {'JSRIP_NEONSTRIP': neon, 'JSRDS_TUNL': None},
}
APK_HEAD = {'ff_easy': ['ambient 0.62 0.61 0.80', 'keep 0.42 0.44 0.58'], 'bh_hard': ['ambient 0.92 0.78 0.76', 'keep 0.90 0.56 0.44']}
# Glowing textures of the pack's moving objects (*: any letters before the name): colour, reach, animation.
FLAME = (1.0, .42, .06)
OBJECTS = {
    '*mkd_burner_ok': (FLAME, 340, FIRE), '*mkd_bubble2': (FLAME, 420, FIRE), '*ef_flame': (FLAME, 420, FIRE),
    '*ef_puff': (FLAME, 300, FIRE), '*ef_spit': (FLAME, 360, FIRE), '*mkdm_fireball': (FLAME, 400, FIRE),
    '*ef_ember': (LAVA, 260, ''), '*mkf_lava_col_': (LAVA, 420, ''), '*ob_sun': ((1.0, .60, .15), 900, ''),
    '*nl_light2': (AMBER, 750, 'flicker 9 0.80'), '*flipper.*': (GREEN, 380, FIRE), '*ob_bound.*': (None, 380, BEAT),
}


def glows(track, tex, uv, size):
    """The entry of GLOWS a surface belongs to"""
    for k in GLOWS.get(track, {}):
        name, _, rows = k.partition('@')
        if not GLOWS[track][k]:
            continue
        if tex == name or name[-1] == '*' and tex.startswith(name[:-1]):
            axis = 0 if rows[:1] == 'x' else 1
            a, b = map(int, rows.lstrip('x').split('-')) if rows else (0, 1 << 20)
            if a <= uv[axis] % size[axis] < b:
                return k


def own_colour(im, lit, peak):
    """The colour of the texture's brightest third, more saturated: on the road a neon tube's white core counts for little."""
    px = sorted((p for p in im.convert('RGBA').resize((16, 16)).get_flattened_data() if p[3] > 60), key=lambda p: -max(p[:3]))
    px = px[:max(1, len(px) // 3)]
    c = [sum(p[i] for p in px) / len(px) * lit[i] for i in range(3)]
    top, low = max(c), min(c)
    return tuple(peak * max(0.03, (v - .85 * low) / max(1e-6, top - .85 * low)) for v in c)


def spread(q, step):
    """The middle of a surface; points all over it if it is a large one (a sea of lava)."""
    a, b, c, d = (*q, q[-1])[:4]
    n = min(24, max(1, math.ceil(max(math.dist(a, b), math.dist(c, d)) / step)))
    m = min(24, max(1, math.ceil(max(math.dist(b, c), math.dist(a, d)) / step)))
    if n * m == 1:
        return [[sum(v[i] for v in q) / len(q) for i in range(3)]]
    uv = [((i + .5) / n, (j + .5) / m) for i in range(n) for j in range(m)]
    return [[(a[i] * (1 - u) + b[i] * u) * (1 - v) + (d[i] * (1 - u) + c[i] * u) * v for i in range(3)] for u, v in uv]


def track_hash(name):
    return sthash(name.lower().encode('latin1'))


def like(a, b):
    return sum(x * y for x, y in zip(a, b)) / math.hypot(*a) / math.hypot(*b) > 0.90


def lamps(track, folder, loaded=None):
    im, chunks, props, _ = loaded or glow_audit.load(folder)
    nav = [[v / 4096 for v in p[:3]] for p in
           track_tc.parse_tc(glow_audit.read(os.path.join(glow_audit.TRACKS, folder, 'tc')))['nav']]
    use = defaultdict(list)
    for s in chunks + [s for p in props.values() for s in p[0]]:
        k = glows(track, s[0], s[5], im[s[0]].size if s[0] in im else (1, 1))
        if k:
            use[k, s[0]].append(s)
    miss = [k for k in GLOWS.get(track, {}) if not any(k == used for used, _ in use)]
    if miss and not loaded:
        print(track, 'textures not found:', miss)
    out = []
    for (key, tex), ss in sorted(use.items()):
        colour, radius, step, anim = GLOWS[track][key]
        groups = []
        for p, lit in ((p, s[3]) for s in ss for p in spread(s[2], step)):
            for g in groups:
                if math.dist(g[0], p) < step:
                    g[1].append(p); g[2].append(lit); break
            else:
                groups.append((p, [p], [lit]))
        for _, ps, lits in groups:
            p = [sum(q[c] for q in ps) / len(ps) for c in range(3)]
            # Tubes of one texture are tinted by their corners. Long strips: many in reach of each other.
            col = colour or own_colour(im[tex], [sum(l[c] for l in lits) / len(lits) for c in range(3)], .45 if step >= 800 else .85)
            road = min(nav, key=lambda q: math.dist(p, q))
            d = math.dist(p, road)
            if d > (1800 if track.endswith('arena') else 1.15 * radius):
                continue
            k = min(80, d / 3) / max(d, 1)      # off its wall, towards the road
            p = [a + (b - a) * k for a, b in zip(p, road)]
            if colour in (LAVA, GREEN) and radius >= 560 and p[1] < road[1] + 100:
                p[1] = min(road[1] + 100, p[1] + 500)       # lava and slime under the road: a glow over it, or only its underside is lit
            twin = next((o for o in out if like(o['col'], col) and math.dist(o['p'], p) < .6 * step), None)
            if not twin:
                out.append(dict(p=p, r=radius, col=col, anim=anim, tex=tex, d=d))
    return out


def objects(folder):
    """["object" lines]: a light for each glowing part of each piece"""
    d, out = os.path.join(glow_audit.TRACKS, folder), []
    for f in sorted(os.listdir(d)):
        if f[0] != 't' or f[-1] != 'd' or not f[1:-1].isdigit():
            continue
        raw = glow_audit.read(os.path.join(d, f))
        ps, objs = glow_audit.pieces(raw)
        if not ps:
            continue
        im = glow_audit.load(folder)[0]
        ss = glow_audit.surfaces(os.path.join(d, f), os.path.join(d, f[:-1] + 'm'))
        table = [struct.unpack_from('<2I', raw, 0x2C + 16 * i) for i in range(struct.unpack_from('<I', raw, 0x42C)[0])]
        size = {o[1]: max(abs(v) for v in o[5:14]) / 4096 for o in objs}      # a piece's units; a flip-book has its first one's
        for look, (colour, radius, anim) in OBJECTS.items():
            seen = {}
            for i, (a, b) in enumerate(ps):
                mine = [s for s in ss if a <= s[6] < b and fnmatch.fnmatchcase(s[0], look)]
                here = {h for h, at in table if a <= at < b}
                if not mine:
                    continue
                unit = size[max((k for k in size if k <= i), default=min(size))]
                groups = []
                for s in mine:
                    p = [sum(v[c] for v in s[2]) / len(s[2]) for c in range(3)]
                    for g in groups:
                        if math.dist(g[0], p) * unit < 150:
                            g[1].append(p); break
                    else:
                        groups.append((p, [p]))
                h = track_hash(mine[0][0])
                if h not in here:
                    print(folder, mine[0][0], 'hash not in the chunk')
                    continue
                nth = seen.get(h, 0); seen[h] = nth + 1
                col = colour or own_colour(im[mine[0][0]], mine[0][3], .85)
                for _, qs in groups:
                    p = [sum(q[c] for q in qs) / len(qs) for c in range(3)]
                    out.append('object %08X %d   %.4g %.4g %.4g   %d   %.2f %.2f %.2f%s   # %s' %
                               (h, nth, *p, radius, *col, '   %s %d' % (anim, len(out) * 7 % 60) if anim else '', mine[0][0]))
    if len(out) > 128:
        print(folder, 'too many object lights:', len(out))
    return out


def load_apk(models, folder):
    """As glow_audit.load, from the APK's model of a DS track (runtime/src/hle/hq_track.c names it); textures without .TGA"""
    import forest
    code = open(os.path.join(HERE, '..', 'runtime', 'src', 'hle', 'hq_track.c')).read()
    name = dict((a.lower(), b) for a, b in re.findall(r'\{ "(\w+)", "(\w+)" \}', code)).get(folder.lower())
    if not name:
        return None
    im, out = {}, []
    for f in (fo := forest.Forest(os.path.join(models, name + '.sif'))).forests:
        for tree in f['trees']:
            for w, b in zip(tree.world, tree.branches):
                for p in (p for _, m in b.meshes for p in m.prims):
                    t = p.material and p.material.textures and p.material.textures[0]
                    if not t:
                        continue
                    n, s = t.name.rsplit('.', 1)[0], p.stream
                    if n not in im:
                        im[n] = Image.frombytes('RGBA', (t.width, t.height), t.rgba(f['sig']))
                    pos = [[sum(w[r][c] * v[c] for c in range(3)) + w[r][3] for r in range(3)] for v in s.pos]
                    for i in range(0, len(p.indices) - 2, 3):
                        q = p.indices[i:i + 3]
                        col = [sum(s.col[k][c] for k in q) / 765 for c in range(3)] if s.col else [1, 1, 1]
                        uv = [sum(s.uv[k][c] for k in q) / 3 * (t.width, t.height)[c] for c in range(2)] if s.uv else [0, 0]
                        out.append((n, '', [pos[k] for k in q], col, 31, uv, 0))
    return im, out, {}, {}


def grounded(v, look, surfaces):
    """Is a good part of what a draft light reaches of its colour?"""
    own = all_ = 0
    for t, _, q, lit, *_ in surfaces:
        p = [sum(a[c] for a in q) / 3 for c in range(3)]
        if math.dist(p, v[:3]) > .9 * v[3]:
            continue
        u, w = ([a - b for a, b in zip(q[k], q[0])] for k in (1, 2))
        area = min(1e5, math.hypot(u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]))
        c = [a * b for a, b in zip(look[t], lit)]
        all_ += area
        if max(c) > .25 and min(c) < .75 * max(c) and like([x - .8 * min(c) for x in c], v[4:7]):
            own += area
    return own > .10 * all_


def run_apk(track, folder, write, models):
    path = os.path.join(OUT, track + '.txt')
    loaded = load_apk(models, folder)
    if not loaded or not os.path.exists(path):
        return
    have = {k.lower(): v for k, v in GLOWS.get(track, {}).items()} | {k.lower(): v for k, v in APK_GLOWS.get(track, {}).items()}
    GLOWS[track] = {t: v for t in loaded[0] for k, v in have.items() if fnmatch.fnmatchcase(t.lower(), k)}
    look = {}
    for t, i in loaded[0].items():
        px = [p for p in i.resize((8, 8)).get_flattened_data() if p[3] > 60] or [(0, 0, 0, 0)]
        look[t] = [sum(p[c] for p in px) / len(px) / 255 for c in range(3)]
    text = open(path).read()
    if BEGIN in text:
        text = text[:text.index(BEGIN)]
    head = [l for l in text.splitlines() if l and not l.startswith(('light', '#-', '# '))]
    own = APK_HEAD.get(track, [])
    head = [l for l in head if l.split()[0] not in [o.split()[0] for o in own]] + own
    first = next(l for l in text.splitlines() if l.startswith('#'))
    drafts, new = [], lamps(track, folder, loaded)
    for l in text.replace('#- light', 'light').splitlines():
        if l.startswith('light'):
            v = list(map(float, l.split()[1:8]))
            heirs = [o for o in new if math.dist(v[:3], o['p']) < 700 and like(v[4:], o['col'])]
            pad = track in HAND and like(v[4:], (.70, .15, 1.10))          # boost pads: the game's, on any model
            if heirs:
                heir = min(heirs, key=lambda o: math.dist(v[:3], o['p']))
                heir['r'] = max(heir['r'], .85 * v[3])
            elif pad or grounded(v, look, loaded[1]):
                drafts.append(l)
    lost = len([l for l in text.splitlines() if l.startswith(('light', '#- light'))]) - len(drafts)
    new = sorted(new, key=lambda o: o['d'] / o['r'])[:MAX - len(drafts)]
    new.sort(key=lambda o: (o['tex'], o['p']))
    per = defaultdict(int)
    for o in new:
        per[o['tex']] += 1
    print(f"apk_{track}: {len(new)} lamps ({' '.join('%s %d' % x for x in per.items())}), {len(drafts)} of the DS file's lights stay, {lost} go")
    if write and (new or lost or own):                                       # else the DS file does
        with open(os.path.join(OUT, 'apk_%s.txt' % track), 'w', newline='\n') as f:
            f.write(first + "\n# The official APK's model of it. Made by scripts/track_lamps.py --apk: change that, not this.\n")
            f.write('\n'.join(head) + '\n\n# from the DS file\n' + '\n'.join(drafts) + '\n')
            tex = None
            for i, o in enumerate(new):
                if o['tex'] != tex:
                    tex = o['tex']; f.write('# %s\n' % tex)
                period = o['anim'].split()[1] if o['anim'] else 0
                f.write('light %6.0f %6.0f %6.0f %5d   %.2f %.2f %.2f%s\n' % (*o['p'], o['r'], *o['col'],
                        '   %s %d' % (o['anim'], i * 37 % int(period)) if o['anim'] else ''))


def run(track, folder, write):
    path = os.path.join(OUT, track + '.txt')
    text = open(path).read() if os.path.exists(path) else NEW % folder
    if BEGIN in text:
        text = text[:text.index(BEGIN)] + text[text.index(END) + len(END) + 1:]
    lines, new, gone = text.replace('#- light', 'light').splitlines(), lamps(track, folder), 0
    kept = []
    for i, l in enumerate(lines):
        if not l.startswith('light'):
            continue
        v = list(map(float, l.split()[1:8]))
        heirs = [o for o in new if math.dist(v[:3], o['p']) < 700 and like(v[4:], o['col'])]
        if track not in HAND and heirs:
            heir = min(heirs, key=lambda o: math.dist(v[:3], o['p']))
            heir['r'] = max(heir['r'], .85 * v[3])      # and takes over its reach
            lines[i] = '#- ' + l; gone += 1
        else:
            kept.append(v)
    before = len(new)
    new = [o for o in new if not any(math.dist(v[:3], o['p']) < 450 and like(v[4:], o['col']) for v in kept)]
    new = sorted(new, key=lambda o: o['d'] / o['r'])[:MAX - len(kept)]
    new.sort(key=lambda o: (o['tex'], o['p']))
    per = defaultdict(int)
    for o in new:
        per[o['tex']] += 1
    moving = objects(folder)
    if track not in GLOWS and not moving:
        return
    print(f"{track}: {len(moving)} on objects, {before} lamps, {len(new)} new lights ({' '.join('%s %d' % x for x in per.items())}), {gone} drafts replaced, {len(kept)} stay")
    if write:
        with open(path, 'w', newline='\n') as f:
            f.write('\n'.join(lines).rstrip('\n') + '\n\n' + BEGIN + '\n')
            tex = None
            for i, o in enumerate(new):
                if o['tex'] != tex:
                    tex = o['tex']; f.write('# %s\n' % tex)
                period = o['anim'].split()[1] if o['anim'] else 0
                f.write('light %6.0f %6.0f %6.0f %5d   %.2f %.2f %.2f%s\n' % (*o['p'], o['r'], *o['col'],
                        '   %s %d' % (o['anim'], i * 37 % int(period)) if o['anim'] else ''))
            for l in moving:
                f.write(l + '\n')
            f.write(END + '\n')


if __name__ == '__main__':
    args = glow_audit.options(sys.argv)
    models = args.pop(args.index('--apk') + 1) if '--apk' in args else None
    folders = {n.lower(): n for n in os.listdir(glow_audit.TRACKS)
               if os.path.exists(os.path.join(glow_audit.TRACKS, n, 'tc'))}
    want = [a.lower() for a in args[1:] if a[0] != '-']
    for t in (sorted(folders) if want == ['all'] else want):
        if models:
            run_apk(t, folders[t], '--write' in sys.argv, models)
        else:
            run(t, folders[t], '--write' in sys.argv)
