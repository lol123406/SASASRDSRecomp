/* Track expansion packs (runtime/src/hle/track_registry.c): extra tracks registered in the game's
 * track registry from "/Expansions/<name>.trk" files, each borrowing a base track's world. */
#ifndef SASR_TRACK_REGISTRY_H
#define SASR_TRACK_REGISTRY_H

#include "sasr/cpu.h"

#define SASR_TRACK_EXPANSIONS_MAX 128
#define SASR_TRACK_CUPS_MAX 32
#define SASR_TRACK_TEXT 48            /* longest text + 1 */

typedef struct {
    char name[20];        /* registry name = folder under Tracks/ */
    char base[20];        /* registry name of the base track */
    u32 stage, level;     /* world and level copied from the base record */
    s32 track_index;      /* base record's track index (records, ghosts) */
    int registered;       /* inserted into the game's registry */
    char title[SASR_TRACK_TEXT];     /* menu name ("title" line, else the registry name) */
    char picture[SASR_TRACK_TEXT];   /* PortTextures/Track_<picture>, TrackIcon_<picture>; "" = none */
    char logo[SASR_TRACK_TEXT];      /* PortTextures/TrackLogo_<logo>; "" = none */
    char music[40];       /* sequence name in /Audio/ssr.sdat ("music" line); "" = the base world's songs */
    float music_level;          /* times as loud */
    float gravity;        /* times the game's own pull on airborne racers ("gravity" line, else 1) */
    uint32_t fog;         /* 32: fog_table replaces the game's linear one ("fog" line) */
    uint8_t fog_table[32];
    float sky;            /* its sky dome is a model of this scale that stands still in the world ("sky" line); 0 = the
                           * game's kind, carried along by the camera */
    int order;            /* menu order: position in the cups, then by file */
} SasrTrackExpansion;

/* A Grand Prix cup of expansion tracks, from "/Expansions/<name>.cup". */
typedef struct {
    char title[SASR_TRACK_TEXT], about[SASR_TRACK_TEXT];
    char picture[SASR_TRACK_TEXT];   /* PortTextures/GPCup_<picture>, Topboximg_grandprix_<picture> */
    int order;
    int track[4];         /* indices into the expansion list */
} SasrTrackCup;

/* Declared expansions (scanned from the ROM image on first use). */
int sasr_track_expansions(const SasrTrackExpansion **list);
int sasr_track_cups(const SasrTrackCup **list);
/* The menus' choice (scripts/ui/fe): a cup or a single-race track, -1 = one of the game's own.
 * race_track(mode, race): the expansion to race in $g_GameMode mode (2 Grand Prix: race 0..3 of the
 * picked cup, 1 single race: the picked track, others none), or -1. */
void sasr_track_pick_cup(int cup);
void sasr_track_pick_track(int track);
int sasr_track_race_track(int mode, int race);
/* 1 while the selected track is an expansion (its record key's level >= 0x100). */
int sasr_track_expansion_selected(void);

/* Animated textures of pack tracks: brings the display list of a scene instance up to date before it is drawn. */
void sasr_track_anim(uint32_t inst);
/* Map objects (track_objects.c): builds the display list of a pack track's object chunk (file = its tNd). */
void sasr_track_objects(uint32_t file, uint32_t tick);
/* What the map objects do to a racer at this step; (nx, nz) points from the object to it. proof: nothing spins it out
 * (1: it just was, 2: a star or the like).
 * Objects that give way when hit do so here. */
enum { SASR_TOUCH_NONE, SASR_TOUCH_SPIN, SASR_TOUCH_SOLID, SASR_TOUCH_BUMP };
void sasr_track_dust(uint32_t racer, uint32_t effect, uint32_t tick);   /* every update on ground that throws it up */
int sasr_track_objects_touch(uint32_t racer, uint32_t tick, int proof, float *nx, float *nz);
/* Item boxes that follow a path: as the game sets one up at a place (fx32, world), and before each of its updates. */
void sasr_track_box_set(uint32_t box, const int32_t *at);
void sasr_track_box_move(uint32_t box, uint32_t tick);
/* The camera stays where it was while the player's kart sinks: puts the kept eye and target there; 0: it is free. */
int sasr_track_camera_held(int32_t *eye, int32_t *target);
/* How far a moving platform takes a racer that stands on it this step (world units); 0: it stands on none. */
int sasr_track_objects_carry(uint32_t racer, uint32_t tick, float *way, float *turn);

/* What the objects sound like (track_sounds.c), and what that asks of them (track_objects.c); object: its number. */
void sasr_track_sounds_load(const char *name);
void sasr_track_sounds(uint32_t tick);
void sasr_track_sounds_touch(uint32_t object, uint32_t racer, uint32_t tick, int star);
void sasr_track_sounds_roll(uint32_t racer, uint32_t clip, uint32_t tick);     /* every update on such ground */
uint32_t sasr_track_objects_player(void);                       /* the player's racer; 0: none yet */
int32_t sasr_track_object_step(uint32_t object, uint32_t tick); /* step of its motion; -1: gone, or waits */
int32_t sasr_track_object_hit(uint32_t object, uint32_t tick);  /* steps since it was hit; -1: it was not */
int32_t sasr_track_object_lunged(uint32_t tick);                /* 0 at the step the Chain Chomp starts for the player, else -1 */
int sasr_track_object_place(uint32_t object, uint32_t tick, int fixed, float *at);      /* 0: hidden */

#endif
