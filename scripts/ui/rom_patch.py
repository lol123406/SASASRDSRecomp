"""Write a copy of an .nds ROM with NitroFS files replaced (for testing UI/asset mods).

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\ui\\rom_patch.py <in.nds> <out.nds> <mod dir> [<mod dir> ...]
      every file under a mod dir replaces the ROM file with the same relative path
      (e.g. build\\ui_mod\\Resource\\SumoToolResources\\Assets\\title_US.dat)

The runtime's mod folder (<ROM folder>/mods on the host, <files dir>/mods on Android) does the
same at startup without writing a ROM; use this to test on other emulators or hardware.
A file that fits its old slot (up to the next used region) is written in place;
a larger one is appended at the end of the ROM (0x200-aligned) and its FAT entry
moved. The input ROM is never modified.
"""
import os
import struct
import sys


def nitro_files(rom):
    fnt_off, fnt_size, fat_off, fat_size = struct.unpack_from('<IIII', rom, 0x40)
    paths = {}

    def walk(dir_id, prefix):
        sub, first, _ = struct.unpack_from('<IHH', rom, fnt_off + 8 * (dir_id & 0xFFF))
        p = fnt_off + sub
        fid = first
        while True:
            ln = rom[p]; p += 1
            if ln == 0:
                break
            name = rom[p:p + (ln & 0x7F)].decode('latin1'); p += ln & 0x7F
            if ln & 0x80:
                sub_id = struct.unpack_from('<H', rom, p)[0]; p += 2
                walk(sub_id, prefix + name + '/')
            else:
                paths[prefix + name] = fid
                fid += 1

    walk(0xF000, '')
    return paths, fat_off, fat_size // 8


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 1
    src, dst, mods = sys.argv[1], sys.argv[2], sys.argv[3:]
    rom = bytearray(open(src, 'rb').read())
    paths, fat_off, nfiles = nitro_files(rom)
    fat = [list(struct.unpack_from('<II', rom, fat_off + 8 * i)) for i in range(nfiles)]
    # a file may grow in place up to the next used region: any file, or what the header points at
    # (ARM9, ARM7, FNT, FAT, overlay tables, banner)
    hdr = [struct.unpack_from('<I', rom, o)[0] for o in (0x20, 0x30, 0x40, 0x48, 0x50, 0x58, 0x68)]
    starts = sorted(set([s for s, e in fat if e > s] + [h for h in hdr if h]))
    for mod in mods:
        for dp, _, fns in os.walk(mod):
            for fn in fns:
                full = os.path.join(dp, fn)
                rel = os.path.relpath(full, mod).replace('\\', '/')
                if rel not in paths:
                    print('skip (not in ROM): %s' % rel)
                    continue
                fid = paths[rel]
                data = open(full, 'rb').read()
                s, e = fat[fid]
                nxt = next((x for x in starts if x > s), len(rom))
                if len(data) <= nxt - s:
                    rom[s:s + len(data)] = data
                    rom[s + len(data):e] = bytes(max(0, e - s - len(data)))
                    fat[fid] = [s, s + len(data)]
                    how = 'in place'
                else:
                    s = (len(rom) + 0x1FF) & ~0x1FF
                    rom += bytes(s - len(rom)) + data
                    fat[fid] = [s, s + len(data)]
                    how = 'appended at 0x%x' % s
                struct.pack_into('<II', rom, fat_off + 8 * fid, *fat[fid])
                print('%-60s %7d bytes, %s' % (rel, len(data), how))
    open(dst, 'wb').write(rom)
    print('wrote', dst)
    return 0


if __name__ == '__main__':
    sys.exit(main())
