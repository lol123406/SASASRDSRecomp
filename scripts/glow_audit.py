"""Scene lighting: what glows on a track? (docs/SCENE_LIGHTING.md "Lamps")

  .venv/Scripts/python.exe scripts/glow_audit.py OUT_DIR TRACK... [--tracks DIR]     (all = every DS track; needs extract/files/Tracks)
--tracks: a pack's Tracks folder.
OUT_DIR/<track>.png = its textures by name, the brightest first (lit: times the baked colours of the surfaces that use it).
load(track) = textures and surfaces, for scripts/track_lamps.py.
"""
import os, struct, sys
from collections import defaultdict
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path[:0] = [os.path.join(HERE, d) for d in ('analysis', 'trackpack', 'research')]
import dstex, gxdl                        # noqa: E402
from nds_extract import lz_decompress     # noqa: E402

TRACKS = os.path.join(ROOT, 'extract', 'files', 'Tracks')


def options(argv):
    """argv without --tracks DIR (the Tracks folder of a pack, instead of the game's)"""
    global TRACKS
    if '--tracks' in argv:
        i = argv.index('--tracks')
        TRACKS = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    return argv


def read(p):
    d = open(p, 'rb').read()
    return lz_decompress(d) if d[0] == 0x11 else d


def bank(d):
    """{name: (format, w, h, param, data)}, {palette name: data}"""
    nt, np_ = struct.unpack_from('<II', d, 4)
    o, tex, pal = 20, {}, {}
    for i in range(nt + np_):
        name = d[o:o + 16].split(b'\0')[0].decode('latin1')
        size, param = struct.unpack_from('<II', d, o + 16)
        data = d[o + 24:o + 24 + size]
        o += 24 + size
        if i < nt:
            tex[name] = (param >> 26 & 7, 8 << (param >> 20 & 7), 8 << (param >> 23 & 7), param, data)
        else:
            pal[name] = data
    return tex, pal


