"""DS GX packed display lists: decode to commands, encode from commands, walk vertices.

A packed list is a sequence of: one word of 4 command ids (low byte first, 0 = none), then the
parameter words of those commands in order. Parameter counts are the hardware's (GBATEK "DS 3D").
"""
import struct

NPARAM = {0x00: 0, 0x10: 1, 0x11: 0, 0x12: 1, 0x13: 1, 0x14: 1, 0x15: 0, 0x16: 16, 0x17: 12, 0x18: 16,
          0x19: 12, 0x1A: 9, 0x1B: 3, 0x1C: 3, 0x20: 1, 0x21: 1, 0x22: 1, 0x23: 2, 0x24: 1, 0x25: 1,
          0x26: 1, 0x27: 1, 0x28: 1, 0x29: 1, 0x2A: 1, 0x2B: 1, 0x30: 1, 0x31: 1, 0x32: 1, 0x33: 1,
          0x34: 32, 0x40: 1, 0x41: 0, 0x50: 1, 0x60: 1, 0x70: 3, 0x71: 2, 0x72: 1}


def decode(dl):
    """-> list of (byte offset of the command id, command id, byte offset of params, [params])."""
    out, o = [], 0
    n = len(dl) // 4
    w = struct.unpack_from('<%dI' % n, dl)
    i = 0
    while i < n:
        hdr = w[i]
        hoff = i * 4
        i += 1
        if hdr == 0:
            continue
        for k in range(4):
            cmd = (hdr >> (8 * k)) & 0xFF
            if cmd == 0:
                continue
            np_ = NPARAM.get(cmd)
            if np_ is None:
                raise ValueError(f'unknown GX command {cmd:#x} at {hoff:#x}')
            out.append((hoff + k, cmd, i * 4, list(w[i:i + np_])))
            i += np_
    return out


def encode(cmds):
    """cmds: list of (cmd, [params]) -> (bytes, [(cmd byte offset, param byte offset), ...])."""
    words, offs = [], []
    for g in range(0, len(cmds), 4):
        grp = cmds[g:g + 4]
        hdr_i = len(words)
        words.append(0)
        hdr = 0
        for k, (cmd, params) in enumerate(grp):
            hdr |= cmd << (8 * k)
            offs.append((hdr_i * 4 + k, len(words) * 4))
            words.extend(params)
        words[hdr_i] = hdr
    return struct.pack('<%dI' % len(words), *[x & 0xFFFFFFFF for x in words]), offs


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def s10(v):
    return v - 0x400 if v & 0x200 else v


def vertices(cmds):
    """Yield (x, y, z) in 1/4096 model units for every vertex command (current-vertex rules)."""
    x = y = z = 0
    for _, cmd, _, p in cmds:
        if cmd == 0x23:
            x, y, z = s16(p[0] & 0xFFFF), s16(p[0] >> 16), s16(p[1] & 0xFFFF)
        elif cmd == 0x24:
            x, y, z = (s10(p[0] & 0x3FF) << 6, s10((p[0] >> 10) & 0x3FF) << 6, s10((p[0] >> 20) & 0x3FF) << 6)
        elif cmd == 0x25:
            x, y = s16(p[0] & 0xFFFF), s16(p[0] >> 16)
        elif cmd == 0x26:
            x, z = s16(p[0] & 0xFFFF), s16(p[0] >> 16)
        elif cmd == 0x27:
            y, z = s16(p[0] & 0xFFFF), s16(p[0] >> 16)
        elif cmd == 0x28:
            x += s10(p[0] & 0x3FF); y += s10((p[0] >> 10) & 0x3FF); z += s10((p[0] >> 20) & 0x3FF)
        else:
            continue
        yield x, y, z
