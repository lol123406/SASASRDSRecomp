"""Sumo "smos" front-end scripts (FrontEnd/FrontEndScripts.sbn): list, disassemble, assemble, pack.

Every DS menu screen is a compiled smos script (sources were C:\\Depot\\SSRDSCode\\stable\\SSR\\
Scripts\\FEScripts\\<FE_x>.smos plus the shared header front_globals.smoh). The VM runs inside the
game (interpreter = ARM9 func_0206b4c0). Format, VM and natives: docs/SMOS_FORMAT.md.

Usage (repo root, .venv\\Scripts\\python.exe -I scripts\\ui\\smos.py ...):
  list                              modules in the package
  dis <module|all> [--out DIR]      assemblable listings, default extract\\smos\\<module>.txt
  asm <listing> --out FILE          one module blob
  pack <dir|listing ...> --out FILE rebuild the .sbn from edited listings (others unchanged);
                                    --out <mods>\\FrontEnd\\FrontEndScripts.sbn = a mod-folder mod
  roundtrip                         dis -> asm of every module + package must be byte-identical
  verify                            decode check (every jump/call lands on an instruction)
  natives [--out FILE]              native call census (lib:fn -> modules, argc)
  hash <name ...>                   lookup2 of names

Names: smos_names.txt (real names: lookup2, seed 0x04C11DB7, the Siff hash), smos_aliases.txt
($Descriptive names for hashes not cracked yet), smos_natives.txt (lib:fn names).
"""
import argparse
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SBN = os.path.join(ROOT, 'extract', 'files', 'FrontEnd', 'FrontEndScripts.sbn')
M32 = 0xFFFFFFFF

# --------------------------------------------------------------------------- hash

def lookup2(k: bytes, initval: int = 0x04C11DB7) -> int:
    def mix(a, b, c):
        a = (a - b - c) & M32; a ^= c >> 13
        b = (b - c - a) & M32; b ^= (a << 8) & M32
        c = (c - a - b) & M32; c ^= b >> 13
        a = (a - b - c) & M32; a ^= c >> 12
        b = (b - c - a) & M32; b ^= (a << 16) & M32
        c = (c - a - b) & M32; c ^= b >> 5
        a = (a - b - c) & M32; a ^= c >> 3
        b = (b - c - a) & M32; b ^= (a << 10) & M32
        c = (c - a - b) & M32; c ^= b >> 15
        return a, b, c
    n = len(k)
    a = b = 0x9E3779B9
    c = initval
    i = 0
    while n - i >= 12:
        a = (a + int.from_bytes(k[i:i + 4], 'little')) & M32
        b = (b + int.from_bytes(k[i + 4:i + 8], 'little')) & M32
        c = (c + int.from_bytes(k[i + 8:i + 12], 'little')) & M32
        a, b, c = mix(a, b, c)
        i += 12
    c = (c + n) & M32
    rest = k[i:]
    r = len(rest)
    if r >= 11: c = (c + (rest[10] << 24)) & M32
    if r >= 10: c = (c + (rest[9] << 16)) & M32
    if r >= 9: c = (c + (rest[8] << 8)) & M32
    if r >= 8: b = (b + (rest[7] << 24)) & M32
    if r >= 7: b = (b + (rest[6] << 16)) & M32
    if r >= 6: b = (b + (rest[5] << 8)) & M32
    if r >= 5: b = (b + rest[4]) & M32
    if r >= 4: a = (a + (rest[3] << 24)) & M32
    if r >= 3: a = (a + (rest[2] << 16)) & M32
    if r >= 2: a = (a + (rest[1] << 8)) & M32
    if r >= 1: a = (a + rest[0]) & M32
    a, b, c = mix(a, b, c)
    return c


def load_names():
    names = {}
    p = os.path.join(HERE, 'smos_names.txt')
    for path in (p, os.path.join(HERE, 'siff_names.txt')):
        if not os.path.exists(path):
            continue
        for line in open(path, encoding='utf-8'):
            line = line.strip()
            if line and not line.startswith('#'):
                names.setdefault(lookup2(line.encode('latin1')), line)
    for h, n in load_aliases().items():
        names.setdefault(h, '$' + n)
    return names


def load_aliases():
    al = {}
    p = os.path.join(HERE, 'smos_aliases.txt')
    if os.path.exists(p):
        for line in open(p, encoding='utf-8'):
            line = line.split('#', 1)[0].strip()
            if line:
                h, n = line.split(None, 1)
                al[int(h, 16)] = n.strip()
    return al


def load_natives():
    nat = {}
    p = os.path.join(HERE, 'smos_natives.txt')
    if os.path.exists(p):
        for line in open(p, encoding='utf-8'):
            line = line.split('#', 1)[0].strip()
            if not line:
                continue
            key, name = line.split(None, 1)
            lib, fn = key.split(':')
            nat[(int(lib), int(fn))] = name.strip()
    return nat

# --------------------------------------------------------------------------- container

def read_package(data):
    """smospkg2: header {magic, +08 table offset (self-relative, = 0x20), +0C count, 2 hashes,
    +20 root name (self-relative), +24 end of the name block}, then count 0x20-byte records from
    0x28: {height, left, right, parent (AVL tree, zeroed and built at load: F_02053F30),
    +10 hash, +14 name, +18 owner (= package start), +1C data} (pointers self-relative to
    their own field). The 'entry' offsets below point at a record's +10."""
    assert data[:8] == b'smospkg2', 'not a smospkg2 file'
    count = struct.unpack_from('<I', data, 0x0C)[0]
    mods = []
    for k in range(1, count + 1):
        e = 0x18 + 0x20 * k
        h, nr, pr, dr = struct.unpack_from('<IiiI', data, e)
        no = e + 4 + nr
        name = data[no:data.index(b'\0', no)].decode('latin1')
        mods.append({'name': name, 'hash': h, 'off': e + 12 + dr, 'entry': e})
    return mods


