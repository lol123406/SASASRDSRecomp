"""Edits to the game's own front-end screens, applied by scripts/ui/build_fe.py to fresh
disassembly (smos.py listings). Each edit = (exact text, replacement); the text must occur exactly
once in the listing, so a change in the disassembler output fails loudly instead of patching the
wrong place. Leading program counters are part of the anchors on purpose.

SIFF_TEXT: string table edits for Siff scenes, {scene base name: {string hash or old text: new}}.
SIFF_MOVE: object moves in Siff scenes, {scene file name: {object hash: (dx, dy)}}; every keyframe
of the object moves (scripts/ui/siff_move.py).
"""

SMOS = {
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
