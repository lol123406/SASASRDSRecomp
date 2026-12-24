"""Sounds of Mario Kart DS's map objects for the track packs.

Every one is a short sequence in the donor's first sequence archive (entry = the game's sound number). They are played here
once, as the port's sound driver would (runtime/src/sound/snd_driver.c, snd_hw.c), and kept as plain clips; the port mixes
them beside the game's own 16 channels (snd_fx.c), so that the game loses none of its effects to them.

Audio/mk_objects.snd: 'MKSO', clips, then per clip {number, first sample, samples, first sample of the loop (-1: plays once),
samples a second (u32 each), level (f32)}, then the samples (s16). Which object plays what: mkds_objects.sounds -> Expansions/<name>.snd."""
import array
import functools
import math
import random
import re
import struct
from collections import namedtuple
from pathlib import Path

import mkds_music
import sdat

ROOT = Path(__file__).resolve().parents[2]
BUS = 33513982
STEP = BUS / (2728 * 64)        # driver steps a second
RATE = 22050
# number -> seconds of the loop of a sound that goes on for as long as it is asked for (they vary, or are one looped wave)
LOOPS = {0x18E: 3, 0x18F: 3, 0x190: 3, 0x165: 6, 0x17D: 2, 0x170: 3, 0x160: 3, 0x179: 2, 0x18B: 2, 0x189: 4, 0x175: 2, 0x176: 2,
         0x177: 2, 0x16A: 2, 0x10A: 5, **dict.fromkeys(range(0x72, 0x7A), 3)}      # 0x72-0x79: ground under the wheels
SHOTS = (0x155, 0x156, 0x17F, 0x181, 0x180, 0x18A, 0x184, 0x12E, 0x18D, 0x129, 0x10C, 0x164, 0x17A, 0x178, 0x174, 0x168, 0x161, 0x125, 0x10E,
         0x1D0, 0x1CF, 0x17B, 0x16D, 0xE8, 0x166, 0x182, 0x1A1, 0x1DF, 0x12C, 0x18C, 0x17E, 0x128, 0x10B, 0x163, 0x171, 0x173, 0x162,
         0x11F, 0xCE, 0x15D, 0x186, 0x187, 0x1AF, 0x195, 0x116, 0x117, 0x115, 0x11A, 0x11B, 0x119, 0x16E, 0x16F, 0x193, 0x121, 0x111)
LONGEST = 12                    # seconds of a sound that plays once
ATTACK, DECAY, SUSTAIN, RELEASE = range(4)


@functools.cache
def table(name):
    """A table of the port's driver."""
    s = (ROOT / 'runtime/src/sound/snd_tables.c').read_text()
    return [int(v) for v in re.search(name + r'\[\d+\] = \{(.*?)\};', s, re.S)[1].replace('\n', ' ').split(',') if v.strip()]


u16 = lambda d, o: struct.unpack_from('<H', d, o)[0]
s16 = lambda d, o: struct.unpack_from('<h', d, o)[0]
u32 = sdat.u32
decibels = lambda v: table('g_snd_db_sq')[min(v, 127)]
coefficient = lambda v: 0xFFFF if v == 127 else 0x3C00 if v == 126 else v * 2 + 1 if v < 50 else 0x1E00 // (126 - v)
sine = lambda x: round(127 * math.sin((x & 127) * math.tau / 128))


