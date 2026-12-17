"""Map code-like regions in the extracted ARM9 main binary.

For each block it reports the fraction of 32-bit words that look like ARM
AL-condition instructions and the number of Thumb push/pop/bx lr markers.
Usage: python -I scripts/research/code_density.py <start_hex> <end_hex> [block] [extract_dir]
"""
import struct
import sys

start, end = int(sys.argv[1], 16), int(sys.argv[2], 16)
block = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x400
extract = sys.argv[4] if len(sys.argv) > 4 else 'extract'
base = 0x02000000
data = open(f'{extract}/arm9/arm9.bin', 'rb').read()
for a in range(start & ~(block - 1), end, block):
    chunk = data[a - base:a - base + block]
    words = struct.unpack(f'<{len(chunk)//4}I', chunk[:len(chunk) // 4 * 4])
    arm = sum(1 for w in words if (w >> 28) == 0xE) / max(1, len(words))
    arm_ret = sum(1 for w in words if w in (0xE12FFF1E, 0xE1A0F00E) or (w & 0xFFFF8000) == 0xE8BD8000)
    halves = struct.unpack(f'<{len(chunk)//2}H', chunk[:len(chunk) // 2 * 2])
    th = sum(1 for h in halves if (h & 0xFF00) in (0xB500, 0xB400, 0xBD00, 0xBC00) or h == 0x4770)
    tag = 'ARM-CODE' if arm > 0.6 else ('thumb?' if th >= 6 else '')
    print(f'{a:08x} arm={arm:4.2f} armret={arm_ret:3d} thumbmk={th:3d} {tag}')