class Module:
    """smosbin: 'smosbin' 'L', then u32 fields (offsets from the module start):
    +08 size, +0C code start, +10 code size, +14 function table {n, {hash, code off}},
    +18 constant table {n, {value, type|0x80}} (relocated once at load: strings -> pointers),
    +1C sorted identifier hash table {n, hash...}, +20 stack grow step, +24 module hash,
    +28 initial stack (module variables), +2C file table (offsets to source names), +30 file count,
    +34 main source name."""

    def __init__(self, data, off, name):
        self.name = name
        assert data[off:off + 8] == b'smosbinL', name
        size = struct.unpack_from('<I', data, off + 8)[0]
        self.m = data[off:off + size]
        self.off = off
        f = struct.unpack_from('<14I', self.m, 0)
        (_, _, self.size, self.code, self.code_end, self.ftab, self.ctab, self.htab,
         self.grow, self.mhash, self.nvars, self.filetab, self.nfiles, self.srcname) = f
        m = self.m
        n = struct.unpack_from('<I', m, self.ftab)[0] if self.ftab else 0
        self.funcs = [struct.unpack_from('<II', m, self.ftab + 4 + 8 * i) for i in range(n)]
        n = struct.unpack_from('<I', m, self.ctab)[0] if self.ctab else 0
        self.consts = []
        for i in range(n):
            pos = self.ctab + 4 + 8 * i
            v, t = struct.unpack_from('<iI', m, pos)
            self.consts.append((pos, v, t))
        self.hashes = []
        if self.htab:
            n = struct.unpack_from('<I', m, self.htab)[0]
            self.hashes = list(struct.unpack_from('<%dI' % n, m, self.htab + 4))
        self.files = []
        for i in range(self.nfiles):
            o = struct.unpack_from('<I', m, self.filetab + 4 * i)[0]
            self.files.append(self.cstr(o))
        self.source = self.cstr(self.srcname)
        self.code_end = self.code + self.code_end      # header +10 = code size incl. a 0 terminator
        assert self.m[self.code_end - 1] == 0, name     # opcode 00 = end

    def cstr(self, o):
        return self.m[o:self.m.index(b'\0', o)].decode('latin1')

# --------------------------------------------------------------------------- instruction set

UNARY = ['op0', 'neg', 'tofloat', 'toint', 'touint', 'tostring', 'hashof', 'not', 'bnot']
BINARY = ['mul', 'div', 'mod', 'add', 'sub', 'shl', 'shr', 'lt', 'le', 'gt', 'ge', 'eq', 'ne',
          'band', 'bxor', 'bor', 'land', 'lor']
OPERATORS = UNARY + BINARY            # index k: opcode 0x36 + k, or 0x0D <k>

# operand codes: B = u8, b = s8, h = s16, H = u16, I = u32, i = s32, f = f32,
# z = inline C string, J = s16 jump (relative to the next instruction), C = u32 call target
# (s32, relative to the next instruction), L = s16 file + s16 line (debug info), N = s16 native id (lib << 8 | fn),
# X = u32 hash
OPS = {
    0x00: ('end', ''),
    0x01: ('pushi', 'i'), 0x02: ('pushu', 'I'), 0x03: ('pushf', 'f'),
    0x04: ('pushs', 'z'), 0x05: ('pushs_at', 'J'),
    0x06: ('dup', 'I'), 0x07: ('dup', 'B'), 0x08: ('dup', 'h'),          # copy of stack[sp - n]
    0x09: ('pushk', 'h'), 0x58: ('pushk', 'B'),                         # constant table entry
    0x0A: ('pusharg', 'I'), 0x0B: ('pusharg', 'B'), 0x0C: ('pusharg', 'h'),  # stack[fp + n]
    0x0D: ('op', 'B'),
    0x0E: ('put', 'I'), 0x0F: ('put', 'B'), 0x10: ('put', 'h'),          # pop into stack[sp - n]
    0x12: ('native', 'BN'), 0x32: ('native', 'BNL'),
    0x13: ('jt', 'J'), 0x14: ('jf', 'J'), 0x15: ('jmp', 'J'),
    0x16: ('print', 'B'), 0x17: ('push0', ''), 0x18: ('pop', ''), 0x19: ('popn1', 'B'),
    0x1A: ('call', 'BC'), 0x34: ('call', 'BCL'),
    0x1B: ('ret', ''), 0x59: ('ret2', ''),
    0x1C: ('call_missing', 'BI'), 0x35: ('call_missing', 'BIL'),
    0x1D: ('exit', ''), 0x33: ('exit', 'L'),
    0x1E: ('argn', ''), 0x1F: ('len', ''), 0x20: ('typeof', ''),
    0x22: ('new', 'BBI'), 0x23: ('index', ''), 0x24: ('setpath', 'Bh'),
    0x25: ('error', ''), 0x26: ('error', 'I'),
    0x27: ('setvar', 'h'), 0x28: ('setpathv', 'Bh'), 0x29: ('getvar', 'h'), 0x57: ('getvar', 'B'),
    0x2A: ('setindex', ''),
    0x2B: ('pushsh', 'z'), 0x2C: ('pushsh_at', 'J'),
    0x2D: ('setglobal', 'X'), 0x2E: ('setglobalpath', 'BX'), 0x2F: ('getglobal', 'X'),
    0x31: ('pushnil', ''),
    0x51: ('pushi', 'b'), 0x52: ('pushi', 'h'), 0x53: ('pushi', 'B'), 0x54: ('pushi', 'H'),
    0x55: ('pushu', 'B'), 0x56: ('pushu', 'h'),
    0x5A: ('next', ''),
    0x5B: ('calldyn', 'B'), 0x5C: ('calldyn', 'BL'),
    0x5D: ('pushhash', 'X'),
}
for _k, _n in enumerate(OPERATORS):
    OPS[0x36 + _k] = (_n, '')


class Insn:
    __slots__ = ('pc', 'op', 'mn', 'args', 'size', 'target', 'line')

    def __init__(self, pc, op, mn, args, size, target, line):
        self.pc, self.op, self.mn, self.args, self.size = pc, op, mn, args, size
        self.target, self.line = target, line


