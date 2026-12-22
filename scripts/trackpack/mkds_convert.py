"""Build selectable SASR race packs from extracted Mario Kart DS and CTGP-DS archives."""
import argparse
import csv
import math
import struct
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mmkr_convert as m
from mmkr_convert import FX, add, sub, mul, dot, cross, norm
from nds_extract import lz_decompress

DONORS = Path(m.ROOT) / 'extract/donor'
NITRO = 'cross bank beach mansion desert town pinball ridge snow clock mario airship stadium garden koopa rainbow'
RETRO = ('mario_sfc momo_64 peach_agb luigi_gc donut_sfc frappe_64 koopa_agb baby_gc '
         'noko_sfc choco_64 luigi_agb kinoko_gc choco_sfc hyudoro_64 sky_agb yoshi_gc')
SLOTS = [6, 7, 8, 0, 1, 2, 3, 4, 5, *range(9, 24)]
BASE = 'ff_easy'
CANNON = 15
LOOP = 19
# TriggerLocator names of SASR's own StickyTrack zones, in order: 1 + 2 = first zone's start and end, ...
STICKY = [0x59a6f050, 0x9409e515, 0x65c78891, 0xc0edbedc, 0x82a4424a, 0xdd7177e3, 0xaf331b67, 0xe59f084e]
JUMP_TARGET = 1596161943     # JumpLauncher property: name of its JumpTarget
# Platforms that MKDS moves and the route needs: object id -> MapObj models. Placed at rest for now.
PLATFORMS = {0xCA: ['koopa_block'], 0xCB: ['gear_white'], 0xCC: ['bridge'], 0xD0: ['rotary_room'], 0xD1: ['rotary_bridge']}


def packs():
    yield 'mkds_nitro', [s + '_course' for s in NITRO.split()]
    yield 'mkds_retro', ['old_' + s for s in RETRO.split()]
    for start, end in [(0x37, 0x47), (0x47, 0x57), (0x57, 0x67), (0x67, 0x72), (0x78, 0x88)]:
        yield f'ctgp_{start:02x}', [f'{i:02X}' for i in range(start, end)]
    yield 'mkds_extra', 'test1_course test_circle dokan_course donkey_course luigi_course nokonoko_course wario_course old_mario_gc'.split()


def sections(data):
    header = struct.unpack_from('<H', data, 6)[0]
    offsets = [header + v for v, in struct.iter_unpack('<I', data[8:header])] + [len(data)]
    return {data[a:a+4]: data[a+8:b] for a, b in zip(offsets, offsets[1:])}


def xyz(data, offset=0):
    return mul(struct.unpack_from('<iii', data, offset), 1 / FX)


def collision(data, skip=(4, 10, 11, CANNON, 22)):
    a, b, c, end = struct.unpack_from('<4I', data)
    normals = [mul(v, 1 / FX) for v in struct.iter_unpack('<hhh', data[b:c+16 - (c+16-b) % 6])]
    # The stored prism offset is biased by -16 for one-based indices. Intersect each side plane with the face and opposite edge.
    for length, vertex, face, left, right, edge, attr in struct.iter_unpack('<i6H', data[c+16:end]):
        kind = (attr >> 8) & 31
        if kind in skip or not length:
            continue
        p = xyz(data, a + 12 * vertex)
        n = normals[face]
        u, v = cross(normals[left], n), cross(normals[right], n)
        du, dv = dot(u, normals[edge]), dot(v, normals[edge])
        if not du or not dv:
            continue
        q = add(p, mul(u, length / FX / du))
        r = add(p, mul(v, length / FX / dv))
        if dot(cross(sub(q, p), sub(r, p)), n) < 0:
            q, r = r, q
        yield (p, q, r), n, kind


