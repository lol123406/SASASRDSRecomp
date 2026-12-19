"""Dump a SASR track entity file (`/Tracks/<name>/en`, package key `Entities`).

Usage:  python scripts/analysis/track_en.py <en file> [...]      (dump)
        python scripts/analysis/track_en.py --check                (parse + rewrite every track, byte-exact)
Library: parse(bytes) -> (entities, end), build(entities) -> bytes (the inverse), sthash(name).

Format (decoded 2026-12-19, docs/TRACK_IMPORT.md):
  u32 count
  count x entity:
    u32 type      STHash of the entity class ("Pickup", "BoostPad", "JumpLauncher", ...)
    u32 name      STHash of the instance name
    s32 mode      game-mode filter (-1 = all, 10 = race, 1 / 100 / 101 ... = missions; to be confirmed)
    fx32 x, y, z  position (20.12)
    u32 r0, r1, r2  orientation (format to be confirmed)
    u32 nprops
    nprops x { u32 key (STHash), u32 kind, u32 value }
       kind 0 = fx32, 3 = int / colour, 4 = STHash (enum value), 5 = bool,
       6 = inline NUL-terminated string padded to 4 bytes (no value word; e.g. JumpLauncher -> "JumpTarget3")

STHash = Bob Jenkins one-at-a-time over signed chars (F_0203B000; F_0203B034 is the
case-folding variant). Not the SSRT lookup2 hash (scripts/analysis/ssrt_dump.py).
"""
import glob, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def sthash(s: bytes) -> int:
    h = 0
    for ch in s:
        b = ch - 256 if ch >= 128 else ch
        h = (h + b) & 0xFFFFFFFF
        h = (h + (h << 10)) & 0xFFFFFFFF
        h ^= h >> 6
    h = (h + (h << 3)) & 0xFFFFFFFF
    h ^= h >> 11
    h = (h + (h << 15)) & 0xFFFFFFFF
    return h


def build_names():
    words = set()
    for p in glob.glob(os.path.join(ROOT, 'extract', 'apk_analysis', '*.txt')):
        if os.path.getsize(p) > 8 << 20:
            continue
        t = open(p, encoding='latin1').read()
        for w in re.findall(r'[A-Za-z_][A-Za-z0-9_]{0,40}', t):
            words.add(w)
    words.update(str(i) for i in range(64))
    names = {}
    for w in words:
        for v in (w, w.lower()):
            names.setdefault(sthash(v.encode('latin1')), v)
    return names


def parse(d):
    n = struct.unpack_from('<I', d, 0)[0]
    o = 4
    ents = []
    for _ in range(n):
        typ, name, mode, x, y, z, r0, r1, r2, np_ = struct.unpack_from('<IIiiiiIIII', d, o)
        o += 40
        props = []
        for _ in range(np_):
            key, kind = struct.unpack_from('<II', d, o); o += 8
            if kind == 6:  # inline string, NUL-terminated, padded to 4
                end = d.index(b'\0', o)
                props.append((key, kind, d[o:end].decode('latin1'))); o = (end + 4) & ~3
            else:
                props.append((key, kind, struct.unpack_from('<I', d, o)[0])); o += 4
        ents.append(dict(type=typ, name=name, mode=mode, pos=(x, y, z), rot=(r0, r1, r2), props=props))
    return ents, o


def build(ents):
    """Serialize entities (as returned by parse) back to an `en` file."""
    out = bytearray(struct.pack('<I', len(ents)))
    for e in ents:
        out += struct.pack('<IIiiiiIIII', e['type'], e['name'], e['mode'], *e['pos'], *e['rot'],
                           len(e['props']))
        for key, kind, v in e['props']:
            out += struct.pack('<II', key, kind)
            if kind == 6:
                b = v.encode('latin1') + b'\0'
                out += b + b'\0' * (-len(b) % 4)
            else:
                out += struct.pack('<I', v & 0xFFFFFFFF)
    return bytes(out)


def main():
    names = build_names()
    nm = lambda h: names.get(h, f'#{h:08x}')
    if sys.argv[1:] == ['--check']:
        bad = 0
        for f in sorted(glob.glob(os.path.join(ROOT, 'extract', 'files', 'Tracks', '*', 'en'))):
            d = open(f, 'rb').read()
            ents, end = parse(d)
            types = {}
            for e in ents:
                types[nm(e['type'])] = types.get(nm(e['type']), 0) + 1
            ok = end == len(d) and build(ents) == d
            bad += not ok
            print(f"{'ok ' if ok else 'BAD'} {os.path.basename(os.path.dirname(f)):18s} {len(ents):4d} "
                  + ' '.join(f'{k}:{v}' for k, v in sorted(types.items())))
        sys.exit(1 if bad else 0)
    for f in sys.argv[1:]:
        ents, end = parse(open(f, 'rb').read())
        for e in ents:
            x, y, z = (v / 4096 for v in e['pos'])
            pr = ' '.join(f"{nm(k)}={nm(v) if kind == 4 else (v / 4096 if kind == 0 else v)}"
                          for k, kind, v in e['props'])
            print(f"{nm(e['type']):16s} {nm(e['name']):12s} mode={e['mode']:4d} "
                  f"({x:9.2f} {y:8.2f} {z:9.2f}) rot={['%08x' % r for r in e['rot']]} {pr}")


if __name__ == '__main__':
    main()