def decode(mod):
    """Linear sweep of [code, code_end): returns list of Insn (pc = code offset)."""
    m, base, end = mod.m, mod.code, mod.code_end
    out = []
    pc = 0
    while base + pc < end:
        p = base + pc
        op = m[p]
        if op not in OPS:
            raise ValueError('%s: bad opcode 0x%02x at code+0x%x' % (mod.name, op, pc))
        mn, fmt = OPS[op]
        q = p + 1
        args = []
        target = None
        line = None
        for c in fmt:
            if c == 'B': args.append(m[q]); q += 1
            elif c == 'b': args.append(struct.unpack_from('<b', m, q)[0]); q += 1
            elif c in 'hN': args.append(struct.unpack_from('<h', m, q)[0]); q += 2
            elif c == 'H': args.append(struct.unpack_from('<H', m, q)[0]); q += 2
            elif c in 'IX': args.append(struct.unpack_from('<I', m, q)[0]); q += 4
            elif c == 'C': args.append(struct.unpack_from('<i', m, q)[0]); q += 4
            elif c == 'i': args.append(struct.unpack_from('<i', m, q)[0]); q += 4
            elif c == 'f': args.append(struct.unpack_from('<f', m, q)[0]); q += 4
            elif c == 'z':
                e = m.index(b'\0', q); args.append(m[q:e].decode('latin1')); q = e + 1
            elif c == 'J':
                rel = struct.unpack_from('<h', m, q)[0]; q += 2
                target = q - base + rel; args.append(target)
            elif c == 'L':
                line = struct.unpack_from('<hh', m, q); q += 4
            else:
                raise AssertionError(c)
        if 'C' in fmt:                # relative to the end of the whole instruction
            target = q - base + args[1]
            args[1] = target
        if op == 0x0D:
            mn = OPERATORS[args[0]] if args[0] < len(OPERATORS) else 'op%d' % args[0]
        out.append(Insn(pc, op, mn, args, q - p, target, line))
        pc = q - base
    return out

# --------------------------------------------------------------------------- listing

def fmt_value(v, t, names):
    if t == 2:
        return str(v)
    if t == 3:
        return 'u:%s' % hname(v & M32, names)
    if t == 4:
        return '#%s' % hname(v & M32, names)
    if t == 1:
        return 'f:%r' % struct.unpack('<f', struct.pack('<i', v))[0]
    if t == 0:
        return 'nil'
    raise ValueError('constant type %d' % t)


def hname(h, names):
    n = names.get(h)
    return n if n else '0x%08x' % h


def qstr(s):
    """Listing form of a string: raw "..." unless it holds a quote or a control character."""
    if '"' in s or any(ord(c) < 0x20 or ord(c) > 0x7E for c in s):
        return 'j' + json.dumps(s)
    return '"%s"' % s


def obj_text(m, p, v, t, names, depth=0):
    """Text of a stored value (constant table entry or array item) at m[p] = {v, t}."""
    tt = t & 0x7F
    if tt in (5, 6):
        return qstr(m[p + v:m.index(b'\0', p + v)].decode('latin1'))
    if tt == 8:
        a = p + v
        n, cap, tag, tag2 = struct.unpack_from('<IIiI', m, a)
        assert (tag, tag2) == (9, 0xFFFF) and cap == n, hex(a)
        items = []
        for i in range(n):
            q = a + 16 + 8 * i
            iv, it = struct.unpack_from('<iI', m, q)
            items.append(obj_text(m, q, iv, it, names, depth + 1))
        return '[' + ', '.join(items) + ']'
    if tt == 9:                       # map: {pairs, 0, 9, 0xFFFF, {key item, value item} x pairs}
        a = p + v
        n, z, tag, tag2 = struct.unpack_from('<IIiI', m, a)
        assert (z, tag, tag2) == (0, 9, 0xFFFF), hex(a)
        items = []
        for i in range(n):
            q = a + 16 + 16 * i
            kv, kt, vv, vt = struct.unpack_from('<iIiI', m, q)
            items.append('%s: %s' % (obj_text(m, q, kv, kt, names, depth + 1),
                                     obj_text(m, q + 8, vv, vt, names, depth + 1)))
        return '{' + ', '.join(items) + '}'
    return fmt_value(v, tt, names)


def const_text(mod, k, names):
    pos, v, t = mod.consts[k]
    return obj_text(mod.m, pos, v, t, names)


# variants: opcode -> listing mnemonic when it is not the assembler's default choice
VARIANT = {0x06: 'dup.32', 0x08: 'dup.16', 0x09: 'pushk.16', 0x0A: 'pusharg.32', 0x0C: 'pusharg.16',
           0x0E: 'put.32', 0x10: 'put.16', 0x29: 'getvar.16', 0x59: 'ret2'}


