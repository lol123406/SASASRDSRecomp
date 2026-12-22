"""GP cup select as an icon grid (used by scripts/ui/build_fe.py; script: fe/FE_Grand_Prix.smc).

1. Icons: Resource/SumoToolResources/PortTextures/GPCup_<key>.ntft/.ntfp, pal256 64x64 (picture in the
   top-left 56x56), loaded into a grid cell at run time with n0_26. Stock cups are cut from the
   game's own top-screen pictures (Topboximg_grandprix_<key>: the cup trophy in the middle);
   GPCup_locked from Topboximg_locked. Track packs bring their own pictures (track_art.py) and
   Expansions/*.cup; the "default" pictures here are for packs without any. An extra built-in cup:
   a PNG scripts/ui/fe/cups/<key>.png (optional top picture <key>_top.png, else made from the icon)
   and a row in CUPS in FE_Grand_Prix.smc.
2. Scene: MenuScreen gets a bottom-screen scene GP_CUPS_BOT: 6 cells (3 x 2) with a frame, an
   icon and a trophy badge each, a cursor (states POS01..POS06), page arrows, the cup name and a
   page number. The top screen stays MAIN_MENU_TOP (cup picture + description).
   The packs' course page (FE_TrackPacks.smc) gets XT_TRACKS_BOT: 24 cells (6 x 4) of 36x36.
3. TrackSel (the game's course select) gets XP_ARROW, the way to that page.
"""
import json
import os
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
UI = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(UI))
sys.path.insert(0, UI)
import ntft  # noqa: E402
import siff  # noqa: E402
from PIL import Image, ImageDraw  # noqa: E402

TEXDIR = 'Resource/SumoToolResources/texture'
# Port-made pictures go to a NEW folder: adding files to an existing ROM folder renumbers its file
# ids (runtime/src/romfs.c), and the game refers to some texture/ files by id (blank menus).
PORTDIR = 'Resource/SumoToolResources/PortTextures'
STOCK = ['sg1000', 'mastersystem', 'genesis', 'gamegear', 'saturn', 'dreamcast']
ICON = 56                          # picture size inside the 64x64 texture
CELL = 64                          # cell frame
TRACK_CELL, TRACK_ICON = 36, 32    # course page: cell frame, picture (= mkds_menu.TRACK_ICON)
COLS, ROWS = 3, 2
CELL_X = [16, 96, 176]
CELL_Y = [6, 78]
ROW_FONT = '0xc2dce318'            # the menu rows' font (MenuScreen)
ANY_STRING = '0xf087fed3'          # placeholder string id; scripts set the text
PAL = '0x10601bec'                 # palette field every MenuScreen TXTR carries


# ---------------------------------------------------------------- icons

