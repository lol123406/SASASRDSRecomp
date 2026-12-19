"""Extract a Nintendo DS ROM's NitroFS (and NARC/CARC archives inside it).

Usage: python scripts/research/nds_extract.py <rom.nds> <out_dir> [--narc]

--narc also unpacks every .narc / .carc (LZ10/LZ11 decompressed first) into
<file>.d/ next to the file. Used for donor-ROM research (track expansion packs,
docs/TRACK_IMPORT.md). Output belongs under extract/ (git-ignored).
"""
import os, struct, sys


def lz_decompress(d):
    """Nintendo LZ10 / LZ11 (BIOS-style) decompression. Returns None if not LZ."""
    if len(d) < 4 or d[0] not in (0x10, 0x11):
        return None
    size = d[1] | d[2] << 8 | d[3] << 16
    o = 4
    if size == 0:
        size = struct.unpack_from('<I', d, 4)[0]; o = 8
    out = bytearray()
    lz11 = d[0] == 0x11
    try:
        while len(out) < size:
            flags = d[o]; o += 1
            for bit in range(8):
                if len(out) >= size:
                    break
                if not flags & (0x80 >> bit):
                    out.append(d[o]); o += 1
                    continue
                if lz11:
                    b = d[o]; ind = b >> 4
                    if ind == 0:
                        n = ((b & 0xF) << 4 | d[o + 1] >> 4) + 0x11
                        disp = ((d[o + 1] & 0xF) << 8 | d[o + 2]) + 1; o += 3
                    elif ind == 1:
                        n = ((b & 0xF) << 12 | d[o + 1] << 4 | d[o + 2] >> 4) + 0x111
                        disp = ((d[o + 2] & 0xF) << 8 | d[o + 3]) + 1; o += 4
                    else:
                        n = ind + 1
                        disp = ((b & 0xF) << 8 | d[o + 1]) + 1; o += 2
                else:
                    n = (d[o] >> 4) + 3
                    disp = ((d[o] & 0xF) << 8 | d[o + 1]) + 1; o += 2
                for _ in range(n):
                    out.append(out[-disp])
    except IndexError:
        return None
    return bytes(out[:size])


def walk_fnt(d, fnt, fat, base_fnt=None):
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    u16 = lambda o: struct.unpack_from('<H', d, o)[0]
    out = []

    def walk(dirid, path):
        sub_off = u32(fnt + 8 * (dirid & 0xFFF)); fid = u16(fnt + 8 * (dirid & 0xFFF) + 4)
        o = fnt + sub_off
        while True:
            l = d[o]; o += 1
            if l == 0:
                break
            isdir = l & 0x80; n = d[o:o + (l & 0x7F)].decode('latin1'); o += l & 0x7F
            if isdir:
                sid = u16(o); o += 2; walk(sid, path + n + '/')
            else:
                out.append((path + n, fid)); fid += 1
    walk(0xF000, '')
    return out


def unpack_narc(data, outdir):
    """NARC: BTAF (FAT), BTNF (FNT), GMIF (data). Returns file count."""
    if data[:4] != b'NARC':
        return 0
    o = struct.unpack_from('<H', data, 0xC)[0]
    secs = {}
    while o < len(data):
        magic = data[o:o + 4]; size = struct.unpack_from('<I', data, o + 4)[0]
        secs[magic] = (o, size); o += size
    btaf, _ = secs[b'BTAF']; btnf, _ = secs[b'BTNF']; gmif, _ = secs[b'GMIF']
    n = struct.unpack_from('<H', data, btaf + 8)[0]
    fat = [struct.unpack_from('<II', data, btaf + 12 + 8 * i) for i in range(n)]
    fnt = btnf + 8
    try:
        names = walk_fnt(data, fnt, None) if struct.unpack_from('<I', data, fnt)[0] >= 8 else []
    except (IndexError, struct.error, UnicodeDecodeError):
        names = []
    named = {fid: p for p, fid in names}
    for i, (s, e) in enumerate(fat):
        p = os.path.join(outdir, named.get(i, f'{i:04d}.bin'))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as f:
            f.write(data[gmif + 8 + s:gmif + 8 + e])
    return n


def main():
    rom, outdir = sys.argv[1], sys.argv[2]
    do_narc = '--narc' in sys.argv
    d = open(rom, 'rb').read()
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    fnt, fat = u32(0x40), u32(0x48)
    files = walk_fnt(d, fnt, fat)
    for path, fid in files:
        s, e = u32(fat + 8 * fid), u32(fat + 8 * fid + 4)
        p = os.path.join(outdir, path)
        os.makedirs(os.path.dirname(p) or outdir, exist_ok=True)
        blob = d[s:e]
        with open(p, 'wb') as f:
            f.write(blob)
        if do_narc and path.lower().endswith(('.narc', '.carc')):
            raw = blob
            if path.lower().endswith('.carc') or blob[:1] in (b'\x10', b'\x11'):
                raw = lz_decompress(blob) or blob
            unpack_narc(raw, p + '.d')
    # arm9 / overlays for reference
    with open(os.path.join(outdir, '_arm9.bin'), 'wb') as f:
        f.write(d[u32(0x20):u32(0x20) + u32(0x2C)])
    print(f'{len(files)} files -> {outdir}')


if __name__ == '__main__':
    main()