def route(s):
    points = [xyz(s[b'EPOI'], i) for i in range(0, len(s[b'EPOI']), 24)]
    paths = list(struct.iter_unpack('<HH3B5x', s[b'EPAT']))
    # Follow the first complete cycle, backtracking over optional dead ends.
    def cycle(i, seen):
        if i == 0 and seen:
            return seen
        if i >= len(paths) or i in seen:
            return
        for j in paths[i][2:]:
            result = cycle(j, seen + [i])
            if result:
                return result
    order = cycle(0, [])
    if not order:
        raise ValueError('no closed EPAT route')
    line = [p for i in order for a, count in [paths[i][:2]] for p in points[a:a+count]]
    start = xyz(s[b'KTPS'])
    # Start at the grid, then follow the next endpoint of the closest segment.
    def distance(i):
        a, b = line[i-1], line[i]
        v = sub(b, a)
        t = max(0, min(1, dot(v, sub(start, a)) / (dot(v, v) or 1)))
        return math.dist(start, add(a, mul(v, t)))
    i = min(range(len(line)), key=distance)
    return [start] + line[i:] + line[:i]


def navigation(s, floors, scale, loops=()):
    line = route(s)
    gates = [tuple(x / FX for x in struct.unpack_from('<4i', s[b'CPOI'], i))
             for i in range(0, len(s[b'CPOI']), 36)]
    widths = [(((a+c)/2, (b+d)/2), math.hypot(a-c, b-d)) for a,b,c,d in gates]
    samples, last_up = [], (0, 1, 0)
    for p, q_end in zip(line, line[1:] + line[:1]):
        length = math.dist(p, q_end) * scale
        if length < 5:
            continue
        count = math.ceil(length / 240)
        for j in range(count):
            x,y,z = add(p, mul(sub(q_end, p), j/count))
            hits = [(h, normal) for tri, normal in floors if (h := m.height_at(tri, x, z)) is not None]
            up = (0, 1, 0)
            if hits:
                h, n = min(hits, key=lambda hit: abs(hit[0]-y))
                if abs(h-y) < 80:
                    y, up = h, n
            # In a loop the surface can be a wall or a ceiling: follow the nearest loop face that turns on from
            # the last one. SASR drives loops by the nav point's up vector.
            near = min(((math.dist(q, add(p, mul(sub(q_end, p), j/count))), q, n) for t, n in loops if dot(n, last_up) > 0.3
                        for q in [nearest_on(t, add(p, mul(sub(q_end, p), j/count)))]), default=None)
            if near and math.dist(near[1], add(p, mul(sub(q_end, p), j/count))) < 150:
                (x, y, z), up = near[1], near[2]
            last_up = up
            width = min(widths, key=lambda w: math.dist(w[0], (x,z)))[1] if widths else 300
            samples.append((mul((x,y,z), scale), up, min(900, max(240, round(width * scale)))))
    nav, dist = [], 0
    for i, (p, up, width) in enumerate(samples):
        side = norm(cross(sub(samples[(i+1) % len(samples)][0], p), up))
        if i:
            dist += math.dist(p, samples[i-1][0])
        nav.append((*(round(x * FX) for x in p + up + side), width, 0, 0, round(dist * FX)))
    return nav, [v[0] for v in samples]


def nearest_on(t, p):
    """Closest point of triangle t to p."""
    a, b, c = t
    ab, ac, ap = sub(b, a), sub(c, a), sub(p, a)
    n = cross(ab, ac)
    nn = dot(n, n)
    if nn:
        v, w = dot(cross(ap, ac), n) / nn, dot(cross(ab, ap), n) / nn
        if v >= 0 and w >= 0 and v + w <= 1:
            return add(a, add(mul(ab, v), mul(ac, w)))
    best = None
    for q, r in ((a, b), (b, c), (c, a)):
        d = sub(r, q)
        x = add(q, mul(d, max(0, min(1, dot(sub(p, q), d) / (dot(d, d) or 1)))))
        if best is None or math.dist(x, p) < math.dist(best, p):
            best = x
    return best


def path_middle(s, index):
    """Middle of moving-object path `index` (PATH -> POIT)."""
    at = 0
    for i, _, count in struct.iter_unpack('<BBH', s[b'PATH']):
        if i == index:
            pts = [xyz(s[b'POIT'], 20 * k) for k in range(at, at + count)]
            return mul((sum(p[0] for p in pts), sum(p[1] for p in pts), sum(p[2] for p in pts)), 1 / count)
        at += count


