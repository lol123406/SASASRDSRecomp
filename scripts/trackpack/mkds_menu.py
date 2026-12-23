"""Menu data for the Mario Kart DS packs: track names, pictures and Grand Prix cups, all from the
user's own ROM (extract/donor/mkds). Called by mkds_convert.py; the port's menus show whatever is in
Expansions/ (runtime/src/hle/track_registry.c, scripts/ui/fe/FE_Grand_Prix.smc, FE_TrackPacks.smc).

Pictures (pal256, Resource/SumoToolResources/PortTextures/, scripts/ui/ntft.py):
  Track_<key>                256x128, 214x99 used: course select / loading screen picture
  TrackIcon_<key>                 32x32: course page icons
  GPCup_<key>                     64x64, 56x56 used: cup grid icons
  Topboximg_grandprix_<key>  256x128, 214x99 used: the cup's four courses side by side
  TrackLogo_<key>            128x64, 107x56 used: loading screen logo
"""
import struct
import sys
import unicodedata
from pathlib import Path

from PIL import Image, ImageDraw, ImageEnhance, ImageFilter

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'ui')]
import nitro2d  # noqa: E402
import ntft  # noqa: E402

DATA = HERE.parents[1] / 'extract/donor/mkds/data'
PORT = 'Resource/SumoToolResources/PortTextures'
CUPS = 'mushroom flower star special shell banana leaf lightning'.split()
TOP, ICON, TRACK_ICON = (214, 99), 56, 32
# MKDS draws the console of a retro course as two private-use glyphs
CONSOLES = {'\ue037\ue038': 'SNES ', '\ue03b\ue03c': 'N64 ', '\ue039\ue03a': 'GBA ', '\ue03d\ue03e': 'GCN ', '\ue029': 'WII ',
            '\ue02a\ue02b': '3DS ', '\ue02c\ue02d': 'WII U ', '\ue02e\ue02f': 'TOUR ', '\ue030\ue031': 'SMS ', '\ue032\ue033': 'BETA '}

# CTGP-DS: its courses cup by cup, from the two tables of its cup select (arm9 0x02175BD2 and 0x02175B8E). The names
# (common.bmg) follow the course numbers instead, except that the last two retro ones are swapped. The cups have pictures but no
# names; these say what the pictures show. 6F, 70 and 71 (Animal Crossing in the other seasons) have neither a name
# nor a place in a cup.
CTGP = HERE.parents[1] / 'extract/donor/ctgp/data'
CTGP_ORIGINALS = ('39 61 37 38 3F 4A 51 41 48 47 49 40 4F 50 52 42 5A 59 58 57 60 5F 3A 62 67 68 69 6A 78 79 7A 7E '
                  '81 82 80 83')
CTGP_RETRO = ('3B 3C 3D 3E 43 46 44 45 4B 4C 4D 4E 53 54 55 56 5B 5C 5D 5E 63 64 65 66 6B 6C 6D 6E 7F 7B 7C 7D '
              '84 85 87 86')
CTGP_CUPS = ('SUPER MUSHROOM,EGG,MOON,POW,ACORN,ICE,SUN,BELL,BEE MUSHROOM',
             'SPINY SHELL,BOO,CHAIN CHOMP,SUPER FAMICOM,TURNIP,COIN,BOB-OMB,N64,HAMMER')


def texts(data=DATA):
    d = (data / 'Main2D_us.carc.d/common.bmg').read_bytes()
    out = d[d.index(b'DAT1') + 8:].decode('utf-16le', 'ignore').split('\0')
    for glyphs, name in CONSOLES.items():
        out = [s.replace(glyphs, name) for s in out]
    return [s for s in out if s]


def names():
    """-> (8 cup names, 32 course names), in the game's order: nitro 1-16, retro 1-16."""
    t = texts()
    return (t[t.index('MUSHROOM CUP'):][:8], t[t.index('FIGURE-8 CIRCUIT'):][:32])


def ctgp_names():
    """-> {course: name}."""
    t = [unicodedata.normalize('NFKC', s).upper() for s in texts(CTGP)]
    retro = sorted(CTGP_RETRO.split())
    retro[-2:] = retro[:-3:-1]
    out = dict(zip(sorted(CTGP_ORIGINALS.split()) + retro, t[t.index('LLAMA CIRCUIT'):][:36] + t[t.index('48') + 1:][:36]))
    return out | {c: f'{out["66"]}: {season}' for c, season in (('6F', 'SUMMER'), ('70', 'AUTUMN'), ('71', 'WINTER'))}