class Archive:
    def __init__(self, data):
        self.sdat = sdat.Sdat(data)
        self.code = self.file(sdat.SEQARC, 0)
        self.base = u32(self.code, 0x18)
        self.waves = {}

    def file(self, record, i):
        return self.sdat.files[u32(self.sdat.info[record][i], 0) & 0xFFFFFF]

    def entry(self, n):
        """-> (offset of the sequence, bank, volume)"""
        return struct.unpack_from('<IHB', self.code, 0x20 + 12 * n)

    def wave(self, archive, i):
        """-> (samples, sample to go back to or None, timer)"""
        if (archive, i) not in self.waves:
            d = self.file(sdat.WAVEARC, archive)
            o = u32(d, 0x3C + 4 * i)
            kind, loops, _, timer, start, length = struct.unpack_from('<BBHHHI', d, o)
            size = (start + length) * 4
            raw = d[o+12:o+12+size]
            if kind == 0:
                out, start = [(v - 256 if v > 127 else v) << 8 for v in raw], start * 4
            elif kind == 1:
                out, start = list(struct.unpack(f'<{size // 2}h', raw)), start * 2
            else:
                out, start = adpcm(raw), start * 8 - 8
            self.waves[archive, i] = out, start if loops else None, timer
        return self.waves[archive, i]

    def instrument(self, bank, program, key):
        """-> (type, wave, wave archive, root key, [attack ...], pan) or None"""
        d, (_, _, *arcs) = self.file(sdat.BANK, bank), struct.unpack('<HH4H', self.sdat.info[sdat.BANK][bank])
        if program >= u32(d, 0x38):
            return None
        ref = u32(d, 0x3C + 4 * program)
        kind, p = ref & 255, ref >> 8
        if kind == 16:
            if not d[p] <= key <= d[p+1]:
                return None
            e = p + 2 + (key - d[p]) * 12
            kind, p = d[e], e + 2
        elif kind == 17:
            i = next((i for i in range(8) if key <= d[p+i]), None)
            if i is None:
                return None
            kind, p = d[p + 8 + 12*i], p + 10 + 12*i
        if kind not in (1, 2, 3):
            return None
        wave, arc = u16(d, p), u16(d, p + 2)
        return kind, wave, arcs[arc & 3], d[p+4], list(d[p+5:p+9]), d[p+9] - 64


def adpcm(raw):
    steps = ima_steps()
    value, i = s16(raw, 0), min(raw[2], 88)
    out = []
    for b in raw[4:]:
        for nib in (b & 15, b >> 4):
            s = steps[i]
            diff = (s >> 3) + (s >> 2 if nib & 1 else 0) + (s >> 1 if nib & 2 else 0) + (s if nib & 4 else 0)
            value = max(value - diff, -0x7FFF) if nib & 8 else min(value + diff, 0x7FFF)
            i = max(0, min(88, i + (-1, -1, -1, -1, 2, 4, 6, 8)[nib & 7]))
            out.append(value)
    return out


@functools.cache
def ima_steps():
    s = (ROOT / 'runtime/src/sound/snd_hw.c').read_text()
    return [int(v) for v in re.search(r'k_adpcm_step\[\d*\] = \{(.*?)\};', s, re.S)[1].replace('\n', ' ').split(',') if v.strip()]


class Channel:
    def __init__(self, player, track, key, velocity, length, inst):
        kind, wave, arc, self.root, (attack, decay, self.sustain, release), self.pan = inst
        self.key, self.velocity, self.length = key, velocity, length
        self.kind = kind
        if release == 255:
            self.length, release = -1, 0
        self.set(attack, decay, None, release)
        self.data, self.loop, self.timer = player.arc.wave(arc, wave) if kind == 1 else (None, 0, 8006)
        self.duty, self.lfsr = wave, 0x7FFF
        self.level, self.state = -92544, ATTACK
        self.lfo = self.waited = 0
        self.vol = self.bend = 0
        self.side = 0
        self.at, self.on, self.held = 0.0, True, track
        self.mod = dict(track.mod)

    def set(self, attack=None, decay=None, sustain=None, release=None):
        if attack is not None:
            self.attack = 255 - attack if attack < 109 else table('g_snd_attack_coeff')[127 - min(attack, 127)]
        if decay is not None:
            self.decay = coefficient(decay)
        if sustain is not None:
            self.sustain = sustain
        if release is not None:
            self.release = coefficient(release)

    def step(self):
        """One driver step -> (samples of the wave per output sample, amplitude)."""
        if self.state == ATTACK:
            self.level = -((-self.level * self.attack) >> 8)
            if not self.level:
                self.state = DECAY
        elif self.state == DECAY:
            self.level -= self.decay
            if self.level <= decibels(self.sustain) << 7:
                self.level, self.state = decibels(self.sustain) << 7, SUSTAIN
        elif self.state == RELEASE:
            self.level -= self.release
        vol = decibels(self.velocity) + (self.level >> 7) + self.vol
        pitch = (self.key - self.root) * 64 + self.bend
        if self.sweep and self.swept < self.sweep_length:
            pitch += int(self.sweep * (self.sweep_length - self.swept) / self.sweep_length)
            if self.auto:
                self.swept += 1
        m = self.mod
        if m['depth'] and self.waited >= m['delay']:
            v = sine(self.lfo >> 8) * m['depth'] * m['range']
            if m['target'] == 0:
                pitch += (v << 6) >> 14
            elif m['target'] == 1:
                vol += (v * 60) >> 14
        if self.waited < m['delay']:
            self.waited += 1
        else:
            self.lfo = (self.lfo + (m['speed'] << 6)) & 0x7FFF
        if self.state == RELEASE and vol <= -723:
            self.on = False
        return BUS / 2 / self.timer * 2 ** (pitch / 768) / RATE, 0.0 if vol <= -723 else 10 ** (min(vol, 0) / 200)

    def render(self, out, first, last):
        rate, gain = self.step()
        if not self.on:
            return
        at = self.at
        if self.kind == 1:
            data, loop, end = self.data, self.loop, len(self.data)
            for i in range(first, last):
                if at >= end:
                    if loop is None:
                        self.on = False
                        return
                    at = loop + (at - loop) % (end - loop)
                k = int(at)
                a = data[k]
                b = data[k+1] if k + 1 < end else data[loop] if loop is not None else 0
                out[i] += (a + (b - a) * (at - k)) * gain
                at += rate
        elif self.kind == 2:
            gain *= 0x7FFF
            for i in range(first, last):
                out[i] += gain if self.duty == 7 or int(at) & 7 > self.duty else -gain
                at += rate
        else:
            gain *= 0x7FFF
            for i in range(first, last):
                total = n = 0
                while at >= 1:              # the mean of the noise since the last sample
                    bit = self.lfsr & 1
                    self.lfsr = self.lfsr >> 1 ^ (0x6000 if bit else 0)
                    total, n, at = total + (-1 if bit else 1), n + 1, at - 1
                if n:
                    self.noise = total / n
                out[i] += getattr(self, 'noise', 0) * gain
                at += rate
        self.at = at