def placement(data, offset, pos=None):
    """OBJI entry -> function from object model space to NKM space (scale, then rotate x, y, z, then move)."""
    home, rot, size = (xyz(data, offset + k) for k in (0, 12, 24))
    pos = pos or home
    (cx, sx), (cy, sy), (cz, sz) = ((math.cos(math.radians(a)), math.sin(math.radians(a))) for a in rot)
    def put(v):
        x, y, z = (v[k] * size[k] for k in range(3))
        y, z = y*cx - z*sx, y*sx + z*cx
        x, z = x*cy + z*sy, z*cy - x*sy
        x, y = x*cz - y*sz, x*sz + y*cz
        return add((x, y, z), pos)
    return put


def platforms(folder, s):
    """The map objects the route drives over: [(model, textures, palettes, placement, file)]."""
    out = []
    for i in range(0, len(s[b'OBJI']), 60):
        kind, path = struct.unpack_from('<Hh', s[b'OBJI'], i+36)
        middle = path_middle(s, path) if kind == 0xCA else None      # sliding blocks: always over their middle
        for file in PLATFORMS.get(kind, ()):
            model = folder / 'MapObj' / (file + '.nsbmd')
            if model.exists():
                models, textures, palettes = m.nsbmd.load(model)
                out.append((models[0], textures, palettes, placement(s[b'OBJI'], i, middle), file))
    return out


def platform_floors(objects):
    """Up-facing triangles of the platforms, in NKM units, as collision faces."""
    for model, _, _, put, _ in objects:
        for _, me in m.sbc_material_order(model.render):
            for typ, vs in m.mesh_prims(model.meshes[me].dl, model.up_scale * 16, (1, 1), (0, 0, 0), (0, 0, 0)):
                p = [put(v[0]) for v in vs]
                if typ == 0: tris = [p[i:i+3] for i in range(0, len(p)-2, 3)]
                elif typ == 1: tris = [t for i in range(0, len(p)-3, 4) for t in (p[i:i+3], [p[i], p[i+2], p[i+3]])]
                else: tris = [p[i:i+3][::-1 if i & 1 else 1] for i in range(len(p)-2)]
                for t in tris:
                    c = cross(sub(t[1], t[0]), sub(t[2], t[0]))
                    n = norm(c)
                    if dot(c, c) > 1 and n[1] > 0.5:
                        yield tuple(t), n, 0


def cannons(s, data, line, floors):
    """[(launch point, landing point)] per KTPC. A JumpLauncher fires for racers within 500 units who are past the
    second nav point before it and higher than 10 below it, so it goes just under the last floor the route
    has before the cannon mouth."""
    faces = [t for t, _, _ in collision(data, [k for k in range(32) if k != CANNON])]
    if not faces:
        return []
    c = mul((sum(p[0] for t in faces for p in t), sum(p[1] for t in faces for p in t),
             sum(p[2] for t in faces for p in t)), 1 / (3 * len(faces)))
    i = min(range(len(line)), key=lambda i: math.dist(line[i], c))
    while i and not any((h := m.height_at(t, line[i][0], line[i][2])) is not None and abs(h - line[i][1]) < 10 for t, _ in floors):
        i -= 1
    return [(add(line[(i + 1) % len(line)][:1] + (line[i][1],) + line[(i + 1) % len(line)][2:], (0, -30, 0)), xyz(s[b'KTPC'], k))
            for k in range(0, len(s.get(b'KTPC', b'')), 28)]