def disasm_text(mod, names, natives):
    ins = decode(mod)
    starts = {i.pc: i for i in ins}
    pcs = sorted(starts)
    labels = {}
    fnames = {}
    for h, o in mod.funcs:
        fnames[o] = hname(h, names)
    import bisect

    def ref(t):
        """Label (+offset when the target is inside an instruction, e.g. a reused string)."""
        if t in starts:
            if t not in fnames:
                labels.setdefault(t, 'L_%04x' % t)
            return fnames.get(t) or labels[t]
        k = pcs[bisect.bisect_right(pcs, t) - 1]
        if k not in fnames:
            labels.setdefault(k, 'L_%04x' % k)
        return '%s+%d' % (fnames.get(k) or labels[k], t - k)
    body = []
    for i in ins:
        a = i.args
        op = i.op
        if op in (0x12, 0x32):
            lib, fn = (a[1] >> 8) & 0xFF, a[1] & 0xFF
            txt = 'native %s %d' % (natives.get((lib, fn), 'n%d_%d' % (lib, fn)), a[0])
        elif op in (0x1A, 0x34):
            txt = 'call %s %d' % (ref(a[1]), a[0])
        elif op in (0x13, 0x14, 0x15, 0x05, 0x2C):
            txt = '%s %s' % (i.mn, ref(i.target))
        elif op in (0x2D, 0x2F, 0x5D, 0x02):
            txt = '%s %s' % (i.mn, hname(a[0], names))
        elif op == 0x2E:
            txt = '%s %d %s' % (i.mn, a[0], hname(a[1], names))
        elif op == 0x22:
            txt = 'new %s %d' % ({8: 'array', 9: 'map'}.get(a[0], 'type%d' % a[0]), a[2]) + ('' if a[1] == 0 else ' %d' % a[1])
        elif op in (0x04, 0x2B):
            txt = '%s %s' % (i.mn, qstr(a[0]))
        elif op in (0x09, 0x58):
            txt = '%s k%d' % (VARIANT.get(op, 'pushk'), a[0])
        elif op in (0x1C, 0x35):
            txt = 'call_missing %s %d' % (hname(a[1], names), a[0])
        elif op == 0x0D:
            txt = '%s.x' % i.mn
        elif op == 0x03:
            txt = 'pushf %r' % a[0]
        elif op == 0x01:
            txt = 'pushi.32 %d' % a[0] if -0x8000 <= a[0] <= 0xFFFF else 'pushi %d' % a[0]
        elif op in (0x51, 0x52, 0x53, 0x54):
            txt = 'pushi %d' % a[0]
            if pick_pushi(a[0]) != op:
                txt = 'pushi.%02x %d' % (op, a[0])
        elif op in (0x55, 0x56):
            txt = 'pushu %d' % a[0]
            if pick_pushu(a[0]) != op:
                txt = 'pushu.%02x %d' % (op, a[0])
        else:
            mn = VARIANT.get(op, i.mn)
            txt = mn + ('' if not a else ' ' + ' '.join(str(x) for x in a))
        if i.line:
            txt = '%-44s ; @%d:%d' % (txt, i.line[0], i.line[1])
        body.append((i.pc, txt))
    L = []
    L.append('; smos listing (scripts/ui/smos.py). Edit, then: smos.py pack <dir> --out <mods>\\FrontEnd\\FrontEndScripts.sbn')
    L.append('; source %s' % mod.source)
    L.append('; files: %s' % ', '.join('%d=%s' % (k, os.path.basename(f.replace('\\', '/')))
                                         for k, f in enumerate(mod.files)))
    L.append('; module hash %s, exported: %s' % (hname(mod.mhash, names),
             ', '.join(hname(h, names) for h, o in mod.funcs) or '-'))
    L.append('; identifiers (%d): %s' % (len(mod.hashes), ' '.join(hname(h, names) for h in mod.hashes)))
    L.append('.module %s' % mod.name)
    L.append('.vars %d' % mod.nvars)
    for k in range(len(mod.consts)):
        L.append('.const k%d = %s' % (k, const_text(mod, k, names)))
    L.append('')
    for pc, txt in body:
        if pc in fnames:
            L.append('')
            L.append('%s:' % fnames[pc])
        if pc in labels:
            L.append('%s:' % labels[pc])
        L.append('  %04x  %s' % (pc, txt))
    return '\n'.join(L) + '\n'


def pick_pushi(v):
    if -0x80 <= v <= 0x7F: return 0x51
    if 0 <= v <= 0xFF: return 0x53
    if -0x8000 <= v <= 0x7FFF: return 0x52
    if 0 <= v <= 0xFFFF: return 0x54
    return 0x01


def pick_pushu(v):
    if 0 <= v <= 0xFF: return 0x55
    if -0x8000 <= v <= 0x7FFF: return 0x56
    return 0x02

# --------------------------------------------------------------------------- assembler

class AsmError(Exception):
    pass


_ALIAS = None


def parse_hash(tok):
    global _ALIAS
    if re.fullmatch(r'0x[0-9a-fA-F]+', tok):
        return int(tok, 16)
    if tok.startswith('$'):
        if _ALIAS is None:
            _ALIAS = {n: h for h, n in load_aliases().items()}
        if tok[1:] not in _ALIAS:
            raise AsmError('unknown alias %s (scripts/ui/smos_aliases.txt)' % tok)
        return _ALIAS[tok[1:]]
    return lookup2(tok.encode('latin1'))


def parse_string(s, i):
    """Parse a listing string at s[i] ('"..."' raw or 'j"..."' JSON); returns (str, next index)."""
    if s.startswith('j"', i):
        dec = json.JSONDecoder()
        v, e = dec.raw_decode(s, i + 1)
        return v, e
    if s[i] != '"':
        raise AsmError('string expected: %s' % s[i:])
    e = s.index('"', i + 1)
    return s[i + 1:e], e + 1


def parse_literal(s, i=0):
    """Constant literal: [a, b, ...] | "str" | j"str" | int | u:HASH | #HASH | f:FLOAT | nil.
    Returns ((type, value), next index); arrays are (8, [items])."""
    while s[i] == ' ': i += 1
    if s[i] == '[':
        items = []
        i += 1
        while True:
            while s[i] == ' ': i += 1
            if s[i] == ']': return (8, items), i + 1
            it, i = parse_literal(s, i)
            items.append(it)
            while s[i] == ' ': i += 1
            if s[i] == ',': i += 1
    if s[i] == '{':
        pairs = []
        i += 1
        while True:
            while s[i] == ' ': i += 1
            if s[i] == '}': return (9, pairs), i + 1
            k, i = parse_literal(s, i)
            while s[i] == ' ': i += 1
            if s[i] != ':': raise AsmError('map: ":" expected at %s' % s[i:])
            v, i = parse_literal(s, i + 1)
            pairs.append((k, v))
            while s[i] == ' ': i += 1
            if s[i] == ',': i += 1
    if s[i] == '"' or s.startswith('j"', i):
        v, i = parse_string(s, i)
        return (6, v), i
    m = re.compile(r'(u:|#|f:)?([^\s,\]\}:]+)').match(s, i)
    pre, tok = m.group(1), m.group(2)
    if pre == 'u:': return (3, parse_hash(tok)), m.end()
    if pre == '#': return (4, parse_hash(tok)), m.end()
    if pre == 'f:': return (1, struct.unpack('<i', struct.pack('<f', float(tok)))[0]), m.end()
    if tok == 'nil': return (0, 0), m.end()
    return (2, int(tok, 0)), m.end()


