"""Edits to the game's own front-end screens, applied by scripts/ui/build_fe.py to fresh
disassembly (smos.py listings). Each edit = (exact text, replacement); the text must occur exactly
once in the listing, so a change in the disassembler output fails loudly instead of patching the
wrong place. Leading program counters are part of the anchors on purpose.

SIFF_TEXT: string table edits for Siff scenes, {scene base name: {string hash or old text: new}}.
SIFF_MOVE: object moves in Siff scenes, {scene file name: {object hash: (dx, dy)}}; every keyframe
of the object moves (scripts/ui/siff_move.py).
"""

# --- track expansion packs (docs/TRACK_IMPORT.md "Menus"): shared bytecode
PORT_TEX = 'Resource/SumoToolResources/PortTextures/'

# push the expansion track to race now (or -1)
RACE_TRACK = '  getglobal $g_GameMode\n  native GP_CurrentRace 0\n  native Port_RaceTrack 2\n'


def _loading_functions():
    """FE_Loading: after the game's own track panel (base track), put the pack track's name, picture
    and logo in; on a Grand Prix also the cup's four names. Variables 36..40 = text buffers."""
    def text(buf, obj):            # [track] -> []: object text = track title
        return ('  setvar 41\n  getvar %d\n  getvar 41\n  pushi 1\n  native Port_TrackText 2\n'
                '  tostring\n  native n5_17 2\n  pop\n  pushu %s\n  hashof\n  getvar %d\n'
                '  native n0_18 2\n  pop\n' % (buf, obj, buf))

    def picture(prefix, field, obj):
        return ('  pushu %s\n  hashof\n  pushs "%s%s"\n  getvar 41\n  pushi %d\n  native Port_TrackText 2\n'
                '  add\n  tostring\n  native n0_26 2\n  pop\n' % (obj, PORT_TEX, prefix, field))

    s = 'L_xp_track:\n' + RACE_TRACK + '  pushi 0\n  lt\n  jf L_xp_track1\n  push0\n  ret\nL_xp_track1:\n'
    s += RACE_TRACK + text(36, '0x98972dc2')
    s += picture('Track_', 2, '0x7356ed0e') + picture('TrackLogo_', 3, '0x35545ca3')
    s += '  push0\n  ret\n'
    s += 'L_xp_single:\n  push0\n  call L_1ce1 0\n  pop\n  push0\n  call L_xp_track 0\n  pop\n  push0\n  ret\n'
    s += 'L_xp_gp:\n  push0\n  call L_1b8d 0\n  pop\n  push0\n  call L_xp_track 0\n  pop\n'
    s += '  pushi 2\n  pushi 0\n  native Port_RaceTrack 2\n  pushi 0\n  lt\n  jf L_xp_gp1\n  push0\n  ret\nL_xp_gp1:\n'
    for race, obj in enumerate(('0xa461e192', '0x5c986d39', '0x0ae56339', '0x5a94a826')):
        s += '  pushi 2\n  pushi %d\n  native Port_RaceTrack 2\n' % race + text(37 + race, obj)
    return s + '  push0\n  ret\n'


