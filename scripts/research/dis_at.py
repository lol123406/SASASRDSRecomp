"""Disassemble a range of the extracted ARM9 main binary.

Usage: python -I scripts/research/dis_at.py <arm|thumb> <hex_addr> [count] [extract_dir]
"""
import sys
import capstone

mode = capstone.CS_MODE_THUMB if sys.argv[1].lower().startswith('t') else capstone.CS_MODE_ARM
addr = int(sys.argv[2], 16)
count = int(sys.argv[3]) if len(sys.argv) > 3 else 24
extract = sys.argv[4] if len(sys.argv) > 4 else 'extract'
base = 0x02000000
data = open(f'{extract}/arm9/arm9.bin', 'rb').read()
md = capstone.Cs(capstone.CS_ARCH_ARM, mode)
md.skipdata = True
off = addr - base
for ins in md.disasm(data[off:off + count * 4], addr, count):
    print(f'{ins.address:08x}  {ins.bytes.hex():12s} {ins.mnemonic:8s} {ins.op_str}')
