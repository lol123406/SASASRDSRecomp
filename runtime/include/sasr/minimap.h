/* The race minimap as data (runtime/src/hle/minimap.c), for a native renderer.
 *
 * On the DS the minimap is engine B's BG2 (the course map, an affine BG scrolled to keep the player
 * at a fixed spot) plus one OBJ icon per racer. The game's minimap object knows what that picture
 * means: the map image (/BG/<course>/MAP_BGMap_<i>.pkg), the world -> map transform from the
 * course's MAPItemTransforms .info (scale, offset, angle) and an icon entry per racer (character,
 * world object). sasr_minimap_read returns that state with every icon at its exact map position
 * (map pixels of the 256x256 image, sub-pixel), so a platform can draw the minimap at any size and
 * layout instead of showing the DS screen. Platform-independent; read with the game stopped. */
#ifndef SASR_MINIMAP_H
#define SASR_MINIMAP_H

#include "sasr/cpu.h"

#define SASR_MINIMAP_ICONS 32

typedef struct {
    float u, v;         /* map pixel the icon is centred on */
    float spin;         /* icon rotation, turns (the game spins a racer's icon while it is hit) */
    int type;           /* the game's entry type (1 = player, 2 = racer, 7 = marker, ...) */
    int player;         /* the local player's icon (drawn last, on top) */
    char name[32];      /* icon: /Sprites/MapIcons/<name>.pkg */
} SasrMinimapIcon;

typedef struct {
    char map_pkg[64];   /* course map image descriptor, e.g. /BG/FINALF/MAP_BGMap_0.pkg */
    int full_view;      /* the game shows the whole map (its MAP view) instead of following */
    float view_u, view_v;   /* map pixel the DS view keeps at its anchor (the player) */
    float zoom;         /* DS view scale (1 = one map pixel per screen pixel) */
    int n;              /* icons, in the game's draw order (later on top) */
    SasrMinimapIcon icon[SASR_MINIMAP_ICONS];
} SasrMinimap;

/* 1 and *out if a race minimap object is live (constructed and not destroyed), else 0. */
int sasr_minimap_read(SasrMinimap *out);

extern int g_sasr_minimap_log;  /* debug: log the raw minimap state every 600 updates */

#endif