class Track:
    def __init__(self, at):
        self.at, self.stack = at, []
        self.wait = self.program = self.bend = self.transpose = self.porta_time = self.sweep = self.pan = 0
        self.note_wait = self.compare = True
        self.finish = self.tie = self.porta = self.muted = False
        self.volume = self.expression = 127
        self.range, self.porta_key = 2, 60
        self.env = [None] * 4
        self.mod = dict(target=0, depth=0, range=1, speed=16, delay=0)
        self.channels = []


class Player:
    def __init__(self, arc, number, seed):
        self.arc, self.random = arc, random.Random(seed)
        at, self.bank, self.volume = arc.entry(number)
        self.tempo, self.count = 120, 240
        self.vars = [-1] * 32
        self.tracks = {0: Track(arc.base + at)}
        self.channels = []
        d = arc.code
        if d[self.tracks[0].at] == 0xFE:
            self.tracks[0].at += 3
        self.other = {}

    def value(self, t, how):
        d = self.arc.code
        if how == 'u8':
            t.at += 1
            return d[t.at-1]
        if how == 's16':
            t.at += 2
            return s16(d, t.at - 2)
        if how == 'vlv':
            v = 0
            while True:
                b, t.at = d[t.at], t.at + 1
                v = v << 7 | b & 127
                if b < 128:
                    return v
        if how == 'var':
            t.at += 1
            return self.vars[d[t.at-1] & 31]
        low, high = s16(d, t.at), s16(d, t.at + 2)
        t.at += 4
        return self.random.randint(low, high)

    def note(self, t, key, velocity, length):
        c = next((c for c in t.channels if c.on), None) if t.tie else None
        if c:
            c.key, c.velocity = key, velocity
        else:
            inst = self.arc.instrument(self.bank, t.program, key)
            if not inst:
                return
            c = Channel(self, t, key, velocity, -1 if t.tie else length, inst)
            t.channels.append(c)
            self.channels.append(c)
        c.set(*t.env)
        c.sweep = t.sweep + ((t.porta_key - key) * 64 if t.porta else 0)
        c.auto = bool(t.porta_time)
        c.sweep_length = t.porta_time ** 2 * abs(c.sweep) >> 11 if c.auto else length
        c.swept = 0

    def release(self, t):
        self.update(t, False)
        for c in t.channels:
            c.state = RELEASE
        t.channels = []

    def update(self, t, release):
        t.channels = [c for c in t.channels if c.on]
        vol = decibels(t.volume) + decibels(t.expression) + decibels(self.volume)
        for c in t.channels:
            if c.state == RELEASE:
                continue
            c.vol, c.bend, c.mod = max(vol, -0x8000), t.bend * (t.range << 6) >> 7, t.mod
            if not c.length and release:
                c.state = RELEASE

    def tick(self, t):
        """One tick of a track; False at its end."""
        for c in t.channels:
            if c.length > 0:
                c.length -= 1
            if not c.auto and c.swept < c.sweep_length:
                c.swept += 1
        if t.finish:
            if any(c.on for c in t.channels):
                return True
            t.finish = False
        if t.wait > 0:
            t.wait -= 1
            if t.wait:
                return True
        d = self.arc.code
        for _ in range(100000):
            if t.wait or t.finish:
                return True
            cmd, how, run = self.value(t, 'u8'), None, True
            if cmd == 0xA2:
                cmd, run = self.value(t, 'u8'), t.compare
            if cmd in (0xA0, 0xA1):
                how = 'random' if cmd == 0xA0 else 'var'
                cmd = self.value(t, 'u8')
            if cmd < 128:
                velocity = self.value(t, 'u8')
                length = self.value(t, how or 'vlv')
                if not run:
                    continue
                key = max(0, min(127, cmd + t.transpose))
                self.note(t, key, velocity, length if length > 0 else -1)
                t.porta_key = key
                if t.note_wait:
                    t.wait, t.finish = length, not length
            elif cmd in (0x80, 0x81):
                v = self.value(t, how or 'vlv')
                if run and cmd == 0x80:
                    t.wait = v
                elif run:
                    t.program = v
            elif cmd == 0x93:
                n = self.value(t, 'u8')
                to, t.at = int.from_bytes(d[t.at:t.at+3], 'little'), t.at + 3
                if run:
                    self.other[n] = Track(self.arc.base + to)
            elif cmd in (0x94, 0x95):
                to, t.at = int.from_bytes(d[t.at:t.at+3], 'little'), t.at + 3
                if run and (cmd == 0x94 or len(t.stack) < 3):
                    if cmd == 0x95:
                        t.stack.append([t.at, 0])
                    t.at = self.arc.base + to
            elif cmd & 0xF0 in (0xC0, 0xD0):
                v = self.value(t, how or 'u8') & 255
                signed = v - 256 if v > 127 else v
                if not run:
                    continue
                if cmd == 0xC0: t.pan = v - 64
                elif cmd == 0xC1: t.volume = v
                elif cmd == 0xC2: self.volume = v
                elif cmd == 0xC3: t.transpose = signed
                elif cmd == 0xC4: t.bend = signed
                elif cmd == 0xC5: t.range = v
                elif cmd == 0xC7: t.note_wait = bool(v)
                elif cmd == 0xC8:
                    t.tie = bool(v)
                    self.release(t)
                elif cmd == 0xC9: t.porta_key, t.porta = v + t.transpose, True
                elif cmd == 0xCA: t.mod['depth'] = v
                elif cmd == 0xCB: t.mod['speed'] = v
                elif cmd == 0xCC: t.mod['target'] = v
                elif cmd == 0xCD: t.mod['range'] = v
                elif cmd == 0xCE: t.porta = bool(v)
                elif cmd == 0xCF: t.porta_time = v
                elif 0xD0 <= cmd <= 0xD3: t.env[cmd - 0xD0] = v
                elif cmd == 0xD4 and len(t.stack) < 3: t.stack.append([t.at, v])
                elif cmd == 0xD5: t.expression = v
            elif cmd & 0xF0 == 0xE0:
                v = self.value(t, how or 's16')
                if run and cmd == 0xE3: t.sweep = v
                elif run and cmd == 0xE1: self.tempo = v
                elif run and cmd == 0xE0: t.mod['delay'] = v
            elif cmd & 0xF0 == 0xB0:
                n = self.value(t, 'u8') & 31
                v, old = self.value(t, how or 's16'), self.vars[n]
                if not run:
                    continue
                if cmd >= 0xB8:
                    t.compare = (old == v, old >= v, old > v, old <= v, old < v, old != v, True, True)[cmd - 0xB8]
                elif cmd == 0xB4 and not v:
                    pass
                elif cmd <= 0xB6:
                    self.vars[n] = (v, old + v, old - v, old * v, int(old / v) if v else 0, old << v if v >= 0 else old >> -v,
                                    int(math.copysign(self.random.randint(0, abs(v)), v)))[cmd - 0xB0]
            elif cmd == 0xFD:
                if run and t.stack:
                    t.at = t.stack.pop()[0]
            elif cmd == 0xFC:
                if run and t.stack:
                    top = t.stack[-1]
                    if top[1]:
                        top[1] -= 1
                        if not top[1]:
                            t.stack.pop()
                            continue
                    t.at = top[0]
            elif cmd == 0xFF and run:
                return False
        raise ValueError('sequence without a wait')

    def play(self, seconds):
        """-> (samples, whether it was still going)"""
        out, at = [0.0] * int(seconds * RATE + RATE), 0.0
        for k in range(int(seconds * STEP)):
            while self.count >= 240 and self.tracks:
                self.count -= 240
                for n, t in list(self.tracks.items()):
                    if not self.tick(t):
                        self.release(t)
                        del self.tracks[n]
                self.tracks.update(self.other)
                self.other = {}
            self.count += self.tempo
            for t in self.tracks.values():
                self.update(t, True)
            self.channels = [c for c in self.channels if c.on]
            if not self.channels and not self.tracks:
                return out[:int(at)], False
            for c in self.channels:
                c.render(out, int(at), int(at + RATE / STEP))
            at += RATE / STEP
        return out[:int(at)], True


