import struct, sys, collections
import capstone
d = open(sys.argv[1], 'rb').read()
arm9 = d[0x4000:0x4000+0x11b998]
base = 0x02000000
lst = struct.unpack_from('<6I', arm9, 0x211b980 - base)
src = 0x2113a00 - base
for i in range(2):
    dst, size, bss = lst[3*i:3*i+3]
    print(f'autoload {i}: dest={dst:#010x} size={size:#x} bss={bss:#x} src_ram={src+base:#010x}')
    src += size
# BL/BLX census over static (non-autoload) part: count distinct ARM-mode BL targets and Thumb BL pairs
static = arm9[:0x113a00]
arm_bl = collections.Counter(); arm_cnt = 0
for o in range(0, len(static) - 3, 4):
    w = struct.unpack_from('<I', static, o)[0]
    if (w >> 24) & 0xF in (0xB,) and (w >> 28) == 0xE:  # BL always
        off = w & 0xFFFFFF
        if off & 0x800000: off -= 1 << 24
        t = base + o + 8 + off * 4
        if base <= t < base + len(static): arm_bl[t] += 1
    if (w >> 25) == 0x7D: arm_cnt += 1  # BLX imm
th_bl = collections.Counter()
for o in range(0, len(static) - 3, 2):
    h1, h2 = struct.unpack_from('<HH', static, o)
    if (h1 >> 11) == 0x1E and (h2 >> 11) in (0x1F, 0x1D):
        off = ((h1 & 0x7FF) << 12) | ((h2 & 0x7FF) << 1)
        if off & 0x400000: off -= 1 << 23
        t = base + o + 4 + off
        if (h2 >> 11) == 0x1D: t &= ~3
        if base <= t < base + len(static): th_bl[t] += 1
print('distinct ARM BL targets (heuristic):', len(arm_bl), ' ARM BLX-imm:', arm_cnt)
print('distinct Thumb BL/BLX targets (heuristic, noisy):', len(th_bl))
md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM)
print('entry disasm:')
for ins in md.disasm(arm9[0x800:0x840], 0x02000800): print('  ', hex(ins.address), ins.mnemonic, ins.op_str)