def surfaces(dl_file, map_file):
    """[(texture, palette, [xyz world], mean baked colour 0..1, alpha 0..31, [u, v] of its middle in texels, place in the list)]"""
    raw, mp = read(dl_file), read(map_file)
    names = {}
    for i in range(0, len(mp) // 48 * 48, 48):
        names[struct.unpack_from('<I', mp, i + 20)[0]] = (mp[i:i + 16].split(b'\0')[0].decode('latin1'),
                                                          mp[i + 24:i + 40].split(b'\0')[0].decode('latin1'))
    k = (1 << struct.unpack_from('<I', raw, 4)[0]) / 4096.0
    size = struct.unpack_from('<I', raw, 0x4B8)[0]
    cmds = gxdl.decode(raw[0x4BC:0x4BC + size])
    pos = iter(gxdl.vertices(cmds))
    out, kind, run, tex, attr, pend, col = [], None, [], ('?', '?'), 31 << 16, 31 << 16, (1, 1, 1)
    # Props carry the rest pose of their nodes as matrix commands (position matrix: modes 1 and 2; 3 = texture).
    ONE = [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0]
    M, stack, mode, uv, begun = ONE, {}, 2, (0, 0), 0

    def place(v):
        return tuple(sum(v[r] * M[3 * r + c] for r in range(3)) + M[9 + c] * 4096 * k for c in range(3))

    def flush():
        n = {0: 3, 1: 4, 2: 3, 3: 4}.get(kind, 0)
        if n:
            for i in range(0, len(run) - n + 1, {0: 3, 1: 4, 2: 1, 3: 2}[kind]):
                q = run[i:i + n]
                out.append((*tex, [v[0] for v in q], [sum(v[1][c] for v in q) / n for c in range(3)], attr >> 16 & 31,
                            [sum(v[2][c] for v in q) / n for c in range(2)], begun))
    for _, c, o, p in cmds:
        if c == 0x2A:
            tex = names.get(o, ('?', '?'))
        elif c == 0x29:
            pend = p[0]
        elif c == 0x20:
            col = [(p[0] >> s & 31) / 31 for s in (0, 5, 10)]
        elif c == 0x22:
            uv = tuple((((p[0] >> s & 0xFFFF) ^ 0x8000) - 0x8000) / 16 for s in (0, 16))
        elif c == 0x10:
            mode = p[0] & 3
        elif c == 0x13 and mode != 3:
            stack[p[0] & 31] = M
        elif c == 0x14 and mode != 3:
            M = stack.get(p[0] & 31, ONE)
        elif c == 0x15 and mode != 3:
            M = ONE
        elif c == 0x19 and mode != 3:
            a = [((v ^ 0x80000000) - 0x80000000) / 4096 for v in p[:12]]
            M = [sum(a[3 * r + i] * M[3 * i + c] for i in range(3)) + (M[9 + c] if r == 3 else 0)
                 for r in range(4) for c in range(3)]
        elif c == 0x1B and mode != 3:
            M = [M[3 * r + c] * p[r] / 4096 if r < 3 else M[9 + c] for r in range(4) for c in range(3)]
        elif c == 0x40:
            flush(); run, kind, attr, begun = [], p[0] & 3, pend, o
        elif c == 0x41:
            flush(); run, kind = [], None
        elif 0x23 <= c <= 0x28:
            run.append((place([v * k for v in next(pos)]), col, uv))
    flush()
    return out


def pieces(raw):
    """The moving objects of a pack track's chunk (runtime/src/hle/track_objects.c): pieces [(from, to)], objects [44 words]"""
    if raw[0x41C:0x420] != b'TOB4':
        return [], []
    t = 0x4BC + struct.unpack_from('<I', raw, 0x420)[0]
    np_, no = struct.unpack_from('<2I', raw, t + 8)
    return ([struct.unpack_from('<2I', raw, t + 16 + 8 * i) for i in range(np_)],
            [struct.unpack_from('<44i', raw, t + 16 + 8 * np_ + 176 * i) for i in range(no)])


def placed(raw, s):
    """The surfaces of such a chunk where its standing objects (still, card, swaying) are, not where the shapes are parked"""
    ps, objs = pieces(raw)
    if not ps:
        return s
    out = []
    for o in objs:
        if o[0] in (0, 1, 3) and 0 <= o[1] < len(ps):
            a, b = ps[o[1]]
            for t, p, q, *more, at in s:
                if a <= at < b:
                    out.append((t, p, [[sum(v[r] * o[5 + 3 * r + c] for r in range(3)) / 4096 + o[2 + c] / 4096 for c in range(3)]
                                       for v in q], *more, at))
    return out


def load(track):
    """images {texture: RGBA picture}, chunks [surface], props {file: ([surface], sphere centre and radius, nodes)}"""
    d = os.path.join(TRACKS, track)
    tex, pal = bank(read(os.path.join(d, 'tt')))
    chunks, props, used = [], {}, {}
    for f in sorted(os.listdir(d)):
        if f[-1] != 'd' or f[0] not in 'tp' or not f[1:-1].isdigit():
            continue
        s = surfaces(os.path.join(d, f), os.path.join(d, f[:-1] + 'm'))
        if f[0] == 't':
            chunks += placed(read(os.path.join(d, f)), s)
        else:
            raw = read(os.path.join(d, f))
            s = [(t, p, [[8 * x for x in v] for v in q], *more) for t, p, q, *more in s]      # props are stored at 1/8
            props[f[:-1]] = (s, [v / 512.0 for v in struct.unpack_from('<4i', raw, 0x1C)], struct.unpack_from('<I', raw, 8)[0])
        for t, p, *_ in s:
            used[t] = p
    im = {}
    for t, p in used.items():
        if t in tex:
            f, w, h, param, data = tex[t]
            try:
                im[t] = dstex.decode(f, w, h, data, pal.get(p, b''), color0=bool(param >> 29 & 1))
            except Exception as e:                                                      # noqa: BLE001
                print(track, t, 'not decoded:', e)
    return im, chunks, props, {t: tex[t][0] for t in used if t in tex}


def sheet(track, out):
    im, chunks, props, fmt = load(track)
    use = defaultdict(list)
    for s in chunks:
        use[s[0]].append(('', s))
    for f, (ss, _, _) in props.items():
        for s in ss:
            use[s[0]].append((f, s))
    rows = []
    for t, i in im.items():
        px = [p for p in i.convert('RGBA').resize((16, 16)).get_flattened_data() if p[3] > 60] or [(0, 0, 0, 0)]
        lit = [sum(s[3][c] for _, s in use[t]) / len(use[t]) for c in range(3)]
        mean = [sum(p[c] for p in px) / len(px) * lit[c] for c in range(3)]
        rows.append((max(mean), t, i, lit))
    rows.sort(key=lambda r: -r[0])
    W, C, H = 12, 150, 128
    S = Image.new('RGB', (W * C, (len(rows) + W - 1) // W * H), (40, 40, 60))
    D = ImageDraw.Draw(S)
    for n, (v, t, i, lit) in enumerate(rows):
        x, y = n % W * C, n // W * H
        i = i.resize((max(1, i.width * 84 // max(i.size)), max(1, i.height * 84 // max(i.size))))
        S.paste(Image.new('RGB', i.size, (90, 0, 90)), (x + 2, y + 2)); S.paste(i, (x + 2, y + 2), i)
        D.rectangle((x + 92, y + 2, x + 120, y + 30), fill=tuple(int(255 * c) for c in lit))
        fs = sorted({f for f, _ in use[t]})
        D.text((x + 2, y + 88), t, fill=(255, 255, 255))
        D.text((x + 2, y + 99), 'f%d n%d v%d' % (fmt[t], len(use[t]), v), fill=(180, 220, 180))
        D.text((x + 2, y + 110), ' '.join(f or 'track' for f in fs)[:24], fill=(220, 200, 140))
    S.save(os.path.join(out, track.lower() + '.png'))
    print(track, len(rows), 'textures;', ' '.join('%s@%.0f,%.0f,%.0f r%.0f n%d' % (f, *p[1], p[2]) for f, p in list(props.items())[:6]))


if __name__ == '__main__':
    args = options(sys.argv)
    os.makedirs(args[1], exist_ok=True)
    skip = ('common', 'testtrack', 'phystest')
    for tr in ([t for t in sorted(os.listdir(TRACKS)) if t.lower() not in skip] if args[2] == 'all' else args[2:]):
        sheet(tr, args[1])
