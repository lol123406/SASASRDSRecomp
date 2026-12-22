"""Nitro sound archives (SDAT): read, and add another archive's sequences with their banks and wave archives.
Records of INFO/SYMB: 0 SEQ, 1 SEQARC, 2 BANK, 3 WAVEARC, 4 PLAYER, 5 GROUP, 6 PLAYER2, 7 STRM."""
import struct

SEQ, SEQARC, BANK, WAVEARC, PLAYER, GROUP, PLAYER2, STRM = range(8)
SIZES = {SEQ: 12, SEQARC: 4, BANK: 12, WAVEARC: 4, PLAYER: 8, PLAYER2: 24, STRM: 12}


def u32(d, o):
    return struct.unpack_from('<I', d, o)[0]


class Sdat:
    def __init__(self, d):
        assert d[:4] == b'SDAT'
        self.head = d[:16]
        symb, _, info, _, fat = struct.unpack_from('<5I', d, 0x10)
        self.has_names = bool(symb)
        self.files = [d[o:o+n] for o, n in ((u32(d, fat + 12 + 16*i), u32(d, fat + 16 + 16*i)) for i in range(u32(d, fat + 8)))]
        self.info, self.names = [], []
        for r in range(8):
            base = info + u32(d, info + 8 + 4*r)
            recs = []
            for i in range(u32(d, base)):
                o = u32(d, base + 4 + 4*i)
                size = SIZES[r] if r != GROUP else 4 + 8 * u32(d, info + o)
                recs.append(d[info+o:info+o+size] if o else None)
            self.info.append(recs)
            names = []
            if symb:
                base = symb + u32(d, symb + 8 + 4*r)
                for i in range(u32(d, base)):
                    o = u32(d, base + 4 + (8 if r == SEQARC else 4) * i)
                    sub = None
                    if r == SEQARC:
                        q = u32(d, base + 8 + 8*i)
                        sub = [self._str(d, symb, u32(d, symb + q + 4 + 4*k)) for k in range(u32(d, symb + q))] if q else None
                    names.append((self._str(d, symb, o), sub))
            self.names.append(names)

    @staticmethod
    def _str(d, base, o):
        return d[base+o:d.index(b'\0', base+o)] if o else None

    def name(self, record, i):
        return (self.names[record][i][0] or b'').decode() if i < len(self.names[record]) else ''

    def add(self, other, seqs, player, prefix='mk'):
        """Append sequences of another archive with what they need, named SEQ_<prefix>_<n> etc. -> {its index: new index}"""
        files, banks, waves, out = {}, {}, {}, {}

        def file(i):
            if i not in files:
                files[i] = len(self.files)
                self.files.append(other.files[i])
            return files[i]

        def put(record, data, name):
            while self.has_names and len(self.names[record]) < len(self.info[record]):
                self.names[record].append((None, None))
            self.info[record].append(data)
            if self.has_names:
                self.names[record].append((name.encode() or None, None))
            return len(self.info[record]) - 1

        for s in seqs:
            fid, x, bank, vol, cpr, ppr, _, z = struct.unpack('<HHHBBBBH', other.info[SEQ][s])
            if bank not in banks:
                bf, bx, *arcs = struct.unpack('<HH4H', other.info[BANK][bank])
                for k, w in enumerate(arcs):
                    if w != 0xFFFF:
                        if w not in waves:
                            a = u32(other.info[WAVEARC][w], 0)
                            waves[w] = put(WAVEARC, struct.pack('<I', file(a & 0xFFFFFF) | a & 0xFF000000), f'WAVE_{prefix}_{w}')
                        arcs[k] = waves[w]
                banks[bank] = put(BANK, struct.pack('<HH4H', file(bf), bx, *arcs), f'BANK_{prefix}_{bank}')
            out[s] = put(SEQ, struct.pack('<HHHBBBBH', file(fid), x, banks[bank], vol, cpr, ppr, player, z), f'SEQ_{prefix}_{s}')
        return out

    def build(self):
        def block(magic, body):
            body += bytes(-len(body) % 4)
            return magic + struct.pack('<I', 8 + len(body)) + body

        def records(items, start, stride=4):
            """items -> table bytes with offsets relative to the block, then the data"""
            table, data = b'', b''
            at = start + 4 + stride * len(items)
            for it in items:
                table += struct.pack('<I', at + len(data) if it else 0)
                data += it or b''
            return struct.pack('<I', len(items)) + table + data

        parts, offs, pos = b'', [], 0x40
        for recs in self.info:
            offs.append(pos)
            b = records(recs, pos)
            parts += b
            pos += len(b)
        info = block(b'INFO', struct.pack('<8I', *offs) + bytes(24) + parts)
        symb = b''
        if self.has_names:
            # tables first, strings after them
            offs, pos, subs = [], 0x40, []
            for r, names in enumerate(self.names):
                offs.append(pos)
                pos += 4 + (8 if r == SEQARC else 4) * len(names)
                if r == SEQARC:
                    for _, sub in names:
                        subs.append(pos if sub is not None else 0)
                        pos += 4 + 4 * len(sub) if sub is not None else 0
            strings = b''

            def s(n):
                nonlocal strings
                if n is None:
                    return 0
                strings += n + b'\0'
                return pos + len(strings) - len(n) - 1
            body = b''
            for r, names in enumerate(self.names):
                body += struct.pack('<I', len(names))
                tail = b''
                for i, (n, sub) in enumerate(names):
                    body += struct.pack('<I', s(n))
                    if r == SEQARC:
                        body += struct.pack('<I', subs[i])
                        if sub is not None:
                            tail += struct.pack('<I', len(sub)) + b''.join(struct.pack('<I', s(q)) for q in sub)
                body += tail
            symb = block(b'SYMB', struct.pack('<8I', *offs) + bytes(24) + body + strings)
        fat_size = 12 + 16 * len(self.files)
        o_symb = 0x40 if symb else 0
        o_info = 0x40 + len(symb)
        o_fat = o_info + len(info)
        o_file = o_fat + fat_size
        data, fat = b'', b''
        first = o_file + 12
        pad = -first % 32
        chunks, at = [bytes(pad)], first + pad
        for f in self.files:
            fat += struct.pack('<4I', at, len(f), 0, 0)
            g = f + bytes(-len(f) % 32)
            chunks.append(g)
            at += len(g)
        data = b''.join(chunks)
        head = self.head[:8] + struct.pack('<I', at) + self.head[12:16]
        head += struct.pack('<8I', o_symb, len(symb), o_info, len(info), o_fat, fat_size, o_file, 12 + len(data)) + bytes(16)
        return (head + symb + info + b'FAT ' + struct.pack('<II', fat_size, len(self.files)) + fat
                + b'FILE' + struct.pack('<II', 12 + len(data), len(self.files)) + data)