SMOS = {
    # Race setup: a picked pack track (Port_RaceTrack) races on its base track's course slot under
    # its own registry name.
    'SetupInGameData': [
        ('L_0456:\n', 'L_0456:\n' + RACE_TRACK + """  dup 1
  pushi 0
  ge
  jf L_xp_none
  dup 1
  native Port_TrackSlot 1
  setglobal g_SelectedTrackIndex
  dup 1
  pushi 0
  native Port_TrackText 2
  tostring
  getglobal g_SelectedTrackIndex
  toint
  native Race_SetTrack 2
  pop
  pop
  jmp L_xp_world
L_xp_none:
  pop
"""),
        ('  0471  pushu $RaceWorld\n', 'L_xp_world:\n  0471  pushu $RaceWorld\n'),
    ],
    # Course select, single race: right past the last column (or the arrow gp_grid.py adds) opens the
    # packs' page (fe/FE_TrackPacks.smc); picking one of the game's courses drops a picked pack track.
    'FE_Track_select_new': [
        ('  0af7  jf L_0b62\n', '  0af7  jf L_xp_open\n'),
        ('  0cfb  getvar 3\n', '  pushi -1\n  native Port_PickTrack 1\n  pop\n  0cfb  getvar 3\n'),
        # arrow: hidden without packs / outside single races
        ('  04f5  pushu TRACKSEL_TOP\n', """  push0
  call L_xp_have 0
  jt L_xp_arrow
  pushu XP_ARROW
  hashof
  native n0_17 1
  pop
L_xp_arrow:
  04f5  pushu TRACKSEL_TOP
"""),
        ('L_08ad:\n  08ad  native n3_24 0 ', """L_08ad:
  native n3_24 0
  jf L_xp_notap
  push0
  call L_xp_have 0
  jf L_xp_notap
  native n3_25 0
  toint
  native n3_26 0
  toint
  pushu XP_ARROW
  hashof
  native n0_30 3
  jf L_xp_notap
  push0
  call L_xp_open 0
  pop
  pushi 0
  ret
L_xp_notap:
  08ad  native n3_24 0 """),
        ('L_0b64:\n', """L_xp_have:
  getglobal $g_GameMode
  pushi 1
  eq
  native Port_TrackCount 0
  pushi 0
  gt
  land
  ret
L_xp_open:
  push0
  call L_xp_have 0
  jf L_0b62
  pushu FE_Background
  pushu 0xa04afa68
  pushi 0
  native Script_Call 3
  pop
  pushu FE_Background
  pushu 0xe405d8cc
  pushi 0
  native Script_Call 3
  pop
  push0
  call L_106b 0
  pop
  pushu TRACKSEL_TOP
  hashof
  native Scene_Detach 1
  pop
  pushu TRACKSEL_BOT
  hashof
  native Scene_Detach 1
  pop
  pushi 1
  setvar 2
  push0
  pushu FE_TrackPacks
  pushi 1
  call L_0194 2
  pop
  push0
  ret
L_0b64:
"""),
    ],
    # Loading screen: the pack track's name, picture and logo over the base track's.
    'FE_Loading': [
        ('.vars 36\n', '.vars 42\n'),
        ('  0eb6  setvar 28\n', '  0eb6  setvar 28\n' + ''.join(
            '  pushu 56\n  native n5_13 1\n  setvar %d\n' % v for v in range(36, 41))),
        ('  183b  call L_1b8d 0 ', '  183b  call L_xp_gp 0 '),
        ('  1889  call L_1ce1 0 ', '  1889  call L_xp_single 0 '),
        ('  18d7  call L_1ce1 0 ', '  18d7  call L_xp_single 0 '),
        ('  2412  getvar 25\n', ''.join('  getvar %d\n  native n5_14 1\n  pop\n' % v for v in range(36, 41)) + '  2412  getvar 25\n'),
        ('L_2688:\n', _loading_functions() + 'L_2688:\n'),
    ],
    # Options menu: the 4th button (NINTENDO WFC SETUP, which launched the WFC utility via the
    # network native n7_3) opens the port's VIDEO SETTINGS screen (fe/FE_VideoOptions.smc).
    'FE_options_menu': [
        ('u:0x10601bec, u:FE_Credits]', 'u:FE_VideoOptions, u:FE_Credits]'),
        ('  06b5  getvar 1\n  06b7  pushi 3\n', '  06b5  getvar 1\n  06b7  pushi 99\n'),   # no WFC special case
        # hide the Wi-Fi logo on that button
        ('  02de  push0\n', '  pushu 0x3030debd\n  native n0_17 1\n  pop\n  02de  push0\n'),
    ],
    # Main menu: the 3rd button (NINTENDO WFC -> FE_WFC_Connect, a dead online service) opens the
    # port's EXTRAS placeholder (fe/FE_Extras.smc).
    'FE_main_menu': [
        ('  02aa  pushu FE_WFC_Connect\n', '  02aa  pushu FE_Extras\n'),
        ('  026d  pushs "nintendowfc"\n', '  026d  pushs "solo_missions"\n'),   # top picture
        ('  0947  pushi 2\n', '  0947  pushi 99\n'),   # no WFC special case (n8_39(1), NWFC return)
        # hide the Wi-Fi logo on that button (with the other row badges)
        ('  0545  push0\n', '  pushu 0x776e4739\n  hashof\n  native n0_17 1\n  pop\n  0545  push0\n'),
    ],
}

SIFF_TEXT = {
    'OptionsMenu': {
        '0x360265f5': 'VIDEO SETTINGS',                               # was NINTENDO WFC SETUP
        '0xa234efc6': 'RACE DETAIL, WIDESCREEN AND THE MINIMAP',      # its description
        '0x5b08cddc': 'PICK A RACE LAYOUT, RUMBLE AND MAP EVERY CONTROLLER BUTTON',
    },
    'MenuScreen': {
        '0xa129793f': 'EXTRAS',                                       # was NINTENDO WFC (main menu)
        '0x16f504b6': 'NEW MODES AND FEATURES - COMING SOON',
        '0xc7b833ff': 'RULES, CONTROLS, VIDEO AND AUDIO SETTINGS',
    },
    # Screen headers are looked up in the persistent background scene's table
    # (FE_Background: Obj_PlayAnim(header text, string id)).
    'GlobalBG': {
        'PORT_VIDEO_TITLE': 'VIDEO',                                  # FE_VideoOptions
        'PORT_CONTROLS_TITLE': 'CONTROLS',                            # FE_ControlOptions (remap)
        'PORT_EXTRAS_TITLE': 'EXTRAS',                                # FE_Extras
    },
}

SIFF_MOVE = {
    # OPTIONS_MENU_BOT (Race Rules rows, reused by VIDEO SETTINGS / CONTROLS): the left value arrow
    # and its touch area sat over the first letter of long values ("FOLLOW", "COURSE").
    'OptionsMenu': {
        '0xff8836d2': (-16, 0),   # left arrow (all its bump keyframes)
        '0x02ace7a9': (-16, 0),   # its touch area
    },
}
