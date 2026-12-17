"""List / extract the Android release's assets/packres.png (a Sumo 'D0' pack, not a PNG).

Format (reverse-engineered 2026-12-17):
  0x00  'D0' + 6 header bytes (not decoded)
  then entries until the names run out (= offset of the first file's data): name '\\0', u32 size|0x80000000, u32 size (both equal in this pack)
  File data is stored back to back, in directory order, starting at dir_end.

Usage: python -I apk_packres.py <apk> list
       python -I apk_packres.py <apk> extract <outdir> [substring-filter ...]
"""
import os
import struct
import sys
import zipfile

MEMBER = 'assets/packres.png'


def read_dir(f):
    head = f.read(8)
    if head[:2] != b'D0':
        raise SystemExit('not a D0 pack')
    d = head + f.read(0x10000)
    i, out = 8, []
    # The header's other fields are not decoded yet; the directory ends where names run out.
    while True:
        e = d.index(b'\0', i)
        name = d[i:e]
        if not name or any(c < 0x20 or c > 0x7e for c in name):
            break
        a, b = struct.unpack_from('<II', d, e + 1)
        out.append([name.decode(), a & 0x7fffffff, a >> 31, b])
        i = e + 9
    off = i
    for ent in out:
        ent.insert(1, off)
        off += ent[2]
    return out, off


def main():
    apk, cmd = sys.argv[1], sys.argv[2]
    with zipfile.ZipFile(apk) as z:
        if z.getinfo(MEMBER).compress_type != 0:
            raise SystemExit('packres is compressed in the zip; seek would be slow')
        f = z.open(MEMBER)
        entries, end = read_dir(f)
        if cmd == 'list':
            for name, off, size, flag, size2 in entries:
                print(f'{off:#010x} {size:10d} {flag} {size2:10d} {name}')
            print(f'# {len(entries)} files, data end {end:#x}, member size {z.getinfo(MEMBER).file_size:#x}')
        elif cmd == 'extract':
            outdir, filt = sys.argv[3], sys.argv[4:]
            for name, off, size, *_ in entries:
                if filt and not any(s in name for s in filt):
                    continue
                f.seek(off)
                path = os.path.join(outdir, *name.split('/'))
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, 'wb') as o:
                    o.write(f.read(size))
                print('wrote', path)


if __name__ == '__main__':
    main()
