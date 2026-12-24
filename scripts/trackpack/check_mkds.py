"""Audit generated Mario Kart race packs without launching the game."""
import argparse
import collections
import csv
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkds_convert as mk
import sdat
import track_tc
import track_en
from nds_extract import lz_decompress

SONGS = {}                  # pack folder -> names in its sound archive


def check_anim(dl, table, name):
    """The table of animated textures behind a display list (mkds_anim.write_table)."""
    if not table:
        return
    magic, slides, swaps = struct.unpack_from('<3I', table)
    assert magic == mk.mkds_anim.MAGIC, name
    params = {o: cmd for _, cmd, o, p in mk.m.gxdl.decode(dl) if p}
    pos = 12
    for _ in range(slides):
        dst, frames, n = struct.unpack_from('<3I', table, pos)
        keys = [struct.unpack_from('<I2i', table, pos + 12 + 12 * k) for k in range(n)]
        assert params[dst - 36] == 0x17 and keys[0][0] == 0 and keys[-1][0] == frames - 1, name
        assert all(a[0] < b[0] for a, b in zip(keys, keys[1:])), name
        pos += 12 + 12 * n
    for _ in range(swaps):
        tex, pal, frames, n = struct.unpack_from('<4I', table, pos)
        keys = [struct.unpack_from('<3I', table, pos + 16 + 12 * k) for k in range(n)]
        assert all(params[t] == 0x2A and params[p] == 0x2B for t, p in [(tex, pal)] + [k[1:] for k in keys]), name
        assert keys[0][0] == 0 and all(a[0] < b[0] for a, b in zip(keys, keys[1:])) and keys[-1][0] < frames, name
        pos += 16 + 12 * n
    if table[pos:pos + 4] == struct.pack('<I', mk.mkds_anim.ENV_MAGIC):
        envs = struct.unpack_from('<I', table, pos + 4)[0]
        assert envs, name
        for k in range(envs):
            dst, w, h, _, _, frames = struct.unpack_from('<6I', table, pos + 8 + 24 * k)
            assert params[dst] == 0x17 and w in (8, 16, 32, 64, 128, 256) and h in (8, 16, 32, 64, 128, 256) and frames, name
        pos += 8 + 24 * envs
    if table[pos:pos + 4] == struct.pack('<I', mk.mkds_anim.TURN_MAGIC):
        turns, pos = struct.unpack_from('<I', table, pos + 4)[0], pos + 8
        assert turns, name
        for _ in range(turns):
            dst, frames = struct.unpack_from('<2I', table, pos)
            assert params[dst] == 0x17 and frames, name
            pos += 8 + 24 * frames
    assert pos == len(table), name