def serialize_obj(out, item_pos, lit):
    """Append the payload of lit (a string or array) to bytearray out; returns the self-relative value."""
    t, v = lit
    while len(out) % 4: out.append(0)
    at = len(out)
    if t == 6:
        out += v.encode('latin1') + b'\0'
        return at - item_pos
    if t == 9:                        # keys keep the listing's order (the game's are sorted by hash)
        n = len(v)
        out += struct.pack('<IIiI', n, 0, 9, 0xFFFF)
        flat = [x for kv in v for x in kv]
    else:
        assert t == 8
        n = len(v)
        out += struct.pack('<IIiI', n, n, 9, 0xFFFF)
        flat = v
    base = len(out)
    out += bytes(8 * len(flat))
    for k, it in enumerate(flat):
        p = base + 8 * k
        it_t, it_v = it
        if it_t in (6, 8, 9):
            rel = serialize_obj(out, p, it)
        else:
            rel = it_v
        struct.pack_into('<II', out, p, rel & M32, it_t | 0x80)
    return at - item_pos


def lit_text(lit, names):
    t, v = lit
    if t == 8: return '[' + ', '.join(lit_text(x, names) for x in v) + ']'
    if t == 9: return '{' + ', '.join('%s: %s' % (lit_text(a, names), lit_text(b, names)) for a, b in v) + '}'
    if t == 6: return qstr(v)
    return fmt_value(v, t, names)


ASM_FIXED = {  # mnemonic -> (opcode, operand codes) for one-encoding instructions
    'end': (0x00, ''), 'pushs': (0x04, 'z'), 'pushsh': (0x2B, 'z'), 'pushs_at': (0x05, 'J'), 'pushsh_at': (0x2C, 'J'),
    'jt': (0x13, 'J'), 'jf': (0x14, 'J'), 'jmp': (0x15, 'J'), 'print': (0x16, 'B'), 'push0': (0x17, ''),
    'pop': (0x18, ''), 'popn1': (0x19, 'B'), 'ret': (0x1B, ''), 'ret2': (0x59, ''), 'argn': (0x1E, ''),
    'len': (0x1F, ''), 'typeof': (0x20, ''), 'index': (0x23, ''), 'setpath': (0x24, 'Bh'),
    'setvar': (0x27, 'h'), 'setpathv': (0x28, 'Bh'), 'setindex': (0x2A, ''), 'setglobal': (0x2D, 'X'),
    'setglobalpath': (0x2E, 'BX'), 'getglobal': (0x2F, 'X'), 'pushnil': (0x31, ''), 'next': (0x5A, ''),
    'pushhash': (0x5D, 'X'), 'pushf': (0x03, 'f'), 'pushu.32': (0x02, 'X'),
    'dup': (0x07, 'B'), 'dup.32': (0x06, 'I'), 'dup.16': (0x08, 'h'),
    'pushk': (0x58, 'K'), 'pushk.16': (0x09, 'K'),
    'pusharg': (0x0B, 'B'), 'pusharg.32': (0x0A, 'I'), 'pusharg.16': (0x0C, 'h'),
    'put': (0x0F, 'B'), 'put.32': (0x0E, 'I'), 'put.16': (0x10, 'h'),
    'getvar': (0x57, 'B'), 'getvar.16': (0x29, 'h'), 'pushi.32': (0x01, 'i'),
}
for _k, _n in enumerate(OPERATORS):
    ASM_FIXED[_n] = (0x36 + _k, '')