def render(folder, scale, out, name, pkg, objects):
    models, textures, palettes = m.nsbmd.load(folder / 'course_model.nsbmd')
    model = models[0]
    tex = folder.with_name(folder.name.replace('.carc.d', 'Tex.carc.d'))
    if not textures:
        _, textures, palettes = m.nsbmd.load(tex / 'course_model.nsbtx')
    for colours in (256, 16):
        mats, images, pals = m.materials(model, textures, palettes, colours, solid=True)
        if sum(len(d) for _,_,d in images) <= 524288 and sum((len(d)+15)&~15 for _,d in pals) <= 131072:
            break
    else:
        raise ValueError('texture page overflow')
    if None in mats:
        raise ValueError('missing texture')
    batches = []
    done = {}
    for obj, otex, opal, put, file in objects:
        if file not in done:                    # textures once per model, under names of their own
            letter = chr(65 + len(done))
            done[file], oimages, opals = m.materials(obj, otex, opal, 16, solid=True)
            for mat in done[file]:
                mat['tex'], mat['pal'] = letter + mat['tex'][1:], letter + mat['pal'][1:]
            images += [(letter + n[1:], *rest) for n, *rest in oimages]
            pals += [(letter + n[1:], d) for n, d in opals]
        omats = done[file]
        for mi, me in m.sbc_material_order(obj.render):
            mat = omats[mi]
            prims = m.mesh_prims(obj.meshes[me].dl, obj.up_scale * 16, mat['tscale'], mat['dif'], mat['amb'])
            batches.append((mat, [(typ, [(mul(put(p), scale), st, c) for p, st, c in vs]) for typ, vs in prims]))
    for mi, me in m.sbc_material_order(model.render):
        mat = mats[mi]
        prims = m.mesh_prims(model.meshes[me].dl, model.up_scale * 16 * scale,
                             mat['tscale'], mat['dif'], mat['amb'])
        if prims:
            batches.append((mat, prims))
    chunks = [batches[i:i+60] for i in range(0, len(batches), 60)]
    for i, chunk in enumerate(chunks, 1):
        dl, remap, _, _ = m.write_tnd(chunk)
        (out / f't{i}d').write_bytes(m.tc_build.lz11_compress(dl))
        (out / f't{i}m').write_bytes(remap)
        pkg.extend([f'Track{i}\tTracks/{name}/t{i}d', f'Track{i}_remap\tTracks/{name}/t{i}m'])
    k = len(chunks)
    (out / 'se').write_bytes(struct.pack(f'<{k+2}I', k, *([2**k-1]*k), 0))
    (out / 'tt').write_bytes(m.tc_build.lz11_compress(m.write_tt(images, pals)))
    return colours