def check_objects(data, name):
    """The chunk of map objects (mkds_objects.write): empty room, pieces that are whole lists, placements, motions."""
    mo = mk.mkds_objects
    length = struct.unpack_from('<I', data, 0x4B8)[0]
    dl, table = data[0x4BC:0x4BC + length], data[0x4BC + length:]
    magic, room, npiece, nobj = struct.unpack_from('<4I', table)
    assert magic == mo.MAGIC and struct.unpack_from('<I', data, mo.MARK + 4)[0] == length, name
    tracks = 16 + 8 * npiece + mo.OBJECT * nobj
    assert not any(dl[:room]) and len(table) >= tracks and 0 < nobj <= mo.MOST, name
    pieces = list(struct.iter_unpack('<2I', table[16:16 + 8 * npiece]))
    for a, e in pieces:
        assert room <= a < e <= length and a % 4 == e % 4 == 0, name
        cmds = [cmd for _, cmd, _, _ in mk.m.gxdl.decode(dl[a:e])]
        assert cmds[0] == 0x2A and cmds.count(0x40) == cmds.count(0x41) > 0, name
    used, ends, starts, floors, motions = 0, {tracks}, set(), [], []
    for i in range(nobj):
        at = 16 + 8 * npiece + mo.OBJECT * i
        behaviour, piece = struct.unpack_from('<2I', table, at)
        track, phase, hit, *_, owner = struct.unpack_from('<3I4iI', table, at + 80)
        assert behaviour <= mo.BOXES and (piece < npiece or piece == 0xFFFF) and owner <= i, name
        assert hit & 15 <= mo.BOX and (hit >> 4 & 15) <= mo.CRUSH and hit >> 8 <= mo.WOBBLE, name
        used += pieces[piece][1] - pieces[piece][0] + 60 if piece < npiece else 0
        ride, *_, first, n, corners = struct.unpack_from('<I3i3I', table, at + 120)
        assert ride <= mo.PLATE and (not n or tracks <= corners <= len(table) - 36 * n), name
        if n:
            ends.add(corners + 36 * n)
            floors += [range(first, first + n)]
        motions.append(struct.unpack_from('<I', table, track)[0] if track else 0)
        if track:
            steps, step, count, _ = struct.unpack_from('<4I', table, track)
            starts.add(track)
            assert phase < steps and count == -(-steps // step), name
            ends.add(track + 16 + 24 * count)
    assert used <= room and max(ends) == len(table) and starts <= ends, name
    return floors, motions


def check_sounds(mods, name, objects):
    """The cues of a track (mkds_sounds.table_of) and that the pack has their clips."""
    ms = mk.mkds_sounds
    data = (mods / 'Audio/mk_objects.snd').read_bytes()
    clips = {c[0] for c in struct.iter_unpack('<IIIiIf', data[8:8 + 24 * struct.unpack_from('<I', data, 4)[0]])}
    d = (mods / 'Expansions' / (name + '.snd')).read_bytes()
    n = struct.unpack_from('<I', d, 4)[0]
    values = struct.unpack(f'<{(len(d) - 8 - 28 * n) // 4}i', d[8 + 28 * n:])
    assert d[:4] == b'MKSC' and n <= 256, name
    for how, thing, clip, falloff, flags, first, count in struct.iter_unpack('<7I', d[8:8 + 28 * n]):
        v = values[first:first + count]
        assert clip in clips and falloff <= 5 and flags < 8 and len(v) == count, name
        if how == ms.AMBIENT:
            assert count == 3, name
            continue
        assert thing < len(objects) and all(a < b for a, b in zip(v, v[1:])), name
        if how == ms.LOOP:
            assert count % 2 == 0 and v[-1] <= max(objects[thing], 1), name
        if how == ms.SHOT:
            assert count and v[-1] < max(objects[thing], 1), name


def check(mods, row):
    name = row['expansion']
    folder = mods / 'Tracks' / name
    assert (mods / 'Expansions' / (name + '.trk')).is_file()
    assert (mods / 'Audio/tracks' / (name + '.xml')).is_file()
    assert (mods / 'BG' / name / 'Map.info').stat().st_size == 20
    for line in (folder / 'Track.pkg').read_text().splitlines():
        key, path = line.split()
        assert (mods / path).stat().st_size, (name, key)
    raw = lz_decompress((folder / 'tc').read_bytes())
    tc = track_tc.parse_tc(raw)
    assert track_tc.build_tc(tc) == raw
    assert len(tc['tris']) == int(row['triangles'])
    assert len(tc['nav']) == int(row['nav']) >= 3
    assert tc['routes'] == [(0, len(tc['nav']))]
    assert all(a[-1] < b[-1] for a, b in zip(tc['nav'], tc['nav'][1:])), name
    en = (folder / 'en').read_bytes()
    entities, _ = track_en.parse(en)
    assert track_en.build(entities) == en
    assert sum(e['type'] == track_en.sthash(b'Pickup') for e in entities) == int(row['pickups'])
    assert sum(e['type'] == track_en.sthash(b'ReplayCamera') for e in entities) == mk.mkds_cams.COUNT
    pad = (mods / 'Expansions' / (name + '.pad')).read_bytes()
    assert struct.unpack_from('<I', pad)[0] == int(row['boosts']) == (len(pad) - 4) // 44
    gnd = (mods / 'Expansions' / (name + '.gnd')).read_bytes()
    sorts = [struct.unpack_from('<2f2I', gnd, o) for o in range(8, len(gnd), 16)]
    assert gnd[:4] == b'GRND' and struct.unpack_from('<I', gnd, 4)[0] == len(sorts) <= 16 and sorts[0] == (1, 1, 0, 0), name
    assert all(0 < v <= 1 and 0 < g <= 1 and (n == 0 or n in mk.mkds_sounds.LOOPS) and d < 9 for v, g, n, d in sorts), name
    trk = dict(line.split(' ', 1) for line in (mods / 'Expansions' / (name + '.trk')).read_text().splitlines() if line[0] != '#')
    assert trk['music'].split()[0] in SONGS[mods], (name, trk['music'])
    fog = bytes.fromhex(trk.get('fog', ''))
    assert len(fog) in (0, 32) and list(fog) == sorted(fog) and max(fog, default=0) < 128, (name, 'fog')
    tt = lz_decompress((folder / 'tt').read_bytes())
    magic, nt, np, page = struct.unpack_from('<4I', tt)
    assert magic == 0xE1000001 and page == mk.m.XTEX_MAGIC and nt == np > 0
    pos, names = 20, set()
    for _ in range(nt + np):
        names.add(tt[pos:pos+16])
        pos += 24 + struct.unpack_from('<I', tt, pos+16)[0]
    assert pos == len(tt) and len(names) == nt + np, name
    motions = []
    masks, _ = track_tc.parse_se((folder / 'se').read_bytes())
    assert masks and all(mask == (1 << len(masks))-1 for mask in masks)
    for i in range(1, len(masks)+1):
        data = lz_decompress((folder / f't{i}d').read_bytes())
        length = struct.unpack_from('<I', data, 0x4b8)[0]
        if struct.unpack_from('<I', data, mk.mkds_objects.MARK)[0] == mk.mkds_objects.MAGIC:
            assert i == len(masks), name
            uses = collections.Counter(v for t in tc['tris'] for v in t[:3])
            floors, motions = check_objects(data, name)
            for k in (k for floor in floors for k in floor):     # the port rewrites their vectors
                assert k < len(tc['tris']) and all(uses[v] == 1 for v in tc['tris'][k][:3]), name
        else:
            check_anim(data[0x4bc:0x4bc+length], data[0x4bc+length:], name)
        for texture, cmd, param in struct.iter_unpack('<16sII', (folder / f't{i}m').read_bytes()):
            assert texture in names and cmd < length and param < length, name
    check_sounds(mods, name, motions)


def check_menu(mods, tracks):
    def entry(path):
        return dict(line.split(' ', 1) for line in path.read_text().splitlines() if line[0] != '#')

    def picture(name, texels):
        base = mods / mk.mkds_menu.PORT / name
        assert len(lz_decompress(base.with_suffix('.ntft').read_bytes())) == texels, name
        assert base.with_suffix('.ntfp').stat().st_size, name

    cups = sorted((entry(p) for p in (mods / 'Expansions').glob('*.cup')), key=lambda c: int(c['order']))
    placed = [t for c in cups for t in c['tracks'].split()]
    assert placed == tracks[:len(placed)] and len(tracks) - len(placed) in (0, 3)
    for c in cups:
        assert 0 < len(c['title']) < 48
        picture('GPCup_' + c['picture'], 64 * 64)
        picture('Topboximg_grandprix_' + c['picture'], 256 * 128)
    for t in tracks:
        e = entry(mods / 'Expansions' / (t + '.trk'))
        assert 0 < len(e['title']) < 48
        picture('Track_' + e['picture'], 256 * 128)
        picture('TrackIcon_' + e['picture'], 32 * 32)
        picture('TrackLogo_' + e['logo'], 128 * 64)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    root = parser.parse_args().output
    total = 0
    for pack, courses in mk.packs():
        with (root / (pack + '.csv')).open(newline='') as f:
            rows = list(csv.DictReader(f))
        assert [r['source'] for r in rows] == courses
        if pack in ('mkds', 'ctgp'):
            check_menu(root / pack, [r['expansion'] for r in rows])
        archive = sdat.Sdat((root / pack / 'Audio/ssr.sdat').read_bytes())
        SONGS[root / pack] = {archive.name(sdat.SEQ, i) for i in range(len(archive.info[sdat.SEQ]))}
        for row in rows:
            check(root / pack, row)
        print(pack, len(rows), flush=True)
        total += len(rows)
    print(f'Validated {total} race packages')


if __name__ == '__main__':
    main()
