"""Audit generated Mario Kart race packs without launching the game."""
import argparse
import csv
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkds_convert as mk
import track_tc
import track_en
from nds_extract import lz_decompress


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
    for key, kind in [('pickups', b'Pickup'), ('boosts', b'BoostPad')]:
        assert sum(e['type'] == track_en.sthash(kind) for e in entities) == int(row[key])
    tt = lz_decompress((folder / 'tt').read_bytes())
    magic, nt, np, page = struct.unpack_from('<4I', tt)
    assert magic == 0xE1000001 and page == mk.m.XTEX_MAGIC and nt == np > 0
    pos, names = 20, set()
    for _ in range(nt + np):
        names.add(tt[pos:pos+16])
        pos += 24 + struct.unpack_from('<I', tt, pos+16)[0]
    assert pos == len(tt) and len(names) == nt + np, name
    masks, _ = track_tc.parse_se((folder / 'se').read_bytes())
    assert masks and all(mask == (1 << len(masks))-1 for mask in masks)
    for i in range(1, len(masks)+1):
        data = lz_decompress((folder / f't{i}d').read_bytes())
        length = struct.unpack_from('<I', data, 0x4b8)[0]
        assert length == len(data) - 0x4bc
        for texture, cmd, param in struct.iter_unpack('<16sII', (folder / f't{i}m').read_bytes()):
            assert texture in names and cmd < length and param < length, name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    root = parser.parse_args().output
    total = 0
    for pack, courses in mk.packs():
        with (root / (pack + '.csv')).open(newline='') as f:
            rows = list(csv.DictReader(f))
        assert [r['source'] for r in rows] == courses
        assert [int(r['slot']) for r in rows] == mk.SLOTS[:len(rows)]
        assert (root / pack / 'FrontEnd/FrontEndScripts.sbn').stat().st_size
        for row in rows:
            check(root / pack, row)
        print(pack, len(rows), flush=True)
        total += len(rows)
    print(f'Validated {total} race packages')


if __name__ == '__main__':
    main()
