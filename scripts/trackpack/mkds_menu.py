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
import sys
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
CONSOLES = {'\ue037\ue038': 'SNES ', '\ue03b\ue03c': 'N64 ', '\ue039\ue03a': 'GBA ', '\ue03d\ue03e': 'GCN '}


def texts():
    d = (DATA / 'Main2D_us.carc.d/common.bmg').read_bytes()
    out = d[d.index(b'DAT1') + 8:].decode('utf-16le', 'ignore').split('\0')
    for glyphs, name in CONSOLES.items():
        out = [s.replace(glyphs, name) for s in out]
    return [s for s in out if s]


def names():
    """-> (8 cup names, 32 course names), in the game's order: nitro 1-16, retro 1-16."""
    t = texts()
    return (t[t.index('MUSHROOM CUP'):][:8], t[t.index('FIGURE-8 CIRCUIT'):][:32])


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


def write(mods, tracks):
    """Menu entries for the 32 retail tracks: tracks = registry names in the game's order."""
    mods = Path(mods)
    cups, titles = names()
    save(mods, 'TrackLogo_mkds', logo(), (128, 64))
    pictures = []
    for i, track in enumerate(tracks):
        pic = course_picture(i)
        pictures.append(pic)
        save(mods, 'Track_' + track, course_top(pic), (256, 128))
        save(mods, 'TrackIcon_' + track, fill(pic, (TRACK_ICON, TRACK_ICON)), (TRACK_ICON, TRACK_ICON))
        with open(mods / 'Expansions' / (track + '.trk'), 'a', newline='\n') as f:
            f.write(f'title {titles[i]}\npicture {track}\nlogo mkds\n')
    for c, cup in enumerate(CUPS):
        key = 'mk_' + cup
        icon = Image.new('RGBA', (ICON, ICON))
        icon.paste(emblem(c).resize((48, 48), Image.LANCZOS), (4, 4))
        save(mods, 'GPCup_' + key, icon, (64, 64))
        top = Image.new('RGBA', TOP, (255, 255, 255, 255))
        for k in range(4):
            top.paste(fill(pictures[c * 4 + k], (52, TOP[1])), (k * 54, 0))
        save(mods, 'Topboximg_grandprix_' + key, top, (256, 128))
        (mods / 'Expansions' / (key + '.cup')).write_text(
            f'title {cups[c]}\nabout MARIO KART DS\npicture {key}\norder {100 + c}\ntracks {" ".join(tracks[c * 4:c * 4 + 4])}\n',
            newline='\n')
