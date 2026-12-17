import struct, sys, collections
p = sys.argv[1]
d = open(p, 'rb').read()
u32 = lambda o: struct.unpack_from('<I', d, o)[0]
u16 = lambda o: struct.unpack_from('<H', d, o)[0]
print('title', d[0:12], 'code', d[12:16], 'maker', d[16:18], 'unit', d[0x12], 'ver', d[0x1E])
print('capacity', 128 << 10 << d[0x14] if d[0x14] < 16 else d[0x14])
names = ['arm9_off','arm9_entry','arm9_ram','arm9_size','arm7_off','arm7_entry','arm7_ram','arm7_size',
         'fnt_off','fnt_size','fat_off','fat_size','ovt9_off','ovt9_size','ovt7_off','ovt7_size']
h = {n: u32(0x20 + 4*i) for i, n in enumerate(names)}
for n in names: print(f'{n:12s} {h[n]:#010x}')
print('icon_off', hex(u32(0x68)), 'rom_used', hex(u32(0x80)), 'header_size', hex(u32(0x84)))
print('autoload hook arm9', hex(u32(0x70)), 'arm7', hex(u32(0x74)))
# overlays
ov = []
for i in range(h['ovt9_size'] // 32):
    e = struct.unpack_from('<8I', d, h['ovt9_off'] + 32*i)
    ov.append(e)
print('ARM9 overlays:', len(ov))
for e in ov:
    fid = e[6]
    s, t = u32(h['fat_off'] + 8*fid), u32(h['fat_off'] + 8*fid + 4)
    print(f' ov{e[0]:3d} ram={e[1]:#010x} size={e[2]:#8x} bss={e[3]:#7x} sinit={e[4]:#010x}-{e[5]:#010x} file={fid} flags={e[7]:#010x} romsz={t-s:#x}')
print('ARM7 overlays:', h['ovt7_size'] // 32)
# FNT walk
fnt = h['fnt_off']; fat = h['fat_off']
def walk(dirid, path, out):
    sub_off = u32(fnt + 8*(dirid & 0xFFF)); fid = u16(fnt + 8*(dirid & 0xFFF) + 4)
    o = fnt + sub_off
    while True:
        l = d[o]; o += 1
        if l == 0: break
        isdir = l & 0x80; n = d[o:o + (l & 0x7F)].decode('latin1'); o += l & 0x7F
        if isdir:
            sid = u16(o); o += 2; walk(sid, path + n + '/', out)
        else:
            s, t = u32(fat + 8*fid), u32(fat + 8*fid + 4)
            out.append((path + n, t - s, s)); fid += 1
files = []; walk(0xF000, '/', files)
print('files', len(files), 'total', sum(f[1] for f in files))
ext = collections.Counter(); exts = collections.Counter(); dirs = collections.Counter()
for n, sz, _ in files:
    e = n.rsplit('.', 1)[-1].lower() if '.' in n.split('/')[-1] else '(none)'
    ext[e] += 1; exts[e] += sz
    dirs['/'.join(n.split('/')[:2])] += sz
for e, c in ext.most_common(): print(f'  .{e:10s} {c:5d} files {exts[e]:10d} bytes')
print('top-level dirs:')
for k, v in dirs.most_common(): print(f'  {k:30s} {v}')
if len(sys.argv) > 2:
    with open(sys.argv[2], 'w') as f:
        for n, sz, s in files: f.write(f'{s:#010x} {sz:9d} {n}\n')
# magic sample
mag = collections.Counter()
for n, sz, s in files:
    mag[d[s:s+4]] += 1
print('magics:', mag.most_common(25))
