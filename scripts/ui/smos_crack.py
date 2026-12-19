"""Dictionary search for smos identifier hashes (Sumo lookup2, seed 0x04C11DB7).

Collects every hash the scripts use (identifier tables, globals, pushu/pushhash operands,
uint constants) and tests candidate names gathered from the ROM, the extracted files,
the APK analysis text and the scripts' own strings, with common prefixes/case variants.
New hits are appended to scripts/ui/smos_names.txt (review them: 32-bit collisions exist).

Usage: .venv\\Scripts\\python.exe -I scripts\\ui\\smos_crack.py [--write] [--pairs]
"""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import smos  # noqa: E402

TOKEN = re.compile(rb'[A-Za-z_][A-Za-z0-9_]{1,63}')


def script_hashes():
    data, pk, mods = smos.load_all()
    hs = {}
    for mod in mods:
        for h in mod.hashes:
            hs.setdefault(h, set()).add('ident')
        for h, o in mod.funcs:
            hs.setdefault(h, set()).add('func')
        for i in smos.decode(mod):
            if i.op in (0x2D, 0x2F, 0x5D, 0x02):
                hs.setdefault(i.args[0] & 0xFFFFFFFF, set()).add(i.mn)
            elif i.op == 0x2E:
                hs.setdefault(i.args[1], set()).add(i.mn)
            elif i.op == 0x22:
                hs.setdefault(i.args[2], set()).add('method')
            elif i.op in (0x04, 0x2B):
                pass
        # uint/hash values inside constant arrays
        for pos, v, t in mod.consts:
            if (t & 0x7F) == 8:
                walk_array(mod, pos + v, hs)
    for e in pk:
        hs.setdefault(e['hash'], set()).add('module')
    return hs


def walk_array(mod, a, hs, depth=0):
    n = struct.unpack_from('<I', mod.m, a)[0]
    for i in range(n):
        p = a + 16 + 8 * i
        v, t = struct.unpack_from('<iI', mod.m, p)
        tt = t & 0x7F
        if tt in (2, 3, 4):
            hs.setdefault(v & 0xFFFFFFFF, set()).add('const')
        elif tt == 8 and depth < 3:
            walk_array(mod, p + v, hs, depth + 1)


def words():
    W = set()
    srcs = [os.path.join(ROOT, 'extract', 'arm9', 'arm9.bin')]
    for base in ('extract/apk_analysis', 'extract/files/Params', 'extract/files/FrontEnd'):
        d = os.path.join(ROOT, base)
        if os.path.isdir(d):
            srcs += [os.path.join(d, f) for f in os.listdir(d) if os.path.isfile(os.path.join(d, f))]
    for p in srcs:
        for m in TOKEN.finditer(open(p, 'rb').read()):
            W.add(m.group().decode())
    for dp, dn, fn in os.walk(os.path.join(ROOT, 'extract', 'files')):
        for f in fn + dn:
            W.add(os.path.splitext(f)[0])
    for p in ('siff_names.txt', 'smos_names.txt'):
        pp = os.path.join(HERE, p)
        if os.path.exists(pp):
            W.update(l.strip() for l in open(pp, encoding='utf-8') if l.strip() and not l.startswith('#'))
    data, pk, mods = smos.load_all()
    for mod in mods:
        for i in smos.decode(mod):
            if i.op in (0x04, 0x2B):
                for m in TOKEN.finditer(i.args[0].encode('latin1')):
                    W.add(m.group().decode())
                W.add(i.args[0])
    return W


def variants(w):
    out = {w, w.lower(), w.upper(), w[:1].upper() + w[1:], w[:1].lower() + w[1:]}
    for p in ('g_', 'm_', 's_', 'k_', 'e', 'k', 'c_', 'FE_', 'fe_', 'Get', 'Set', 'Is', 'On', 'b', 'n', 'i', 'str'):
        out.add(p + w)
        out.add(p + w[:1].upper() + w[1:])
    for s in ('_EN', 'Index', 'Id', 'ID', 'Count', 's', 'List', 'Name', 'Hash'):
        out.add(w + s)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--write', action='store_true')
    ap.add_argument('--pairs', action='store_true', help='also try Word+Word from the script-related vocabulary')
    a = ap.parse_args()
    hs = script_hashes()
    known = smos.load_names()
    todo = {h for h in hs if h not in known}
    print('%d hashes used, %d already named' % (len(hs), len(hs) - len(todo)))
    W = words()
    hits = {}
    for w in W:
        for v in variants(w):
            h = smos.lookup2(v.encode('latin1'))
            if h in todo and h not in hits:
                hits[h] = v
    if a.pairs:
        vocab = sorted({x for w in W for x in re.findall(r'[A-Z][a-z]+|[a-z]+|[A-Z]+(?![a-z])|\d+', w) if 2 <= len(x) <= 12})
        vocab = [v for v in vocab][:6000]
        caps = [v[:1].upper() + v[1:].lower() for v in vocab]
        caps = sorted(set(caps))
        print('pairs over %d words' % len(caps))
        for x in caps:
            for y in caps:
                for v in (x + y, 'g_' + x + y, x + '_' + y, x.lower() + y):
                    h = smos.lookup2(v.encode('latin1'))
                    if h in todo and h not in hits:
                        hits[h] = v
    for h, v in sorted(hits.items(), key=lambda kv: kv[1]):
        print('%08x %-40s %s' % (h, v, ','.join(sorted(hs[h]))))
    print('%d new names' % len(hits))
    if a.write and hits:
        p = os.path.join(HERE, 'smos_names.txt')
        new = not os.path.exists(p)
        with open(p, 'a', encoding='utf-8') as f:
            if new:
                f.write('# Names for smos script hashes (Sumo lookup2, seed 0x04C11DB7), one per line.\n'
                        '# Found by scripts/ui/smos_crack.py dictionary search or by reading code; 32-bit\n'
                        '# collisions are possible, so a name that looks wrong probably is: delete it.\n')
            for h, v in sorted(hits.items(), key=lambda kv: kv[1]):
                f.write(v + '\n')


if __name__ == '__main__':
    main()