def assemble(text, natives_by_name, base_mod):
    """Listing text -> module bytes. base_mod (the original Module of the same name) supplies the
    data block (function/constant/identifier/file tables), relocated as one piece."""
    lines = text.splitlines()
    name = None
    nvars = None
    consts = {}
    items = []        # (kind, payload): ('label', name) | ('ins', (mn, args, line, lineno))
    for ln, raw in enumerate(lines, 1):
        s = raw.rstrip()
        if not s.strip() or s.lstrip().startswith(';'):
            continue
        st = s.strip()
        if st.startswith('.module'):
            name = st.split()[1]; continue
        if st.startswith('.vars'):
            nvars = int(st.split()[1]); continue
        if st.startswith('.base'):
            continue                  # new module: data block borrowed from another (see cmd_pack)
        if st.startswith('.const'):
            m = re.match(r'\.const\s+k(\d+)\s*=\s*(.*)$', st)
            lit, e = parse_literal(m.group(2))
            consts[int(m.group(1))] = lit
            continue
        if re.fullmatch(r'[A-Za-z_0-9.+@\\]+:', st):
            items.append(('label', st[:-1])); continue
        # instruction: optional leading hex pc, mnemonic, operands, '; @f:l' debug info
        m = re.match(r'(?:[0-9a-f]{4,}\s+)?(\S+)\s*(.*)$', st)
        mn, rest = m.group(1), m.group(2)
        args = []
        i = 0
        while i < len(rest):
            c = rest[i]
            if c == ' ': i += 1; continue
            if c == ';': break
            if c == '"' or rest.startswith('j"', i):
                v, i = parse_string(rest, i); args.append(('s', v)); continue
            m2 = re.compile(r'[^\s;]+').match(rest, i)
            args.append(('t', m2.group())); i = m2.end()
        line = None
        lm = re.search(r';\s*@(-?\d+):(-?\d+)', rest)
        if lm:
            line = (int(lm.group(1)), int(lm.group(2)))
        items.append(('ins', (mn, args, line, ln)))
    if name is None:
        raise AsmError('missing .module line')
    if base_mod is None:
        raise AsmError('no original module %s (a new module needs ".base <module>")' % name)

    def tok(a, ln):
        if a[0] != 't': raise AsmError('line %d: unexpected string' % ln)
        return a[1]

    def num(a, ln):
        return int(tok(a, ln), 0)

    # pass 1: choose encodings, compute sizes
    enc = []          # (opcode, fmt, values, line, ln)
    pc = 0
    labpc = {}
    for kind, pl in items:
        if kind == 'label':
            if pl in labpc: raise AsmError('duplicate label %s' % pl)
            labpc[pl] = pc; continue
        mn, args, line, ln = pl
        vals = []
        if mn == 'native':
            nm = tok(args[0], ln)
            m = re.fullmatch(r'n(\d+)_(\d+)', nm)
            nid = (int(m.group(1)) << 8 | int(m.group(2))) if m else natives_by_name.get(nm)
            if nid is None: raise AsmError('line %d: unknown native %s' % (ln, nm))
            op, fmt, vals = (0x32, 'BNL', [num(args[1], ln), nid]) if line else (0x12, 'BN', [num(args[1], ln), nid])
        elif mn == 'call':
            op, fmt = (0x34, 'BCL') if line else (0x1A, 'BC')
            vals = [num(args[1], ln), tok(args[0], ln)]
        elif mn == 'call_missing':
            op, fmt = (0x35, 'BIL') if line else (0x1C, 'BI')
            vals = [num(args[1], ln), parse_hash(tok(args[0], ln))]
        elif mn == 'exit':
            op, fmt = (0x33, 'L') if line else (0x1D, '')
        elif mn == 'calldyn':
            op, fmt = (0x5C, 'BL') if line else (0x5B, 'B')
            vals = [num(args[0], ln)]
        elif mn == 'error':
            op, fmt = (0x26, 'I') if args else (0x25, '')
            vals = [num(args[0], ln)] if args else []
        elif mn == 'new':
            kind_ = tok(args[0], ln)
            ty = {'array': 8, 'map': 9}.get(kind_) or int(kind_[4:])
            op, fmt = 0x22, 'BBI'
            vals = [ty, num(args[2], ln) if len(args) > 2 else 0, num(args[1], ln)]
        elif mn == 'pushi':
            v = num(args[0], ln); op = pick_pushi(v)
            fmt = {0x51: 'b', 0x53: 'B', 0x52: 'h', 0x54: 'H', 0x01: 'i'}[op]; vals = [v]
        elif re.fullmatch(r'pushi\.[0-9a-f]{2}', mn):
            op = int(mn[6:], 16); fmt = OPS[op][1]; vals = [num(args[0], ln)]
        elif mn == 'pushu':
            t = tok(args[0], ln)
            if re.fullmatch(r'-?\d+', t):
                v = int(t); op = pick_pushu(v); fmt = {0x55: 'B', 0x56: 'h', 0x02: 'I'}[op]; vals = [v & M32 if op == 0x02 else v]
            else:
                op, fmt, vals = 0x02, 'I', [parse_hash(t)]
        elif re.fullmatch(r'pushu\.[0-9a-f]{2}', mn):
            op = int(mn[6:], 16); fmt = OPS[op][1]; vals = [num(args[0], ln)]
        elif mn.endswith('.x') and mn[:-2] in OPERATORS:
            op, fmt, vals = 0x0D, 'B', [OPERATORS.index(mn[:-2])]
        elif mn in ASM_FIXED:
            op, fmt = ASM_FIXED[mn]
            for c, a in zip(fmt, args):
                if c == 'z': vals.append(a[1])
                elif c == 'J': vals.append(tok(a, ln))
                elif c == 'X': vals.append(parse_hash(tok(a, ln)))
                elif c == 'f': vals.append(float(tok(a, ln)))
                elif c == 'K': vals.append(int(tok(a, ln).lstrip('k')))
                else: vals.append(num(a, ln))
            fmt = fmt.replace('K', 'B' if op == 0x58 else 'h')
            if len(vals) != len(fmt): raise AsmError('line %d: %s needs %d operands' % (ln, mn, len(fmt)))
        else:
            raise AsmError('line %d: unknown mnemonic %s' % (ln, mn))
        size = 1
        for c in fmt:
            size += {'B': 1, 'b': 1, 'h': 2, 'H': 2, 'N': 2, 'I': 4, 'i': 4, 'X': 4, 'C': 4, 'f': 4, 'J': 2, 'L': 4}.get(c, 0)
            if c == 'z':              # only ever the sole operand
                size += len(vals[0].encode('latin1')) + 1
        enc.append((pc, op, fmt, vals, line, ln, size))
        pc += size

    def resolve(r, ln):
        m = re.fullmatch(r'(.+?)(?:\+(\d+))?', r)
        if m.group(1) not in labpc: raise AsmError('line %d: unknown label %s' % (ln, r))
        return labpc[m.group(1)] + int(m.group(2) or 0)

    code = bytearray()
    for pc0, op, fmt, vals, line, ln, size in enc:
        code.append(op)
        vi = 0
        for c in fmt:
            if c == 'L':
                code += struct.pack('<hh', *line); continue
            v = vals[vi]; vi += 1
            if c == 'B': code += struct.pack('<B', v)
            elif c == 'b': code += struct.pack('<b', v)
            elif c in 'hN': code += struct.pack('<h', v)
            elif c == 'H': code += struct.pack('<H', v)
            elif c in 'IX': code += struct.pack('<I', v & M32)
            elif c == 'i': code += struct.pack('<i', v)
            elif c == 'f': code += struct.pack('<f', v)
            elif c == 'z': code += v.encode('latin1') + b'\0'
            elif c == 'J':
                rel = resolve(v, ln) - (pc0 + size)
                if not -0x8000 <= rel <= 0x7FFF: raise AsmError('line %d: jump out of range' % ln)
                code += struct.pack('<h', rel)
            elif c == 'C':
                code += struct.pack('<i', resolve(v, ln) - (pc0 + size))
        if len(code) != pc0 + size:
            raise AsmError('line %d: size mismatch' % ln)
    return build_module(base_mod, bytes(code), labpc, consts, nvars, name)