def background(base, screen, chars, blank=0):
    """Render a screen. blank = empty tiles the game keeps in front of the picture's own."""
    pal = nitro2d.read_nclr
    read = nitro2d.read_nclr, nitro2d.read_ncgr, nitro2d.read_nscr
    try:                              # screen, tiles and palette have different names
        nitro2d.read_nclr = lambda p: pal(str(chars) + '.NCLR')
        def shifted(p):
            bpp, tiles = read[1](str(chars) + '.NCGR')
            return bpp, [[0] * 64] * blank + tiles
        nitro2d.read_ncgr = shifted
        nitro2d.read_nscr = lambda p: read[2](str(screen) + '.NSCR')
        return nitro2d.render_bg(str(base))
    finally:
        nitro2d.read_nclr, nitro2d.read_ncgr, nitro2d.read_nscr = read


def course_picture(index):
    """Cup select picture of course 0..31 (70x80, without the bottom rows, where a corner is cut off)."""
    base = DATA / 'CupPicture' / ('select_cup_%s%02d_m_' % ('retro' if index > 15 else 'nitro', index % 16 + 1))
    return background(base, str(base) + 'picture', str(base) + 'b', blank=1).crop((180, 64, 250, 144))


def ctgp_picture(course):
    """Cup select picture of a CTGP course (66x80): palette, tiles (the screen counts from 1) and screen in one file."""
    d = (CTGP / 'CupPicture' / f'{int(course, 16):03d}.NPCS').read_bytes()
    part, at = {}, struct.unpack_from('<H', d, 12)[0]
    for _ in range(struct.unpack_from('<H', d, 14)[0]):
        tag, size = struct.unpack_from('<4sI', d, at)
        part[tag] = d[at + 8:at + size]
        at += size
    pal = [tuple((c >> s & 31) * 255 // 31 for s in (0, 5, 10)) for c, in struct.iter_unpack('<H', part[b'TTLP'][16:])]
    tiles, screen = part[b'RAHC'][24:], struct.unpack('<1024H', part[b'NRCS'][-2048:])
    im = Image.new('RGBA', (256, 256))
    for i, e in enumerate(screen):
        for k in range(64):
            at = ((e & 1023) - 1) * 32 + k // 2
            if 0 <= at < len(tiles):
                x, y = k % 8 ^ (7 if e & 1024 else 0), k // 8 ^ (7 if e & 2048 else 0)
                im.putpixel((i % 32 * 8 + x, i // 32 * 8 + y), pal[(e >> 12) * 16 + (tiles[at] >> 4 * (k & 1) & 15)] + (255,))
    return im.crop((180, 64, 246, 144))


def ctgp_emblem(group, index):
    """Emblem of cup 0..8 of the originals (group 0) or the retro courses (32x32): 8 to a file, half of each."""
    base = str(CTGP / f'Scene/Menu.carc.d/common/morecups_{1 + index // 4:02d}')
    tiles, pal = (Path(base + e).read_bytes() for e in ('.ncg.bin', '.ncl.bin'))
    n = group * 4 + index % 4
    im = Image.new('RGBA', (32, 32))
    for i in range(1024):
        v = tiles[n * 512 + i // 2] >> 4 * (i & 1) & 15
        if v:
            c = struct.unpack_from('<H', pal, 2 * (n * 16 + v))[0]
            im.putpixel((i // 64 % 4 * 8 + i % 8, i // 256 * 8 + i // 8 % 8), tuple((c >> s & 31) * 255 // 31 for s in (0, 5, 10)) + (255,))
    return im


def emblem(index):
    """Cup emblem 0..7 (32x32)."""
    common = DATA / 'Scene/Menu.carc.d/common'
    pal = nitro2d.read_nclr(common / 'cup_mark_o.NCLR')
    tiles = nitro2d.read_ncgr(common / 'cup_mark.nce.ncgr')[1][index * 16:index * 16 + 16]
    im = Image.new('RGBA', (32, 32))
    for i, tile in enumerate(tiles):
        for k, v in enumerate(tile):
            if v:
                im.putpixel((i % 4 * 8 + k % 8, i // 4 * 8 + k // 8), pal[index * 16 + v] + (255,))
    return im


def fill(im, size):
    """Scale to cover size, crop the middle."""
    s = max(size[0] / im.width, size[1] / im.height)
    im = im.resize((round(im.width * s), round(im.height * s)), Image.LANCZOS)
    x, y = (im.width - size[0]) // 2, (im.height - size[1]) // 2
    return im.crop((x, y, x + size[0], y + size[1]))


def save(mods, name, im, size):
    canvas = Image.new('RGBA', size)
    canvas.paste(im, (0, 0))
    path = Path(mods) / PORT / name
    path.parent.mkdir(parents=True, exist_ok=True)
    ntft.save(canvas, str(path))


def course_top(pic):
    """The portrait picture in front of its own blurred, darkened enlargement."""
    top = ImageEnhance.Brightness(fill(pic, TOP).filter(ImageFilter.GaussianBlur(5))).enhance(0.6)
    front = pic.resize((round(pic.width * 95 / pic.height), 95), Image.LANCZOS)
    x = (TOP[0] - front.width) // 2
    ImageDraw.Draw(top).rectangle((x - 2, 0, x + front.width + 1, TOP[1]), fill=(255, 255, 255, 255))
    top.paste(front, (x, 2))
    return top


def logo():
    base = DATA / 'Scene/Title_us.carc.d'
    im = background(base, base / 'title_m1', base / 'title_m_b').crop((72, 56, 254, 112))
    out = Image.new('RGBA', (107, 56))
    im = im.resize((107, 33), Image.LANCZOS)
    out.paste(im, (0, 12))
    return out


def entry(mods, track, title, pic):
    save(mods, 'Track_' + track, course_top(pic), (256, 128))
    save(mods, 'TrackIcon_' + track, fill(pic, (TRACK_ICON, TRACK_ICON)), (TRACK_ICON, TRACK_ICON))
    with open(mods / 'Expansions' / (track + '.trk'), 'a', newline='\n') as f:
        f.write(f'title {title}\npicture {track}\nlogo mkds\n')


def cup(mods, key, title, about, order, tracks, pictures, mark):
    icon = Image.new('RGBA', (ICON, ICON))
    icon.paste(mark.resize((48, 48), Image.LANCZOS), (4, 4))
    save(mods, 'GPCup_' + key, icon, (64, 64))
    top = Image.new('RGBA', TOP, (255, 255, 255, 255))
    for k, pic in enumerate(pictures):
        top.paste(fill(pic, (52, TOP[1])), (k * 54, 0))
    save(mods, 'Topboximg_grandprix_' + key, top, (256, 128))
    (mods / 'Expansions' / (key + '.cup')).write_text(
        f'title {title}\nabout {about}\npicture {key}\norder {order}\ntracks {" ".join(tracks)}\n', newline='\n')


def write(mods, tracks):
    """Menu entries for the 32 retail tracks: tracks = registry names in the game's order."""
    mods = Path(mods)
    cups, titles = names()
    save(mods, 'TrackLogo_mkds', logo(), (128, 64))
    pictures = [course_picture(i) for i in range(len(tracks))]
    for i, track in enumerate(tracks):
        entry(mods, track, titles[i], pictures[i])
    for c, name in enumerate(CUPS):
        four = slice(c * 4, c * 4 + 4)
        cup(mods, 'mk_' + name, cups[c], 'MARIO KART DS', 100 + c, tracks[four], pictures[four], emblem(c))


def write_ctgp(mods, tracks):
    """Menu entries for the CTGP tracks: tracks = registry names in the order of CTGP_ORIGINALS, CTGP_RETRO, the rest."""
    mods = Path(mods)
    titles = ctgp_names()
    courses = [t.removeprefix('ct_').upper() for t in tracks]
    save(mods, 'TrackLogo_mkds', logo(), (128, 64))
    pictures = [ctgp_picture(c) for c in courses]
    for track, course, pic in zip(tracks, courses, pictures):
        entry(mods, track, titles[course], pic)
    for g, about in enumerate(('CTGP: NEW TRACKS', 'CTGP: RETRO TRACKS')):
        for c, name in enumerate(CTGP_CUPS[g].split(',')):
            four = slice(g * 36 + c * 4, g * 36 + c * 4 + 4)
            cup(mods, f'ct_{g}{c}', name + ' CUP', about, 200 + g * 20 + c, tracks[four], pictures[four], ctgp_emblem(g, c))
