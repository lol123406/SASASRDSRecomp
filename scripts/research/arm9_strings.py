import struct, sys, re, collections
d = open(sys.argv[1], 'rb').read()
arm9 = d[0x4000:0x4000+0x11b998]
arm7 = d[0x11fa00:0x11fa00+0x23708]
for nm, b in (('arm9', arm9), ('arm7', arm7)):
    i = b.find(struct.pack('<I', 0xdec00621))
    print(nm, 'nitrocode @', hex(i))
    if i >= 4:
        p = i - 0x20 + 4 if nm else 0
        for back in (0x1c, 0x20):
            print('  params(-%#x):' % back, [hex(x) for x in struct.unpack_from('<9I', b, i - back)])
    print(' SDK tags:', re.findall(rb'\[SDK\+[^\]]+\]', b))
# Rough uncompressed check: entropy of tail
def ent(x):
    import math
    c = collections.Counter(x); n = len(x)
    return -sum(v/n*math.log2(v/n) for v in c.values())
for nm, b in (('arm9', arm9), ('arm7', arm7)):
    print(nm, 'entropy head/mid/tail', round(ent(b[:0x10000]),2), round(ent(b[len(b)//2:len(b)//2+0x10000]),2), round(ent(b[-0x10000:]),2))
    print('  last 16 bytes', b[-16:].hex())
txt = re.findall(rb'[\x20-\x7e]{5,}', arm9)
keys = [b'script', b'eval', b'squirrel', b'lua', b'sq_', b'class', b'Sumo', b'ST', b'pkg', b'xml', b'heap', b'Stub', b'NNS_', b'OS_', b'GX_', b'G3', b'FS_', b'thread', b'Mobi', b'MODS', b'smos']
hits = collections.OrderedDict()
for s in txt:
    for k in keys:
        if k in s and s not in hits: hits[s] = 1
print(len(hits))
for s in list(hits)[:220]: print('  ', s[:100])