def closed(out, seconds):
    """A piece of a sound that goes on: cut where the end is most like the start of the loop, and blended there."""
    blend, want = RATE // 10, int(seconds * RATE)
    start = len(out) - want - 2 * blend - RATE // 20
    probe = out[start:start+blend:5]
    power = lambda v: math.sqrt(sum(x * x for x in v)) or 1.0
    end = max(range(start + want, start + want + RATE // 20),
              key=lambda e: sum(a * b for a, b in zip(probe, out[e:e+blend:5])) / power(out[e:e+blend:5]))
    like = max(0.0, sum(a * b for a, b in zip(probe, out[end:end+blend:5])) / power(out[end:end+blend:5]) / power(probe))
    for i in range(blend):          # the start of the loop takes over from what follows its end
        x = (i + 1) / (blend + 1)
        a, b = (x, 1 - x) if like > 0.7 else (math.sqrt(x), math.sqrt(1 - x))
        out[start+i] = a * out[start+i] + b * out[end+i]
    return out[start:end]


def clip(arc, n):
    """-> (samples, whether it loops)"""
    if n in LOOPS:
        out, goes_on = Player(arc, n, n).play(LOOPS[n] + 2.5)
        return (closed(out, LOOPS[n]) if goes_on else out), True
    out, goes_on = Player(arc, n, n).play(LONGEST)
    if goes_on:
        raise ValueError(f'sound {n:x} has no end')
    while out and abs(out[-1]) < 20:
        out.pop()
    return out, False


@functools.cache
def clips():
    arc = Archive(mkds_music.DONOR.read_bytes())
    return {n: clip(arc, n) for n in sorted((*LOOPS, *SHOTS))}


def write(mods):
    got = clips()
    head, data, at = bytearray(b'MKSO' + struct.pack('<I', len(got))), [], 0
    for n, (out, loops) in got.items():
        peak = max(max(map(abs, out), default=0), 1)
        head += struct.pack('<IIIiIf', n, at, len(out), 0 if loops else -1, RATE, peak / 32767)
        data.append(array.array('h', (round(v * 32767 / peak) for v in out)).tobytes())
        at += len(out)
    path = Path(mods) / 'Audio/mk_objects.snd'
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(head) + b''.join(data))


