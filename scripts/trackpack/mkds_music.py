"""Mario Kart DS songs for the track packs: the game's own sound archive with MKDS's course songs added.

A pack ships it as Audio/ssr.sdat (every MKDS/CTGP pack writes the same file, so they can be installed together);
a track names its song in Expansions/<name>.trk ("music SEQ_mk_41", track_registry.c)."""
from pathlib import Path

import sdat

ROOT = Path(__file__).resolve().parents[2]
GAME = ROOT / 'extract/files/Audio/ssr.sdat'
DONOR = ROOT / 'extract/donor/mkds/data/Sound/sound_data.sdat'
PLAYER = 0                                  # the game's one music player

# GetCourseSoundRowIndex -> gSoundRowTable (arm9 0x0215316C), second byte = sequence
SONGS = {
    'cross': 74, 'mario': 74, 'old_luigi_gc': 33, 'old_yoshi_gc': 33, 'beach': 15, 'bank': 16, 'old_baby_gc': 34,
    'old_momo_64': 30, 'old_frappe_64': 31, 'town': 17, 'airship': 18, 'stadium': 19, 'pinball': 19, 'old_kinoko_gc': 35,
    'garden': 20, 'mansion': 21, 'old_mario_sfc': 22, 'old_noko_sfc': 23, 'old_donut_sfc': 24, 'old_choco_sfc': 25,
    'old_peach_agb': 26, 'old_luigi_agb': 26, 'ridge': 36, 'old_choco_64': 29, 'old_hyudoro_64': 32, 'snow': 37,
    'desert': 38, 'clock': 39, 'koopa': 40, 'rainbow': 41, 'old_koopa_agb': 27, 'old_sky_agb': 28,
}


def song(course, number=0):
    """Name of a course's song; courses without one of their own (CTGP) take turns through the list."""
    songs = sorted(set(SONGS.values()))
    return f'SEQ_mk_{SONGS.get(course.removesuffix("_course"), songs[number % len(songs)])}'


def write(mods):
    game = sdat.Sdat(GAME.read_bytes())
    game.add(sdat.Sdat(DONOR.read_bytes()), sorted(set(SONGS.values())), PLAYER)
    out = Path(mods) / 'Audio/ssr.sdat'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(game.build())
