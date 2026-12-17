"""Load a dsd project (config/ + extract/) for analysis.

Gives functions (with ARM/Thumb mode and size), the call graph from relocs.txt,
string references, and MMIO constants found in each function's literal pools.
Import from a script run with `.venv\\Scripts\\python.exe -I`, after adding
scripts/analysis to sys.path (see the CLI at the bottom for an example).
"""
from __future__ import annotations

import bisect
import collections
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

MODULES = {
    # name: (symbols/relocs dir, binary, base address)
    'main': ('config/arm9', 'extract/arm9/arm9.bin', 0x02000000),
    'itcm': ('config/arm9/itcm', 'extract/arm9/itcm.bin', 0x01FF8000),
    'dtcm': ('config/arm9/dtcm', 'extract/arm9/dtcm.bin', 0x027E0000),
}

_SYM = re.compile(r'^(\S+) kind:(\w+)(?:\(([^)]*)\))? addr:(0x[0-9a-f]+)')
_REL = re.compile(r'^from:(0x[0-9a-f]+) kind:(\w+) to:(0x[0-9a-f]+)(?: add:(-?0x[0-9a-f]+))? module:(\S+)')


@dataclass
class Func:
    name: str
    addr: int
    size: int
    thumb: bool
    module: str
    calls: set = field(default_factory=set)      # callee addresses
    callers: set = field(default_factory=set)    # caller function addresses

    @property
    def end(self):
        return self.addr + self.size


class Project:
    def __init__(self, root: Path = ROOT):
        self.root = root
        self.mem: list[tuple[int, bytes, str]] = []
        self.funcs: dict[int, Func] = {}
        self.syms: dict[int, str] = {}
        self.by_name: dict[str, int] = {}
        self.relocs: list[tuple[int, str, int, str]] = []
        for mod, (cfg, binp, base) in MODULES.items():
            data = (root / binp).read_bytes()
            self.mem.append((base, data, mod))
            for line in (root / cfg / 'symbols.txt').read_text().splitlines():
                m = _SYM.match(line)
                if not m:
                    continue
                name, kind, args, addr = m.group(1), m.group(2), m.group(3) or '', int(m.group(4), 16)
                self.syms[addr] = name
                self.by_name[name] = addr
                if kind == 'function':
                    a = dict(x.split('=', 1) if '=' in x else (x, True) for x in args.split(','))
                    self.funcs[addr] = Func(name, addr, int(a.get('size', '0x0'), 16), 'thumb' in a, mod)
            for line in (root / cfg / 'relocs.txt').read_text().splitlines():
                m = _REL.match(line)
                if m:
                    self.relocs.append((int(m.group(1), 16), m.group(2), int(m.group(3), 16), m.group(5)))
        self._starts = sorted(self.funcs)
        for frm, kind, to, _ in self.relocs:
            if 'call' in kind:
                f = self.func_at(frm)
                if f and to in self.funcs:
                    f.calls.add(to)
                    self.funcs[to].callers.add(f.addr)

    # ---- memory ----
    def read(self, addr: int, n: int) -> bytes:
        for base, data, _ in self.mem:
            if base <= addr < base + len(data):
                return data[addr - base:addr - base + n]
        return b''

    def u32(self, addr: int) -> int:
        b = self.read(addr, 4)
        return struct.unpack('<I', b)[0] if len(b) == 4 else 0

    def cstr(self, addr: int, maxlen: int = 200) -> str | None:
        b = self.read(addr, maxlen)
        end = b.find(b'\0')
        if end < 4:
            return None
        s = b[:end]
        if all(32 <= c < 127 or c in (9, 10, 13) for c in s):
            return s.decode('latin1')
        return None

    # ---- functions ----
    def func_at(self, addr: int) -> Func | None:
        i = bisect.bisect_right(self._starts, addr) - 1
        if i < 0:
            return None
        f = self.funcs[self._starts[i]]
        return f if addr < f.end or f.size == 0 and addr == f.addr else None

    def name(self, addr: int) -> str:
        return self.syms.get(addr, f'{addr:#010x}')

    def strings_in(self, f: Func) -> list[str]:
        out = []
        for frm, kind, to, _ in self.relocs:
            if f.addr <= frm < f.end and kind == 'load':
                s = self.cstr(to)
                if s:
                    out.append(s)
        return out

    def pool_consts(self, f: Func) -> list[int]:
        """Aligned words inside the function (literal pools and code); filter by caller."""
        b = self.read(f.addr & ~3, f.size + 4)
        return [struct.unpack_from('<I', b, i)[0] for i in range(0, len(b) - 3, 4)]

    def mmio_in(self, f: Func) -> set[int]:
        return {w for w in self.pool_consts(f) if 0x04000000 <= w < 0x04800000}


if __name__ == '__main__':
    import sys
    p = Project()
    print(f'{len(p.funcs)} functions, {len(p.relocs)} relocs')
    for a in sys.argv[1:]:
        f = p.func_at(int(a, 16))
        if not f:
            print(a, 'not in a function')
            continue
        print(f'{a} in {f.name} [{f.addr:#x}+{f.size:#x} {"T" if f.thumb else "A"}] callers={len(f.callers)}')
        print('  calls:', ', '.join(p.name(c) for c in sorted(f.calls))[:600])
        print('  strings:', p.strings_in(f)[:15])
        print('  mmio:', sorted(hex(x) for x in p.mmio_in(f)))