# ---- which object plays what, and when ----
LOOP, SHOT, HIT, AFTER, LUNGE, AMBIENT = range(1, 7)
DOPPLER, FIXED, INVERTED = 1, 2, 4
Cue = namedtuple('Cue', 'how clip falloff flags steps', defaults=(4, 0, ()))
# how: LOOP: goes on during the steps of the object's motion in steps (from, to, from, to ...), SHOT: at those steps, HIT: when a
# racer touches it, AFTER: so many steps after that, LUNGE: as the Chain Chomp starts for the player, AMBIENT: steps = x, z, radius.
# falloff: gSoundFalloffs[], 5: what is heard of the other karts; DOPPLER: pitch from the change of the distance, FIXED: heard from the object's place without its motion.
HITS = {'bus_a': 0x17F, 'car_a': 0x181, 'truck_a': 0x180, 'dossun': 0x18A, 'kuribo': 0x184, 'wanwan': 0x12E, 'mkd_ef_bubble': 0x18D,
        'choropu': 0x129, 'pukupuku': 0x10C, 'ob_pakkun_sf': 0x164, 'rock': 0x17A, 'rock2': 0x17A, 'second_hand': 0x178,
        'woodbox1': 0x168, 'sman_bottom': 0x161, 'mkd_ef_burner': 0x18D, 'move_tree': 0x125, 'crab': 0x10E, 'flipper': 0x1D0,
        'bound': 0x1CF, 'NsKiller2': 0x17B, 'ef_spit': 0x18D, 'ef_sun': 0x18D, 'fireball2': 0x18D, 'poo': 0x16D, 'sanbo_b': 0x193,
        'cream': 0x156, 'berry': 0x155}