def icon_from_topbox(base):
    """Middle of a 214x99 top-screen picture (the trophy), as a 56x56 icon."""
    img = ntft.load(base, 256, 128)
    cx, side = 107, 99
    crop = img.crop((cx - side // 2, 0, cx - side // 2 + side, side))
    return crop.resize((ICON, ICON), Image.LANCZOS)


def icon_texture(pic):
    tex = Image.new('RGBA', (64, 64), (0, 0, 0, 0))
    tex.paste(pic.convert('RGBA').resize((ICON, ICON), Image.LANCZOS), (0, 0))
    return tex


def make_icons(out_mods):
    src = os.path.join(ROOT, 'extract', 'files', TEXDIR)
    dst = os.path.join(out_mods, PORTDIR)
    made = {}
    for key in STOCK:
        made[key] = icon_texture(icon_from_topbox(os.path.join(src, 'Topboximg_grandprix_' + key)))
    made['locked'] = icon_texture(icon_from_topbox(os.path.join(src, 'Topboximg_locked')))
    extra = os.path.join(HERE, 'cups')
    if os.path.isdir(extra):
        for fn in sorted(os.listdir(extra)):
            name, ext = os.path.splitext(fn)
            if ext.lower() != '.png' or name.endswith('_top'):
                continue
            pic = Image.open(os.path.join(extra, fn)).convert('RGBA')
            made[name] = icon_texture(pic)
            # top-screen picture: cups/<key>_top.png (214x99 used of 256x128), else the icon
            # over the stock checker background (the Chao Cup picture with its trophy covered)
            top_png = os.path.join(extra, name + '_top.png')
            if os.path.exists(top_png):
                top = pad_to(Image.open(top_png).convert('RGBA'), 256, 128)
            else:
                top = ntft.load(os.path.join(src, 'Topboximg_grandprix_sg1000'), 256, 128)
                top.paste(pic.resize((99, 99), Image.LANCZOS), (107 - 49, 0), pic.resize((99, 99), Image.LANCZOS))
            ntft.save(top, os.path.join(out_mods, PORTDIR, 'Topboximg_grandprix_' + name))
    default_pictures(src, dst, made)
    for key, tex in made.items():
        ntft.save(tex, os.path.join(dst, 'GPCup_' + key))
    print('gp_grid: %d cup icons -> %s/GPCup_*' % (len(made), PORTDIR))
    return made


def default_pictures(src, dst, made):
    """Pictures for packs that bring none: the stock checker background / an empty logo."""
    top = ntft.load(os.path.join(src, 'Topboximg_locked'), 256, 128)
    ntft.save(top, os.path.join(dst, 'Topboximg_grandprix_default'))
    ntft.save(top, os.path.join(dst, 'Track_default'))
    ntft.save(made['locked'].crop((0, 0, ICON, ICON)).resize((TRACK_ICON, TRACK_ICON), Image.LANCZOS),
              os.path.join(dst, 'TrackIcon_default'))
    ntft.save(Image.new('RGBA', (128, 64), (0, 0, 0, 0)), os.path.join(dst, 'TrackLogo_default'))
    made['default'] = made['locked']


# ---------------------------------------------------------------- scene art

def frame_png(size, inner, ring, colors):
    """Rounded square frame: outline, ring of `ring` px, inner fill (None = transparent)."""
    w = h = size
    img = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle((0, 0, w - 1, h - 1), radius=6, fill=colors[0])
    d.rounded_rectangle((1, 1, w - 2, h - 2), radius=5, fill=colors[1])
    if inner is None:
        d.rounded_rectangle((ring, ring, w - 1 - ring, h - 1 - ring), radius=3, fill=(0, 0, 0, 0))
    else:
        d.rounded_rectangle((ring, ring, w - 1 - ring, h - 1 - ring), radius=3, fill=colors[0])
        d.rectangle((ring + 1, ring + 1, w - 2 - ring, h - 2 - ring), fill=inner)
    return img


def arrow_png(left):
    img = Image.new('RGBA', (16, 16), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    pts = [(12, 1), (3, 8), (12, 15)] if left else [(3, 1), (12, 8), (3, 15)]
    d.polygon(pts, fill=(255, 210, 0, 255), outline=(40, 20, 0, 255))
    return img


def pad_to(img, w, h):
    out = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    out.paste(img, (0, 0))
    return out


# ---------------------------------------------------------------- scene

def key(name, frame, x, y, on=True):
    return {'name': name, 'frame': frame, 'color': '#FFFFFFFF', 'x': x, 'y': y,
            'scale_x': 1, 'scale_y': 1, 'flags': 65536 if on else 0}


def add_scene(doc, work):
    """Add the GP_CUPS_BOT scene (objects, keyframes, textures) to a decoded MenuScreen."""
    texs = doc['textures']['textures']
    objs = doc['objects']['objects']
    tracks = doc['keyframes']['tracks']
    tdir = os.path.join(work, 'textures')

    def texture(name, img, fmt, size, image):
        img = pad_to(img, *size)
        img.save(os.path.join(tdir, name + '.png'))
        texs.append({'name': name, 'format': fmt, 'color0_transparent': True, 'size': list(size),
                     'image_size': list(image), 'png': 'textures/%s.png' % name, 'flag': 1})

    def txtr(name, tex, layer, x, y, w, h):
        objs.append({'name': name, 'type': 'TXTR', 'texture': tex, 'palette': PAL, 'layer': layer, 'u28': 1})
        tracks.append({'object': name, 'width': w, 'height': h, 'keys': [key('KEYFRAME_0', 0, x, y)]})
        return name

    def text(name, layer, x, y):
        objs.append({'name': name, 'type': 'TEXT', 'font': ROW_FONT, 'string': ANY_STRING,
                     'layer': layer, 'u2c': 1600})
        tracks.append({'object': name, 'width': 256, 'height': 192, 'keys': [key('KEYFRAME_0', 0, x, y)]})
        return name

    def grop(name, children, keys):
        objs.append({'name': name, 'type': 'GROP', 'layer': 100, 'children': children})
        tracks.append({'object': name, 'width': 256, 'height': 192, 'keys': keys})
        return name

    navy, white, orange = (16, 24, 64, 255), (255, 255, 255, 255), (255, 170, 0, 255)
    texture('GP_CELL_TEX', frame_png(CELL, (20, 70, 170, 255), 3, (navy, white)), 'pal16', (64, 64), (CELL, CELL))
    texture('GP_CURSOR_TEX', frame_png(CELL + 8, None, 5, ((60, 30, 0, 255), orange)), 'pal16', (128, 128), (CELL + 8, CELL + 8))
    texture('GP_ARROW_L_TEX', arrow_png(True), 'pal16', (16, 16), (16, 16))
    texture('GP_ARROW_R_TEX', arrow_png(False), 'pal16', (16, 16), (16, 16))
    placeholder = Image.open(os.path.join(tdir, 'GP_CELL_TEX.png')).crop((4, 4, 4 + ICON, 4 + ICON))

    roots = []
    cells = []
    for i in range(COLS * ROWS):
        x, y = CELL_X[i % COLS], CELL_Y[i // COLS]
        texture('GP_ICON%d_TEX' % i, placeholder, 'pal256', (64, 64), (ICON, ICON))
        kids = [txtr('GP_CELL%d_BG' % i, 'GP_CELL_TEX', 199, 0, 0, CELL, CELL),
                txtr('GP_CELL%d_ICON' % i, 'GP_ICON%d_TEX' % i, 197, 4, 4, ICON, ICON),
                txtr('GP_CELL%d_TROPHY' % i, '0x765faabb', 195, CELL - 18, 2, 16, 16)]
        cells.append(grop('GP_CELL%d' % i, kids, [key('KEYFRAME_0', 0, x, y)]))
    cursor = txtr('GP_CURSOR_FRAME', 'GP_CURSOR_TEX', 198, 0, 0, CELL + 8, CELL + 8)
    roots_keys = [key('OFF', 0, 0, 0, False)] + [
        key('POS%02d' % (i + 1), 45 + i, CELL_X[i % COLS] - 4, CELL_Y[i // COLS] - 4)
        for i in range(COLS * ROWS)]
    cur = grop('GP_CURSOR', [cursor], roots_keys)
    arrows = [txtr('GP_ARROW_L', 'GP_ARROW_L_TEX', 196, 0, 62, 16, 16),
              txtr('GP_ARROW_R', 'GP_ARROW_R_TEX', 196, 240, 62, 16, 16)]
    name = text('GP_NAME', 196, 18, 163)
    page = text('GP_PAGE', 196, 206, 163)
    # intro / outro (n0_8 anim pairs, the same names as the menu lists): slide in from the right in
    # 8 frames (the game's own panels take 5-8; 20 felt slow, user report)
    grid = grop('GP_GRID', cells + [cur] + arrows + [name, page],
                [key('OFF', 0, 0, 0, False), key('0x87ea5032', 10, 256, 0), key('0xd5af5591', 18, 0, 0),
                 key('0xcf96ea4e', 23, 0, 0), key('0x06d2f3e6', 31, -256, 0)])
    roots.append(grid)
    doc['scenes']['scenes'].append({'name': 'GP_CUPS_BOT', 'width': 256, 'height': 192, 'roots': roots})

    # XT_TRACKS_BOT: the packs' course page, 24 courses in the cells of the game's own course select
    texture('XT_CELL_TEX', frame_png(TRACK_CELL, (20, 70, 170, 255), 1, (navy, white)), 'pal16', (64, 64), (TRACK_CELL, TRACK_CELL))
    texture('XT_CURSOR_TEX', frame_png(TRACK_CELL + 4, None, 4, ((60, 30, 0, 255), orange)), 'pal16', (64, 64), (TRACK_CELL + 4, TRACK_CELL + 4))
    blank = Image.new('RGBA', (TRACK_ICON, TRACK_ICON), (20, 70, 170, 255))
    cells, spots = [], []
    for i in range(24):
        x, y = 20 + 35 * (i % 6), 6 + 35 * (i // 6)
        spots.append((x, y))
        texture('XT_ICON%d_TEX' % i, blank, 'pal256', (32, 32), (TRACK_ICON, TRACK_ICON))
        kids = [txtr('XT_CELL%d_BG' % i, 'XT_CELL_TEX', 199, 0, 0, TRACK_CELL, TRACK_CELL),
                txtr('XT_CELL%d_ICON' % i, 'XT_ICON%d_TEX' % i, 197, 2, 2, TRACK_ICON, TRACK_ICON)]
        cells.append(grop('XT_CELL%d' % i, kids, [key('KEYFRAME_0', 0, x, y)]))
    cur = grop('XT_CURSOR', [txtr('XT_CURSOR_FRAME', 'XT_CURSOR_TEX', 196, 0, 0, TRACK_CELL + 4, TRACK_CELL + 4)],
               [key('OFF', 0, 0, 0, False)] + [key('POS%02d' % (i + 1), 45 + i, x - 2, y - 2) for i, (x, y) in enumerate(spots)])
    arrows = [txtr('XT_ARROW_L', 'GP_ARROW_L_TEX', 195, 0, 68, 16, 16),
              txtr('XT_ARROW_R', 'GP_ARROW_R_TEX', 195, 238, 68, 16, 16)]
    grid = grop('XT_GRID', cells + [cur] + arrows + [text('XT_PAGE', 195, 230, 130)],
                [key('OFF', 0, 0, 0, False), key('0x87ea5032', 10, 256, 0), key('0xd5af5591', 18, 0, 0),
                 key('0xcf96ea4e', 23, 0, 0), key('0x06d2f3e6', 31, -256, 0)])
    doc['scenes']['scenes'].append({'name': 'XT_TRACKS_BOT', 'width': 256, 'height': 192, 'roots': [grid]})


def add_arrow(doc, work):
    """TrackSel: XP_ARROW at the right edge of the course grid (moves with the grid's panel)."""
    img = arrow_png(False)
    img.save(os.path.join(work, 'textures', 'XP_ARROW_TEX.png'))
    doc['textures']['textures'].append(
        {'name': 'XP_ARROW_TEX', 'format': 'pal16', 'color0_transparent': True, 'size': [16, 16],
         'image_size': [16, 16], 'png': 'textures/XP_ARROW_TEX.png', 'flag': 1})
    doc['objects']['objects'].append({'name': 'XP_ARROW', 'type': 'TXTR', 'texture': 'XP_ARROW_TEX',
                                      'palette': PAL, 'layer': 190, 'u28': 1})
    doc['keyframes']['tracks'].append({'object': 'XP_ARROW', 'width': 16, 'height': 16,
                                       'keys': [key('KEYFRAME_0', 0, 240, 68)]})
    for o in doc['objects']['objects']:
        if o['name'] == '0x2729f2ee':
            o['children'].append('XP_ARROW')


def apply(out_mods, work_root):
    make_icons(out_mods)
    edit_scene(out_mods, work_root, 'MenuScreen', add_scene)
    edit_scene(out_mods, work_root, 'TrackSel', add_arrow)


def edit_scene(out_mods, work_root, name, edit):
    src = os.path.join(ROOT, 'extract', 'ui', name)
    work = os.path.join(work_root, name)
    if os.path.isdir(work):
        shutil.rmtree(work)
    shutil.copytree(src, work)
    doc = json.load(open(os.path.join(work, 'siff.json'), encoding='utf-8'))
    edit(doc, work)
    dat, rel = siff.encode_doc(doc, siff.Ctx(work))
    out = os.path.join(out_mods, doc['source'])
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out + '.dat', 'wb').write(siff.lz10_compress(dat))
    open(out + '.rel', 'wb').write(rel)
    print('gp_grid: %s.dat' % doc['source'])