def entities(s, scale, nav, boosts, jumps):
    H = lambda text: m.track_en.sthash(text.encode())
    base, _ = m.track_en.parse((Path(m.xp_pack.FILES) / 'Tracks' / BASE / 'en').read_bytes())
    ents = [next(e for e in base if e['type'] == H('LevelProperties'))]
    m.set_props(ents[0], H, [('FogEnabled', 5, 0)])
    intro = next(e['props'][0] for e in base if e['type'] == H('ReplayCamera') and e['props'])
    def spawn(kind, p, props=None):
        ents.append(dict(type=H(kind), name=H(f'{kind}_{len(ents)}'), mode=-1,
                         pos=tuple(round(c * FX) for c in p), rot=(0,0,0), props=props or []))
    for i in range(0, len(s[b'OBJI']), 60):
        if struct.unpack_from('<H', s[b'OBJI'], i+36)[0] == 0x65:
            spawn('Pickup', mul(xyz(s[b'OBJI'], i), scale))
    items = len(ents)-1
    for p in boosts:
        spawn('BoostPad', p)
    for i, (start, end) in enumerate(jumps, 1):
        spawn('JumpLauncher', mul(start, scale), [(JUMP_TARGET, 6, f'JumpTarget{i}')])
        spawn('JumpTarget', mul(end, scale))
        ents[-1]['name'] = H(f'JumpTarget{i}')
    # Karts hold on to steep and upside-down track only between a pair of StickyTrack triggers.
    steep = [i for i, v in enumerate(nav) if v[4] < 0.5 * FX]
    runs = []
    for i in steep:
        if runs and i - runs[-1][1] <= 8:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    if len(runs) * 2 > len(STICKY):
        raise ValueError(f'{len(runs)} steep stretches')
    for k, (first, last) in enumerate(runs):
        for name, i in ((STICKY[2*k], first - 3), (STICKY[2*k+1], last + 4)):
            spawn('TriggerLocator', mul(nav[i % len(nav)][:3], 1/FX), [(H('Effect'), 4, H('StickyTrack'))])
            ents[-1]['name'] = name
    for i in range(12):
        v = nav[i*len(nav)//12]
        p = add(mul(v[:3], 1/FX), mul(v[6:9], v[9]*0.9/FX))
        spawn('ReplayCamera', add(p, (0,180,0)), [intro] if i%4 == 0 else [])
    return m.track_en.build(ents), items


def convert(job):
    mods, slot, source, name, scale = job
    rom = mods.name.split('_')[0]
    folder = DONORS / rom / 'data/Course' / (source + '.carc.d')
    s = sections((folder / 'course_map.nkm').read_bytes())
    kcl = (folder / 'course_collision.kcl').read_bytes()
    objects = platforms(folder, s)
    faces = list(collision(kcl)) + list(platform_floors(objects))
    floors = [(t,n) for t,n,k in faces if k not in (8,9,21) and n[1] > 0.3]
    nav, points = navigation(s, floors, scale, [(t, n) for t, n, k in faces if k == LOOP])
    tris, boosts = [], []
    for t, n, k in faces:
        if k in (7,18):
            p = mul(add(add(*t[:2]), t[2]), scale/3)
            if all(math.dist(p, b) > 150 for b in boosts):
                boosts.append(p)
        surf = 0x1FE if k in (8,9,21) else 0
        tri = [tuple(round(v*scale*FX) for v in p) for p in t]
        tris.append((*tri, surf, 0x4210, tuple(round(v*FX) for v in n)))
    raw = m.tc_build.build(tris, nav, [(0,len(nav))], [])
    tc = m.tc_build.lz11_compress(raw)
    if lz_decompress(tc) != raw:
        raise ValueError('collision compression')
    out = mods / 'Tracks' / name
    out.mkdir(parents=True, exist_ok=True)
    (out / 'tc').write_bytes(tc)
    pkg = [f'{key}\tTracks/{name}/{file}' for key,file in
           [('Track_texture','tt'), ('TrackCol','tc'), ('Entities','en'), ('Sections','se')]]
    colours = render(folder, scale, out, name, pkg, objects)
    pkg += m.write_sky(out, name, 0x7F0F)
    en, items = entities(s, scale, nav, boosts, cannons(s, kcl, [mul(p, 1/scale) for p in points], floors))
    (out / 'en').write_bytes(en)
    m.write_minimap(mods, name, BASE, points)
    (out / 'Track.pkg').write_bytes(('\r\n'.join(pkg)+'\r\n').encode())
    m.xp_pack.register(mods, name, BASE)
    return [mods.name, slot, source, name, len(tris), len(nav), items, len(boosts), colours]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--pack', choices=dict(packs()))
    parser.add_argument('--scale', type=float, default=1.6)
    parser.add_argument('--workers', type=int, default=4)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    errors = []
    with ProcessPoolExecutor(args.workers) as pool:
        for pack, courses in packs():
            if args.pack and args.pack != pack:
                continue
            mods = args.output / pack
            tasks = []
            for slot, source in zip(SLOTS, courses):
                name = ('ct_' + source.lower() if pack.startswith('ctgp') else 'mk_' + source.removesuffix('_course'))
                tasks.append((source, pool.submit(convert, (mods, slot, source, name, args.scale))))
            rows = []
            for source, task in tasks:
                try:
                    rows.append(task.result())
                    print(*rows[-1], flush=True)
                except Exception as exc:
                    errors.append((pack, source, str(exc)))
                    print('ERROR', *errors[-1], flush=True)
            if rows:
                old = m.xp_pack.set_slots(mods, {row[1]: row[3] for row in rows})
                with (args.output / (pack+'.csv')).open('w', newline='') as f:
                    writer = csv.writer(f)
                    writer.writerow('pack slot source expansion triangles nav pickups boosts colours replaces'.split())
                    writer.writerows(row + [old[row[1]]] for row in rows)
    if errors:
        raise SystemExit(f'{len(errors)} failed conversions')


if __name__ == '__main__':
    main()
