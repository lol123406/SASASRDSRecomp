"""Mario Kart DS songs for the track packs: the game's own sound archive with MKDS's and CTGP's course songs added.

A pack ships it as Audio/ssr.sdat (every MKDS/CTGP pack writes the same file, so they can be installed together);
a track names its song in Expansions/<name>.trk ("music SEQ_mk_41 1.55", track_registry.c)."""
from pathlib import Path

import sdat

ROOT = Path(__file__).resolve().parents[2]
GAME = ROOT / 'extract/files/Audio/ssr.sdat'
DONOR = ROOT / 'extract/donor/mkds/data/Sound/sound_data.sdat'
CTGP = ROOT / 'extract/donor/ctgp'
CTGP_SONGS = 0x1715D9                       # its arm9: the sequence of course n (0x37 on) at + n (read at 0x021DBF6A)
OWN = 76                                    # sequences from here on are CTGP's, the ones before are MKDS's
PLAYER = 0                                  # the game's one music player

# GetCourseSoundRowIndex -> gSoundRowTable (arm9 0x0215316C), second byte = sequence
SONGS = {
    'cross': 74, 'mario': 74, 'old_luigi_gc': 33, 'old_yoshi_gc': 33, 'beach': 15, 'bank': 16, 'old_baby_gc': 34,
    'old_momo_64': 30, 'old_frappe_64': 31, 'town': 17, 'airship': 18, 'stadium': 19, 'pinball': 19, 'old_kinoko_gc': 35,
    'garden': 20, 'mansion': 21, 'old_mario_sfc': 22, 'old_noko_sfc': 23, 'old_donut_sfc': 24, 'old_choco_sfc': 25,
    'old_peach_agb': 26, 'old_luigi_agb': 26, 'ridge': 36, 'old_choco_64': 29, 'old_hyudoro_64': 32, 'snow': 37,
    'desert': 38, 'clock': 39, 'koopa': 40, 'rainbow': 41, 'old_koopa_agb': 27, 'old_sky_agb': 28,
}

# How much louder to play each song, so that it sounds as loud as the game's own race songs: BS.1770 loudness of 100 s
# through the port's driver at race volume, half of it measured without what a handheld's speakers can't play (< 300 Hz).
# The game's: -14 to -18 LUFS, mostly -15; these: -13.9 to -15.2.
LEVELS = {
    15: 1.99, 16: 1.42, 17: 1.73, 18: 1.25, 19: 1.54, 20: 1.69, 21: 1.76, 22: 1.49, 23: 2.10, 24: 1.72,
    25: 2.26, 26: 1.81, 27: 1.89, 28: 2.09, 29: 1.62, 30: 1.81, 31: 2.35, 32: 1.61, 33: 1.60, 34: 1.53,
    35: 1.84, 36: 2.04, 37: 2.01, 38: 1.96, 39: 2.62, 40: 1.54, 41: 1.58, 74: 1.71,
    5: 2.14, 76: 1.77, 77: 1.39, 78: 1.59, 79: 1.58, 80: 1.68, 81: 1.45, 82: 1.45, 83: 1.63, 84: 1.60,
    85: 1.50, 86: 2.00, 87: 1.53, 88: 1.70, 89: 1.33, 90: 1.44, 91: 1.59, 92: 1.43, 93: 1.82, 94: 1.60,
    95: 1.51, 96: 1.67, 97: 1.67, 98: 1.73, 99: 1.74, 100: 1.35, 101: 1.55, 102: 1.41, 103: 1.46, 104: 2.06,
    105: 1.43, 106: 1.57, 107: 1.52,
}


def sequence(course):
    """The sequence of a course: a retail one, or a CTGP one by its number (two hex digits)."""
    if course.removesuffix('_course') in SONGS:
        return SONGS[course.removesuffix('_course')]
    if len(course) == 2:
        return (CTGP / '_arm9.bin').read_bytes()[CTGP_SONGS + int(course, 16)]


def song(course, number=0):
    """The .trk's music line: a course's song and how much louder to play it; test courses, which have none, take turns through the list."""
    songs = sorted(set(SONGS.values()))
    n = sequence(course) or songs[number % len(songs)]
    return f'SEQ_{"ct" if n >= OWN else "mk"}_{n} {LEVELS[n]:.2f}'


def write(mods):
    game = sdat.Sdat(GAME.read_bytes())
    game.add(sdat.Sdat(DONOR.read_bytes()), sorted({*SONGS.values(), 5}), PLAYER)
    donor = sdat.Sdat((CTGP / 'data/Sound/sound_data.sdat').read_bytes())
    game.add(donor, range(OWN, len(donor.info[sdat.SEQ])), PLAYER, 'ct')
    out = Path(mods) / 'Audio/ssr.sdat'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(game.build())