def build_module(bm, code, labpc, consts, nvars, name=None):
    name = name or bm.name
    m = bm.m
    offs = [o for o in (bm.ftab, bm.ctab, bm.htab, bm.filetab, bm.srcname) if o]
    dstart = min(offs)
    assert dstart >= bm.code_end and not any(m[bm.code_end:dstart]), bm.name
    out = bytearray(m[:bm.code]) + code
    while len(out) % 4: out.append(0)
    delta = len(out) - dstart
    out += m[dstart:]
    hdr = list(struct.unpack_from('<14I', out, 0))
    hdr[4] = len(code)
    for k in (5, 6, 7, 11, 13):
        if hdr[k]: hdr[k] += delta
    if nvars is not None: hdr[10] = nvars
    if name != bm.name:               # new module built on another's data block: own hash
        hdr[9] = lookup2(name.encode('latin1'))
    struct.pack_into('<14I', out, 0, *hdr)
    for i in range(bm.nfiles):
        p = hdr[11] + 4 * i
        struct.pack_into('<I', out, p, struct.unpack_from('<I', out, p)[0] + delta)
    names = load_names()
    for i, (h, o) in enumerate(bm.funcs):
        nm = hname(h, names)
        if nm not in labpc:
            raise AsmError('%s: exported function %s has no label' % (bm.name, nm))
        struct.pack_into('<II', out, hdr[5] + 4 + 8 * i, h, labpc[nm])
    # constants: unchanged ones keep their bytes; edited/new ones are appended
    n_old = len(bm.consts)
    changed = {k: lit for k, lit in consts.items()
               if k >= n_old or lit_text(lit, names) != const_text(bm, k, names)}
    if changed:
        n_new = max([n_old - 1] + list(consts)) + 1
        if n_new > n_old:            # grow: a new table at the end, old entries re-pointed
            while len(out) % 4: out.append(0)
            tab = len(out)
            out += struct.pack('<I', n_new) + bytes(8 * n_new)
            for k in range(n_old):
                op_ = hdr[6] + 4 + 8 * k
                v, t = struct.unpack_from('<iI', out, op_)
                np_ = tab + 4 + 8 * k
                struct.pack_into('<iI', out, np_, v + (op_ - np_) if (t & 0x7F) in (5, 6, 8, 9) else v, t)
            hdr[6] = tab
            struct.pack_into('<14I', out, 0, *hdr)
        for k, lit in sorted(changed.items()):
            p = hdr[6] + 4 + 8 * k
            t, v = lit
            if t in (6, 8, 9):
                rel = serialize_obj(out, p, lit)
                struct.pack_into('<iI', out, p, rel, t | 0x80)
            else:
                struct.pack_into('<II', out, p, v & M32, t | 0x80)
    struct.pack_into('<I', out, 8, len(out))
    return bytes(out)


# Modules a new screen may replace (pack: new modules take over these records). The game's loader
# does not accept more records than the original 79 (tested: any extra record blanks the front end,
# renaming one in place works), so new screens reuse the slots of the Nintendo WFC screens, which
# the port retires (online is stripped; their entry points are replaced by the port's screens), and
# FE_network_menu, which nothing references. Order = preference.
FREE_SLOTS = ['FE_network_menu', 'FE_WFC_TrackVote', 'FE_WFC_PlyrSearch', 'FE_WFC_JoinCreate',
              'FE_WFC_LobbyServer', 'FE_WFC_Charsel', 'FE_WFC_Connect', 'FE_NWFC_menu']


def pack_package(data, pk, blobs, new_mods=()):
    """Rebuild smospkg2: original header/table/names, module blobs in original order, 4-aligned.
    blobs: {first entry name of a blob: new bytes}. new_mods: [(name, bytes)]: each takes over a
    FREE_SLOTS record whose name is at least as long (hash and name rewritten in place)."""
    data = bytearray(data)
    blobs = dict(blobs)
    pk = [dict(e) for e in pk]
    used = {e['name'] for e in pk}
    for nm, blob in new_mods:
        if nm in used:
            raise SystemExit('pack: module %s already exists' % nm)
        cands = [e for s_ in FREE_SLOTS for e in pk if e['name'] == s_ and len(s_) >= len(nm)
                 and sum(1 for x in pk if x['off'] == e['off']) == 1]
        if not cands:
            raise SystemExit('pack: no free module slot for %s (name <= %d chars; slots: %s)'
                             % (nm, max(len(x) for x in FREE_SLOTS), ', '.join(FREE_SLOTS)))
        e = cands[0]
        print('slot: %s replaces %s' % (nm, e['name']))
        no = e['entry'] + 4 + struct.unpack_from('<i', data, e['entry'] + 4)[0]
        old = e['name']
        blobs.pop(old, None)          # (a stripped or edited copy of the retired screen)
        data[no:no + len(old)] = nm.encode('latin1') + bytes(len(old) - len(nm))
        struct.pack_into('<I', data, e['entry'], lookup2(nm.encode('latin1')))
        e['name'] = nm
        blobs[nm] = blob
    order = sorted({e['off'] for e in pk})
    first = order[0]
    out = bytearray(data[:first])
    newoff = {}
    owner = {}
    for e in sorted(pk, key=lambda e: e['off']):
        owner.setdefault(e['off'], e['name'])
    for i, off in enumerate(order):
        while len(out) % 4: out.append(0)
        newoff[off] = len(out)
        nm = owner[off]
        if nm in blobs:
            out += blobs[nm]
        else:
            size = struct.unpack_from('<I', data, off + 8)[0]
            out += data[off:off + size]
    end_old = order[-1] + struct.unpack_from('<I', data, order[-1] + 8)[0]
    out += data[end_old:] if end_old < len(data) and not blobs.get(owner[order[-1]]) else b''
    for e in pk:
        f = e['entry'] + 12
        struct.pack_into('<i', out, f, newoff[e['off']] - f)
    return bytes(out)

# --------------------------------------------------------------------------- commands

def load_all(path=SBN):
    data = open(path, 'rb').read()
    pk = read_package(data)
    seen = {}
    mods = []
    for e in pk:
        if e['off'] in seen:          # aliases share one blob
            continue
        seen[e['off']] = e['name']
        mods.append(Module(data, e['off'], e['name']))
    return data, pk, mods


def cmd_list(args):
    data, pk, mods = load_all()
    for e in sorted(pk, key=lambda e: e['off']):
        print('%-34s off 0x%06x hash %08x' % (e['name'], e['off'], e['hash']))


def cmd_dis(args):
    names, natives = load_names(), load_natives()
    data, pk, mods = load_all()
    os.makedirs(args.out, exist_ok=True)
    for mod in mods:
        if args.module != 'all' and mod.name != args.module:
            continue
        p = os.path.join(args.out, mod.name + '.txt')
        open(p, 'w', encoding='utf-8').write(disasm_text(mod, names, natives))
        print('wrote', p)


def natives_by_name():
    return {v: (k[0] << 8 | k[1]) for k, v in load_natives().items()}


def cmd_asm(args):
    data, pk, mods = load_all()
    by = {m.name: m for m in mods}
    text = open(args.listing, encoding='utf-8').read()
    nm = re.search(r'^\.module\s+(\S+)', text, re.M).group(1)
    blob = assemble(text, natives_by_name(), by.get(nm))
    open(args.out, 'wb').write(blob)
    print('%s: %d bytes -> %s' % (nm, len(blob), args.out))


