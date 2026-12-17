"""Group functions by the DS I/O registers whose addresses appear in their literal pools.

mwcc often loads a register base (e.g. 0x04000000) and uses an offset in the instruction, so
this finds exact registers only when the pool holds them; bases are reported as such.
Usage: python -I scripts/analysis/mmio_census.py [subsystem-filter] [--all]
"""
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsdproj import Project  # noqa: E402

# (start, end_exclusive, subsystem, name) per GBATEK, ARM9 view
REGS = [
    (0x04000000, 0x04000004, 'disp2d', 'DISPCNT_A'), (0x04000004, 0x04000006, 'irq/vblank', 'DISPSTAT'),
    (0x04000006, 0x04000008, 'irq/vblank', 'VCOUNT'), (0x04000008, 0x04000060, 'disp2d', 'BG/WIN/BLD_A'),
    (0x04000060, 0x04000064, 'gx3d-ctl', 'DISP3DCNT'), (0x04000064, 0x04000068, 'capture', 'DISPCAPCNT'),
    (0x04000068, 0x0400006C, 'disp2d', 'DISP_MMEM_FIFO'), (0x0400006C, 0x04000070, 'disp2d', 'MASTER_BRIGHT_A'),
    (0x040000B0, 0x040000E0, 'dma', 'DMAx'), (0x040000E0, 0x040000F0, 'dma', 'DMAFILL'),
    (0x04000100, 0x04000110, 'timer', 'TMx'), (0x04000130, 0x04000134, 'input', 'KEYINPUT/KEYCNT'),
    (0x04000180, 0x04000184, 'ipc', 'IPCSYNC'), (0x04000184, 0x0400018C, 'ipc', 'IPCFIFOCNT/SEND'),
    (0x040001A0, 0x040001B0, 'card', 'AUXSPI/ROMCTRL'), (0x04000204, 0x04000206, 'sys', 'EXMEMCNT'),
    (0x04000208, 0x0400020C, 'irq/vblank', 'IME'), (0x04000210, 0x04000218, 'irq/vblank', 'IE/IF'),
    (0x04000240, 0x0400024A, 'vram', 'VRAMCNT/WRAMCNT'), (0x04000280, 0x040002C0, 'math', 'DIV/SQRT'),
    (0x04000300, 0x04000302, 'sys', 'POSTFLG'), (0x04000304, 0x04000308, 'sys', 'POWCNT1'),
    (0x04000320, 0x04000400, 'gx3d-ctl', '3D render regs (edge/alpha/clear/fog/toon)'),
    (0x04000400, 0x04000440, 'gx3d-fifo', 'GXFIFO'), (0x04000440, 0x04000600, 'gx3d-cmd', 'G3 command ports'),
    (0x04000600, 0x04000700, 'gx3d-ctl', 'GXSTAT/results'), (0x04001000, 0x04001070, 'disp2d', 'engine B regs'),
    (0x04004000, 0x04005000, 'dsi', 'DSi SCFG/NDMA'), (0x04100000, 0x04100004, 'ipc', 'IPCFIFORECV'),
    (0x04100010, 0x04100014, 'card', 'card data'), (0x04800000, 0x04810000, 'wifi', 'wifi'),
]
BASES = {0x04000000: 'IO base', 0x04001000: 'IO base B'}


def classify(a):
    if a in BASES:
        return 'base', BASES[a]
    for lo, hi, sub, name in REGS:
        if lo <= a < hi:
            return sub, name
    return 'other-io', f'{a:#x}'


def main():
    p = Project()
    flt = next((a for a in sys.argv[1:] if not a.startswith('--')), None)
    show_all = '--all' in sys.argv
    by_sub = collections.defaultdict(list)
    for f in p.funcs.values():
        subs = collections.defaultdict(set)
        for a in p.mmio_in(f):
            s, n = classify(a)
            subs[s].add(f'{n}@{a:#x}' if s not in ('base',) else n)
        for s, regs in subs.items():
            by_sub[s].append((f, regs))
    for s in sorted(by_sub):
        if flt and flt not in s:
            continue
        items = sorted(by_sub[s], key=lambda x: x[0].addr)
        print(f'== {s}: {len(items)} functions')
        for f, regs in items if (show_all or flt) else items[:12]:
            print(f'   {f.name:22s} {"T" if f.thumb else "A"} {f.size:#6x} in={len(f.callers):3d} '
                  f'{" ".join(sorted(regs))[:110]}')


if __name__ == '__main__':
    main()
