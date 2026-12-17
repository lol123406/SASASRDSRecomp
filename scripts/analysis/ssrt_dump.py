"""Dump Sumo 'SSRT' tuning tables (RacerParams.dat, PickupParams.dat, ...) with names resolved.

Format (reverse-engineered 2026-12-17, DS ROM + Android libssasrsa.so share it):
  file   : 'SSRT', u32 ntables, u32 table_off[ntables]            (offsets are file-absolute)
  table  : u32 namehash, char name[32], u32 nrecords, u32 rec_off[nrecords], ...
  record : u32 nentries, u32 namehash, char name[32], entry[nentries]
  entry  : u32 keyhash, u32 typehash, u32 value
  Hash   : Bob Jenkins lookup2 (golden ratio 0x9e3779b9) seeded with 0x04C11DB7
           (= sumohash() in the Android .so). Strings are hashed as-is (case-sensitive).
  Types  : 'fx' = fx32 (20.12 fixed), 'int', 'string' (value = file offset of a C string),
           other = hash of a record name
           (a reference, e.g. 'S2').

Names come from a dictionary: every printable string of the given files (default: the
Android .so strings and the DS arm9 strings), so unknown hashes print as 0x........

Usage: python -I ssrt_dump.py <file.dat> [dictionary-source-file ...]
"""
import re
import struct
import sys

SEED = 0x04C11DB7
M = 0xFFFFFFFF


def lookup2(k: bytes, initval: int = SEED) -> int:
    def mix(a, b, c):
        a = (a - b - c) & M; a ^= c >> 13
        b = (b - c - a) & M; b ^= (a << 8) & M
        c = (c - a - b) & M; c ^= b >> 13
        a = (a - b - c) & M; a ^= c >> 12
        b = (b - c - a) & M; b ^= (a << 16) & M
        c = (c - a - b) & M; c ^= b >> 5
        a = (a - b - c) & M; a ^= c >> 3
        b = (b - c - a) & M; b ^= (a << 10) & M
        c = (c - a - b) & M; c ^= b >> 15
        return a, b, c

    a = b = 0x9E3779B9
    c = initval
    i, n = 0, len(k)
    while n - i >= 12:
        a = (a + int.from_bytes(k[i:i + 4], 'little')) & M
        b = (b + int.from_bytes(k[i + 4:i + 8], 'little')) & M
        c = (c + int.from_bytes(k[i + 8:i + 12], 'little')) & M
        a, b, c = mix(a, b, c)
        i += 12
    c = (c + n) & M
    t = k[i:] + b'\0' * 12
    a = (a + int.from_bytes(t[0:4], 'little')) & M
    b = (b + int.from_bytes(t[4:8], 'little')) & M
    c = (c + (int.from_bytes(t[8:11], 'little') << 8)) & M
    return mix(a, b, c)[2]


def build_dict(paths):
    words = {'fx', 'int', 'string', 'bool', 'float', 'enum', 'hash'}
    for p in paths:
        data = open(p, 'rb').read()
        for m in re.finditer(rb'[\x20-\x7e]{2,64}', data):
            s = m.group()
            words.add(s.decode())
            # also every NUL-free substring split on common separators
            for part in re.split(rb'[|,;=\t]', s):
                if part:
                    words.add(part.decode().strip())
    return {lookup2(w.encode('latin1')): w for w in words}


def cstr(b):
    return b.split(b'\0', 1)[0].decode('latin1')


def dump(path, names):
    d = open(path, 'rb').read()
    if d[:4] != b'SSRT':
        raise SystemExit(f'{path}: not SSRT')
    nm = lambda h: names.get(h, f'0x{h:08x}')
    ntab = struct.unpack_from('<I', d, 4)[0]
    for t in range(ntab):
        toff = struct.unpack_from('<I', d, 8 + 4 * t)[0]
        th = struct.unpack_from('<I', d, toff)[0]
        tname = cstr(d[toff + 4:toff + 36])
        nrec = struct.unpack_from('<I', d, toff + 36)[0]
        print(f'TABLE {tname!r} (hash {nm(th)}) @{toff:#x}: {nrec} records')
        for r in range(nrec):
            roff = struct.unpack_from('<I', d, toff + 40 + 4 * r)[0]
            if roff + 40 > len(d):
                print(f'  record offset {roff:#x} out of range'); break
            nent, rh = struct.unpack_from('<II', d, roff)
            rname = cstr(d[roff + 8:roff + 40])
            print(f'  RECORD {rname!r} @{roff:#x}: {nent} entries')
            for e in range(nent):
                k, ty, v = struct.unpack_from('<III', d, roff + 40 + 12 * e)
                tn = nm(ty)
                if tn == 'fx':
                    val = f'{struct.unpack("<i", struct.pack("<I", v))[0] / 4096:.4f}'
                elif tn == 'int':
                    val = str(struct.unpack('<i', struct.pack('<I', v))[0])
                elif tn == 'string' and v < len(d):
                    val = repr(cstr(d[v:v + 64]))
                else:
                    val = f'{v:#x} ({nm(v)})'
                print(f'    {nm(k):34s} {tn:8s} {val}')


def main():
    srcs = sys.argv[2:] or ['extract/apk/lib/armeabi/libssasrsa.so', 'extract/arm9/arm9.bin']
    dump(sys.argv[1], build_dict(srcs))


if __name__ == '__main__':
    main()