DEBUG_INFO = re.compile(r';\s*@-?\d+:-?\d+')    # '; @file:line' = the debug opcode variants


def cmd_pack(args):
    """Assemble every *.txt listing in the given dirs/files, rebuild the package."""
    data, pk, mods = load_all()
    by = {m.name: m for m in mods}
    nbn = natives_by_name()
    blobs = {}
    files = []
    for src in args.src:
        if os.path.isdir(src):
            files += [os.path.join(src, f) for f in sorted(os.listdir(src)) if f.endswith('.txt') and not f.startswith('_')]
        else:
            files.append(src)
    new_mods = []
    texts = [open(f, encoding='utf-8').read() for f in files]
    if args.strip_debug:
        given = {re.search(r'^\.module\s+(\S+)', t, re.M).group(1) for t in texts if re.search(r'^\.module', t, re.M)}
        names, natives = load_names(), load_natives()
        texts += [disasm_text(m, names, natives) for m in mods if m.name not in given]
        texts = [DEBUG_INFO.sub('', t) for t in texts]
    for f, text in zip(files + ['(rom)'] * (len(texts) - len(files)), texts):
        m = re.search(r'^\.module\s+(\S+)', text, re.M)
        if not m:
            continue
        nm = m.group(1)
        if nm in by:
            blob = assemble(text, nbn, by[nm])
            if blob != by[nm].m:
                blobs[nm] = blob
                if f != '(rom)':
                    print('changed:', nm, '%d -> %d bytes' % (len(by[nm].m), len(blob)))
            continue
        b = re.search(r'^\.base\s+(\S+)', text, re.M)
        if not b or b.group(1) not in by:
            raise SystemExit('%s: new module %s needs ".base <existing module>"' % (f, nm))
        blob = assemble(text, nbn, by[b.group(1)])
        new_mods.append((nm, blob))
        print('new:', nm, '%d bytes (data block of %s)' % (len(blob), b.group(1)))
    out = pack_package(data, pk, blobs, new_mods)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    open(args.out, 'wb').write(out)
    print('wrote %s (%d bytes, %d modules changed, %d added)' % (args.out, len(out), len(blobs), len(new_mods)))


def cmd_roundtrip(args):
    """dis -> asm for every module must give the original bytes; pack with all modules too."""
    names, natives = load_names(), load_natives()
    nbn = natives_by_name()
    data, pk, mods = load_all()
    bad = 0
    blobs = {}
    for mod in mods:
        try:
            blob = assemble(disasm_text(mod, names, natives), nbn, mod)
        except AsmError as e:
            print('FAIL', mod.name, e); bad += 1; continue
        if blob != mod.m:
            n = min(len(blob), len(mod.m))
            d = next((i for i in range(n) if blob[i] != mod.m[i]), n)
            print('FAIL %s: differs at 0x%x (len %d vs %d)' % (mod.name, d, len(blob), len(mod.m))); bad += 1
        blobs[mod.name] = blob
    if pack_package(data, pk, blobs) != data:
        print('FAIL package rebuild differs'); bad += 1
    print('%d modules round-tripped, %d failures' % (len(mods), bad))
    return 1 if bad else 0


def cmd_verify(args):
    data, pk, mods = load_all()
    bad = 0
    for mod in mods:
        try:
            ins = decode(mod)
        except ValueError as e:
            print('FAIL', e); bad += 1; continue
        starts = {i.pc for i in ins}
        end = mod.code_end - mod.code
        for i in ins:
            if i.target is not None and i.op not in (0x05, 0x2C) and i.target not in starts:
                print('FAIL %s: %s at %04x -> %04x not an instruction' % (mod.name, i.mn, i.pc, i.target)); bad += 1
        for h, o in mod.funcs:
            if o not in starts:
                print('FAIL %s: function %08x at %04x' % (mod.name, h, o)); bad += 1
    print('%d modules, %d failures' % (len(mods), bad))
    return 1 if bad else 0


def cmd_natives(args):
    natives = load_natives()
    data, pk, mods = load_all()
    use = {}
    for mod in mods:
        for i in decode(mod):
            if i.op in (0x12, 0x32):
                key = ((i.args[1] >> 8) & 0xFF, i.args[1] & 0xFF)
                u = use.setdefault(key, [set(), set(), 0])
                u[0].add(mod.name); u[1].add(i.args[0]); u[2] += 1
    lines = []
    for key in sorted(use):
        mset, argc, n = use[key]
        lines.append('%2d:%-3d %-28s argc %-6s calls %4d  in %d: %s' % (
            key[0], key[1], natives.get(key, '?'), '/'.join(map(str, sorted(argc))), n, len(mset),
            ' '.join(sorted(mset))[:200]))
    txt = '\n'.join(lines) + '\n'
    if args.out:
        open(args.out, 'w', encoding='utf-8').write(txt)
    else:
        sys.stdout.write(txt)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('list')
    p = sub.add_parser('dis'); p.add_argument('module'); p.add_argument('--out', default=os.path.join(ROOT, 'extract', 'smos'))
    sub.add_parser('verify')
    p = sub.add_parser('natives'); p.add_argument('--out')
    p = sub.add_parser('hash'); p.add_argument('names', nargs='+')
    p = sub.add_parser('asm'); p.add_argument('listing'); p.add_argument('--out', required=True)
    p = sub.add_parser('pack'); p.add_argument('src', nargs='+'); p.add_argument('--out', required=True)
    p.add_argument('--strip-debug', action='store_true',
                   help='drop source line records from every module (~52 KB less; see SMOS_FORMAT.md)')
    sub.add_parser('roundtrip')
    a = ap.parse_args()
    if a.cmd == 'list': cmd_list(a)
    elif a.cmd == 'dis': cmd_dis(a)
    elif a.cmd == 'verify': sys.exit(cmd_verify(a))
    elif a.cmd == 'natives': cmd_natives(a)
    elif a.cmd == 'asm': cmd_asm(a)
    elif a.cmd == 'pack': cmd_pack(a)
    elif a.cmd == 'roundtrip': sys.exit(cmd_roundtrip(a))
    elif a.cmd == 'hash':
        for n in a.names: print('%08x %s' % (lookup2(n.encode('latin1')), n))


if __name__ == '__main__':
    main()