ENGINES = {'bus_a': 0x18E, 'truck_a': 0x18F, 'car_a': 0x190}
TURNERS = {0xCB: 0x177, 0xCE: 0x175, 0xD0: 0x16A}
PICTURES = {0x151: {1: 0x116, 0xF: 0x116, 0x1F: 0x116, 0x37: 0x116, 0x51: 0x116, 8: 0x117, 0x14: 0x117, 0x2C: 0x117, 0x44: 0x117, 0x78: 0x115},
            0x140: {0: 0x11A, 0x7D: 0x11A, 0x46: 0x11B, 0xAF: 0x11B, 0xFA: 0x119}}


def spans(on):
    """[bool per step] -> (from, to, from, to ...)"""
    out = []
    for i, v in enumerate(on):
        if v != (len(out) & 1):
            out.append(i)
    return tuple(out + [len(on)] if len(out) & 1 else out)


def kicks(poses, least):
    """The steps at which something falling is stopped or thrown up."""
    n = len(poses)
    three = ((i, poses[i-1], poses[i], poses[(i+1) % n]) for i in range(n))
    return [i for i, a, b, c in three if a and b and c and c[1] - 2 * b[1] + a[1] > least]


def cues(p, param, first):
    """The sounds of one object (Prop), its motion still step by step; first: the first of those its map entry makes."""
    out, poses, file, n = [], p.poses or (), p.file, len(p.poses or ())
    appears = [i for i in range(n) if poses[i] and not poses[i-1]] or [0]
    moves = [poses[i] != poses[i-1] for i in range(n)]

    def seen(i):
        """The step nearest to i at which the port shows the object: it is hidden between a hidden sample and the next."""
        shown = lambda t: 0 <= t < n and poses[t // p.step * p.step] and poses[(t // p.step + 1) * p.step if (t // p.step + 1) * p.step < n else 0]
        return next((t for k in range(2 * p.step) for t in (i + k, i - k) if shown(t)), i)

    def shot(clip, steps, falloff=4):
        if steps:
            out.append(Cue(SHOT, clip, falloff, 0, tuple(sorted({seen(i) if poses else i for i in steps}))))
    loop = lambda clip, on, falloff, flags=0: out.append(Cue(LOOP, clip, falloff, flags, spans(on))) if any(on) else None
    if p.hit and p.hit.shape and (file in HITS or p.kind == 0xCF):
        out.append(Cue(HIT, HITS.get(file, 0x174)))
    if file in ENGINES:
        loop(ENGINES[file], [True] * n, 2, DOPPLER)
    elif file == 'dossun':
        shot(0x166, kicks(poses, 5), 3)
        if param[0]:
            loop(0x18B, [m and abs(a[1] - b[1]) < 0.5 for m, a, b in zip(moves, poses, poses[-1:] + poses[:-1])], 3)
    elif file == 'kuribo':
        shot(0x182, [i for i in range(n) if poses[i][6] != poses[i-1][6]])
    elif file == 'wanwan':
        shot(0x1A1 if p.kind == 0x196 else 0x1DF, kicks(poses, 2))
        if p.kind == 0x196:
            out.append(Cue(LUNGE, 0x12C))
    elif file == 'mkd_ef_bubble':
        shot(0x18C, appears)
    elif file == 'choropu':
        shot(0x128, [i for i in range(n) if poses[i] and poses[i][8] and not (poses[i-1] or (0,) * 9)[8]])
    elif file == 'pukupuku':
        shot(0x10B, kicks(poses, 1))
    elif file == 'ob_pakkun_sf':
        shot(0x163, [0])
    elif file == 'ef_spit':
        shot(0x171, appears)
        shot(0x1AF, kicks(poses, 3))
    elif file == 'ef_sun':
        shot(0x195, appears, 2)
    elif file == 'fireball2' and first:
        loop(0x160, [True] * n, 2, FIXED)
    elif file == 'NsKiller2':
        loop(0x17D, [bool(k and poses[i-10]) for i, k in enumerate(poses)], 2, DOPPLER)
    elif file == 'mkd_ef_burner':
        loop(0x170, [bool(k and k[6] >= 1) for k in poses], 2)
    elif file == 'basabasa' and first:
        loop(0x165, [bool(k) for k in poses], 2)
    elif file in ('rock', 'rock2'):
        ground = set(i + k for i in kicks(poses, -0.2) for k in range(10))
        loop(0x179, [i in ground and bool(poses[i]) for i in range(n)], 4 if file == 'rock' else 3)
    elif file == 'koopa_block':
        shot(0x17E, [i for i in range(n) if moves[i] and not moves[i-1]])
    elif file == 'bridge':
        loop(0x189, moves, 4)
    elif p.kind in TURNERS:
        loop(0x176 if p.kind == 0xCE and p.pos[0] <= 0 else TURNERS[p.kind], moves, 3)
    elif file == 'pendulum':
        shot(0x173, [round(at * n / 65536) % n for at in (0x58F0, 0xD8F0)])
    elif file == 'move_tree':
        frames = p.params.frames
        shot(0x11F, [i for i, f in enumerate(frames) if f in (0, 30) and frames[i-1] != f])
    elif file == 'bakubaku':
        shot(0x186, [1])
        shot(0x187, [max(i for i, k in enumerate(poses) if k)], 2)
    elif file == 'cover':
        shot(0x16E, [i for i in range(n) if moves[i] and not moves[i-1] and poses[i][1] < 5])
        shot(0x16F, [i for i in range(n) if not moves[i] and moves[i-1] and poses[i][1] < 5])
    elif file == 'sman_bottom':
        out.append(Cue(AFTER, 0x162, 4, 0, (364,)))
    elif p.kind in PICTURES:
        frames, at = p.params.frames, PICTURES[p.kind]
        for clip in sorted(set(at.values())):
            shot(clip, [i for i, f in enumerate(frames) if at.get(f) == clip and frames[i-1] != f])
    return tuple(out)


def ambience(kind, pos, course):
    """func_020a066c: what a region sounds like: insects or wind now and then, the sea all the time."""
    if kind != 0xA:
        return ()
    if course.startswith('mansion'):
        return Cue(AMBIENT, 0x121, 0, INVERTED, (pos[0] + 0x73A, pos[2] - 0x1400, 0xA28)),
    if course.startswith('beach'):
        at = pos[0] + 0x28A, pos[2] - 0x32, 0x546
        return Cue(AMBIENT, 0x111, 0, 0, at), Cue(AMBIENT, 0x10A, 0, 0, at)
    return ()


def table_of(objects, around, scale):
    """Expansions/<name>.snd: 'MKSC', cues, then per cue {how, object, clip, falloff, flags, first value, values} (u32 each), then
    the values (s32: steps; AMBIENT: x, z, radius, fx32, world)."""
    rows, values = [], []
    for i, c in [(i, c) for i, o in enumerate(objects) for c in o.sounds] + [(0, c) for c in around]:
        v = [round(x * scale * 4096) for x in c.steps] if c.how == AMBIENT else c.steps
        rows.append(struct.pack('<7I', c.how, i, c.clip, c.falloff, c.flags, len(values), len(v)))
        values += v
    return b'MKSC' + struct.pack('<I', len(rows)) + b''.join(rows) + struct.pack(f'<{len(values)}i', *values)
