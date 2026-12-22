/* Per-element 16:9 layout rules for the 3D-drawn UI screens. See ui_layout.h. */
#include "ui_layout.h"
#include "sasr/romfs.h"
#include "sasr/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Default rules, from the user's templates (docs/crudetemplate2.png, docs/UI_16x9.md). */
static const char *k_default_rules =
    "# Scenes: each UI screen loads its description (Assets/<Screen>.dat) when it opens; a race\n"
    "# loads its track (races use the race layout).\n"
    "scene - */Assets/Common_text*\n"
    "scene - */Assets/GlobalBG*\n"
    "scene none */Assets/bootseq*\n"
    "scene none /Tracks/*\n"
    "scene none */Assets/TutorialHud*\n"
    "scene title */Assets/title.dat\n"
    "scene title */Assets/title_*.dat\n"
    "scene menu */Assets/*.dat\n"
    "\n"
    "# Title: the logo screen alone; its sky widened to the output; the bottom screen's\n"
    "# 'PRESS THE A BUTTON' line moved under the logo; the car art dropped.\n"
    "layout title single\n"
    "rule title any cover notex : fill\n"
    "rule title top w>=4096 : stretch\n"
    "rule title bottom in 0 140 256 172 w<4096 : move top 0 16\n"
    "rule title bottom : hide\n"
    "\n"
    "# Menus (docs/crudetemplate2.png, crudebuycarscreen.png, crudetrackselect.png): both\n"
    "# screens side by side, each half the output wide; behind them the screens' own scrolling\n"
    "# backgrounds (SEGA pattern left, clouds right, crossfaded); the bottom strip's button\n"
    "# prompts to the output corners, larger, under its bar stretched across the output.\n"
    "# Full-screen quads in front of the background (modal dims, fades) cover the whole output.\n"
    "layout menu pair\n"
    "background menu backdrop bottom:tile top:cover 0.31 0.68\n"
    "background menu gradient 0:010745 0.31:010745 0.5:013E77 0.68:0092C1 1:00D7FF\n"
    "set menu pair_top 0.015\n"
    "set menu pair_width 1.0\n"
    "set menu margin 0.02\n"
    "rule menu any w>=4096 : backdrop\n"
    "rule menu any cover notex : fill\n"
    "rule menu bottom in 0 150 256 192 wider 128 : bar 1.35\n"
    "rule menu bottom in 0 150 256 192 : corner 1.35\n"
    "\n"
    "# Native panels (crudebuycarscreen.png, crudetrackselect.png): the racer's stats under its\n"
    "# picture (racer select, shop), the course's map spinning under its picture (course select).\n"
    "# The stats step aside while the game shows its own (Y), recognised by its five bar frames;\n"
    "# the map shows while the game offers its own (the X button: not for locked courses).\n"
    "panel stats */Assets/charselect* 0.535 0.64 0.965 0.875 unless top in 110 70 222 142 wider 90 tex\n"
    "panel stats */Assets/Shop_char* 0.535 0.655 0.965 0.875 unless top in 110 70 222 142 wider 90 tex\n"
    "panel map */Assets/TrackSel* 0.5 0.53 0.86 0.93 if bottom in 196 150 224 176 tex\n"
    "# Track packs' course page (fe/FE_TrackPacks.smc): the pack course's own map, picked by its picture.\n"
    "panel map */Assets/MenuScreen* 0.5 0.53 0.86 0.93\n"
    "pick course */PortTextures/Track_* /BG/*/MAP_BGMap_0.pkg\n"
    "pick racer */Charsel_TopboxChar_Sonic.* Sonic\n"
    "pick racer */Charsel_TopboxChar_Tails.* Tails\n"
    "pick racer */Charsel_TopboxChar_Amy.* Amy_Rose\n"
    "pick racer */Charsel_TopboxChar_DrEggman.* Eggman\n"
    "pick racer */Charsel_TopboxChar_Shadow.* Shadow\n"
    "pick racer */Charsel_TopboxChar_Knuckles.* Knuckles\n"
    "pick racer */Charsel_TopboxChar_Big.* Big_The_Cat\n"
    "pick racer */Charsel_TopboxChar_Aiai.* AiAi\n"
    "pick racer */Charsel_TopboxChar_BillyHatcher.* Billy_Hatcher\n"
    "pick racer */Charsel_TopboxChar_Amigo.* SambadeAmigo\n"
    "pick racer */Charsel_TopboxChar_Beat.* Beat\n"
    "pick racer */Charsel_TopboxChar_Ulala.* Ulala\n"
    "pick racer */Charsel_TopboxChar_Ryo.* Ryo\n"
    "pick racer */Charsel_TopboxChar_Opa.* OpaOpa\n"
    "pick racer */Charsel_TopboxChar_AlexKidd.* AlexKidd\n"
    "pick racer */Charsel_TopboxChar_BDJoe.* Crazy_Taxi\n"
    "pick racer */Charsel_TopboxChar_JackyBryant.* Virtua_Fighter\n"
    "pick racer */Charsel_TopboxChar_Chuchu.* ChuChuRocket\n"
    "pick racer */Charsel_TopboxChar_Zombio.* House_Of_The_Dead\n"
    "pick racer */Charsel_TopboxChar_Bonza.* Bonanza_bros\n"
    "pick racer */Charsel_TopboxChar_Locked.* -\n"
    "pick course */tracksel_trackimage_topscrn_sonic_seaside01.* /BG/SSH/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_seaside02.* /BG/SSH/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_seaside03.* /BG/SSH/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_seasidearena.* /BG/SSHA/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_casino01.* /BG/CP/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_casino02.* /BG/CP/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_casino03.* /BG/CP/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_fortress01.* /BG/FINALF/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_fortress02.* /BG/FINALF/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_sonic_fortress03.* /BG/FINALF/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_billyhatcher01.* /BG/BILLYH/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_billyhatcher02.* /BG/BILLYH/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_billyhatcher03.* /BG/BILLYH/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_hotd01.* /BG/HOTD/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_hotd02.* /BG/HOTD/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_hotd03.* /BG/HOTD/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_hotdarena.* /BG/HOTDA/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_jetset01.* /BG/JSRF/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_jetset02.* /BG/JSRF/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_jetset03.* /BG/JSRF/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_monkeyball01.* /BG/SMB/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_monkeyball02.* /BG/SMB/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_monkeyball03.* /BG/SMB/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_monkeyballarena.* /BG/SMBA/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_samba01.* /BG/SDA/MAP_BGMap_0.pkg\n"
    "pick course */tracksel_trackimage_topscrn_samba02.* /BG/SDA/MAP_BGMap_1.pkg\n"
    "pick course */tracksel_trackimage_topscrn_samba03.* /BG/SDA/MAP_BGMap_2.pkg\n"
    "pick course */tracksel_trackimage_topscrn_locked.* -\n";

enum { A_KEEP, A_HIDE, A_STRETCH, A_FILL, A_CORNER, A_BAR, A_MOVE, A_BACKDROP };
#define MAX_SCENES 16
#define MAX_PATTERNS 64
#define MAX_RULES 128
#define MAX_STOPS 8
#define MAX_TOUCH 16
#define MAX_PANELS 16
#define MAX_PICKS 96

typedef struct {
    char name[24];
    int layout;
    int nstops;
    float stop_pos[MAX_STOPS];
    u32 stop_rgb[MAX_STOPS];
    float pair_top, pair_width, margin;
    int backdrop, bd_scr[2], bd_mode[2];
    float bd_x0, bd_x1;
} Scene;
typedef struct { int scene; char pat[96]; } Pattern;     /* scene -1 = no change */
typedef struct {
    int scene, screen;                      /* screen 0 top, 1 bottom, 2 any */
    int has_in; float x0, y0, x1, y1;
    int cover;                              /* bounding box covers the whole screen */
    int tex;                                /* 1 textured only, -1 untextured only */
    s32 wlo, whi;                           /* w in [wlo, whi) */
    float wider, narrower;
    int action; float a0, a1, a2;
} Rule;
typedef struct {
    int kind;                               /* UI_PANEL_* */
    char pat[96];                           /* scene file pattern */
    float x0, y0, x1, y1;                   /* fractions of the output */
    int has_unless; Rule unless;            /* hidden while a polygon matches (the game's own) */
    int has_if; Rule ifc;                   /* shown only while a polygon matches */
} Panel;
typedef struct { int cat; char pat[96]; char value[96]; } Pick;   /* value "" = none; '*' = what the pattern's last '*'
                                                                  * matched, without the extension */
typedef struct {
    Scene scene[MAX_SCENES]; int nscene;
    Pattern pat[MAX_PATTERNS]; int npat;
    Rule rule[MAX_RULES]; int nrule;
    Panel panel[MAX_PANELS]; int npanel;
    Pick pick[MAX_PICKS]; int npick;
} RuleSet;

static RuleSet s_rs;
/* Scene state: written from the game thread (ROM reads) into the live copies; ui_layout_latch()
 * copies them to the frame view the renderer reads while the game is stopped, so a frame drawn
 * while the game runs on sees one consistent scene. */
static volatile int s_scene_live = -1;
static const char *volatile s_scene_file_live;   /* last file that selected a scene (romfs path, stable) */
static volatile int s_pick_live[UI_PICK_COUNT] = { -1, -1 };   /* index into s_rs.pick, per category */
static volatile u32 s_pick_gen_live[UI_PICK_COUNT];
static char s_pick_text_live[UI_PICK_COUNT][96];     /* its value, filled in */
static int s_scene = -1;
static const char *s_scene_file;
static int s_pick[UI_PICK_COUNT] = { -1, -1 };
static u32 s_pick_gen[UI_PICK_COUNT];
static char s_pick_text[UI_PICK_COUNT][96];
static u8 s_unless_hit[MAX_PANELS];         /* this frame: the panel's 'unless' matched */
static u8 s_if_hit[MAX_PANELS];             /* this frame: the panel's 'if' matched */
static int s_W, s_H;
static UiXform s_base[2];                   /* each screen's own transform this frame */
static int s_rect[2][4];
static struct { float x0, y0, x1, y1; UiXform xf; } s_touch[MAX_TOUCH];
static int s_ntouch;

/* ------------------------------------------------------------------ parsing */
static int find_scene(RuleSet *rs, const char *name, int create)
{
    for (int i = 0; i < rs->nscene; i++) if (!strcmp(rs->scene[i].name, name)) return i;
    if (!create || rs->nscene >= MAX_SCENES) return -1;
    Scene *s = &rs->scene[rs->nscene];
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->layout = UI_LAYOUT_NONE;
    s->pair_top = 0.04f; s->pair_width = 0.96f; s->margin = 0.02f;
    return rs->nscene++;
}

/* Conditions from tok[i] up to ':' or the end; returns the index of the stopping token, -1 on error. */
static int parse_conds(char **tok, int nt, int i, Rule *r)
{
    r->wlo = -0x7FFFFFFF; r->whi = 0x7FFFFFFF; r->narrower = 1e9f;
    for (; i < nt && strcmp(tok[i], ":") && strcmp(tok[i], "if") && strcmp(tok[i], "unless"); i++) {
        if (!strcmp(tok[i], "in") && i + 4 < nt) {
            r->has_in = 1;
            r->x0 = (float)atof(tok[i + 1]); r->y0 = (float)atof(tok[i + 2]);
            r->x1 = (float)atof(tok[i + 3]); r->y1 = (float)atof(tok[i + 4]);
            i += 4;
        } else if (!strncmp(tok[i], "w>=", 3)) r->wlo = atoi(tok[i] + 3);
        else if (!strncmp(tok[i], "w<", 2)) r->whi = atoi(tok[i] + 2);
        else if (!strcmp(tok[i], "cover")) r->cover = 1;
        else if (!strcmp(tok[i], "tex")) r->tex = 1;
        else if (!strcmp(tok[i], "notex")) r->tex = -1;
        else if (!strcmp(tok[i], "wider") && i + 1 < nt) r->wider = (float)atof(tok[++i]);
        else if (!strcmp(tok[i], "narrower") && i + 1 < nt) r->narrower = (float)atof(tok[++i]);
        else return -1;
    }
    return i;
}

static int parse_screen(const char *t) { return !strcmp(t, "top") ? 0 : !strcmp(t, "bottom") ? 1 : !strcmp(t, "any") ? 2 : -1; }

static int parse(RuleSet *rs, const char *text)
{
    memset(rs, 0, sizeof *rs);
    char line[512];
    int lineno = 0;
    while (*text) {
        size_t n = strcspn(text, "\n");
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, text, n); line[n] = 0;
        text += n; if (*text) text++;
        lineno++;
        char *hash = strchr(line, '#'); if (hash) *hash = 0;
        char *tok[40]; int nt = 0;
        for (char *t = strtok(line, " \t\r"); t && nt < 40; t = strtok(NULL, " \t\r")) tok[nt++] = t;
        if (!nt) continue;
        int bad = 0;
        if (!strcmp(tok[0], "scene") && nt == 3) {
            if (rs->npat >= MAX_PATTERNS) { bad = 1; goto done; }
            Pattern *p = &rs->pat[rs->npat++];
            p->scene = strcmp(tok[1], "-") ? find_scene(rs, tok[1], 1) : -1;
            snprintf(p->pat, sizeof p->pat, "%s", tok[2]);
        } else if (!strcmp(tok[0], "layout") && nt == 3) {
            int s = find_scene(rs, tok[1], 1);
            if (s < 0) { bad = 1; goto done; }
            rs->scene[s].layout = !strcmp(tok[2], "pair") ? UI_LAYOUT_PAIR : !strcmp(tok[2], "single") ? UI_LAYOUT_SINGLE : UI_LAYOUT_NONE;
        } else if (!strcmp(tok[0], "background") && nt >= 3) {
            int s = find_scene(rs, tok[1], 1);
            if (s < 0) { bad = 1; goto done; }
            Scene *S = &rs->scene[s];
            if (!strcmp(tok[2], "backdrop")) {
                if (nt != 7) { bad = 1; goto done; }
                for (int k = 0; k < 2; k++) {
                    const char *t = tok[3 + k];
                    S->bd_scr[k] = !strncmp(t, "top:", 4) ? 0 : !strncmp(t, "bottom:", 7) ? 1 : -1;
                    const char *m = strchr(t, ':');
                    S->bd_mode[k] = m && !strcmp(m + 1, "cover") ? 1 : m && !strcmp(m + 1, "tile") ? 0 : -1;
                    if (S->bd_scr[k] < 0 || S->bd_mode[k] < 0) { bad = 1; goto done; }
                }
                S->bd_x0 = (float)atof(tok[5]); S->bd_x1 = (float)atof(tok[6]);
                S->backdrop = 1;
                goto done;
            }
            S->nstops = 0;
            if (!strcmp(tok[2], "gradient"))
                for (int i = 3; i < nt && S->nstops < MAX_STOPS; i++) {
                    float pos; unsigned rgb;
                    if (sscanf(tok[i], "%f:%x", &pos, &rgb) != 2) { bad = 1; break; }
                    S->stop_pos[S->nstops] = pos; S->stop_rgb[S->nstops] = rgb; S->nstops++;
                }
        } else if (!strcmp(tok[0], "set") && nt == 4) {
            int s = find_scene(rs, tok[1], 1);
            if (s < 0) { bad = 1; goto done; }
            float v = (float)atof(tok[3]);
            if (!strcmp(tok[2], "pair_top")) rs->scene[s].pair_top = v;
            else if (!strcmp(tok[2], "pair_width")) rs->scene[s].pair_width = v;
            else if (!strcmp(tok[2], "margin")) rs->scene[s].margin = v;
            else bad = 1;
        } else if (!strcmp(tok[0], "rule") && nt >= 5) {
            if (rs->nrule >= MAX_RULES) { bad = 1; goto done; }
            Rule *r = &rs->rule[rs->nrule];
            memset(r, 0, sizeof *r);
            r->scene = find_scene(rs, tok[1], 1);
            r->screen = parse_screen(tok[2]);
            if (r->scene < 0 || r->screen < 0) { bad = 1; goto done; }
            int i = parse_conds(tok, nt, 3, r);
            if (i < 0 || i + 1 >= nt) { bad = 1; goto done; }
            const char *a = tok[i + 1];
            if (!strcmp(a, "keep")) r->action = A_KEEP;
            else if (!strcmp(a, "hide")) r->action = A_HIDE;
            else if (!strcmp(a, "stretch")) r->action = A_STRETCH;
            else if (!strcmp(a, "fill")) r->action = A_FILL;
            else if (!strcmp(a, "corner") && i + 2 < nt) { r->action = A_CORNER; r->a0 = (float)atof(tok[i + 2]); }
            else if (!strcmp(a, "bar") && i + 2 < nt) { r->action = A_BAR; r->a0 = (float)atof(tok[i + 2]); }
            else if (!strcmp(a, "backdrop")) r->action = A_BACKDROP;
            else if (!strcmp(a, "move") && i + 4 < nt) {
                r->action = A_MOVE;
                r->a0 = !strcmp(tok[i + 2], "bottom") ? 1.0f : 0.0f;
                r->a1 = (float)atof(tok[i + 3]); r->a2 = (float)atof(tok[i + 4]);
            } else { bad = 1; goto done; }
            rs->nrule++;
        } else if (!strcmp(tok[0], "panel") && nt >= 7) {
            if (rs->npanel >= MAX_PANELS) { bad = 1; goto done; }
            Panel *P = &rs->panel[rs->npanel];
            memset(P, 0, sizeof *P);
            P->kind = !strcmp(tok[1], "stats") ? UI_PANEL_STATS : !strcmp(tok[1], "map") ? UI_PANEL_MAP : -1;
            if (P->kind < 0) { bad = 1; goto done; }
            snprintf(P->pat, sizeof P->pat, "%s", tok[2]);
            P->x0 = (float)atof(tok[3]); P->y0 = (float)atof(tok[4]);
            P->x1 = (float)atof(tok[5]); P->y1 = (float)atof(tok[6]);
            for (int i = 7; i < nt;) {
                int un = !strcmp(tok[i], "unless");
                if ((!un && strcmp(tok[i], "if")) || i + 1 >= nt) { bad = 1; goto done; }
                Rule *c = un ? &P->unless : &P->ifc;
                if ((c->screen = parse_screen(tok[i + 1])) < 0) { bad = 1; goto done; }
                i = parse_conds(tok, nt, i + 2, c);
                if (i < 0 || (i < nt && !strcmp(tok[i], ":"))) { bad = 1; goto done; }
                if (un) P->has_unless = 1; else P->has_if = 1;
            }
            rs->npanel++;
        } else if (!strcmp(tok[0], "pick") && nt == 4) {
            if (rs->npick >= MAX_PICKS) { bad = 1; goto done; }
            Pick *k = &rs->pick[rs->npick];
            k->cat = !strcmp(tok[1], "racer") ? UI_PICK_RACER : !strcmp(tok[1], "course") ? UI_PICK_COURSE : -1;
            if (k->cat < 0) { bad = 1; goto done; }
            snprintf(k->pat, sizeof k->pat, "%s", tok[2]);
            snprintf(k->value, sizeof k->value, "%s", strcmp(tok[3], "-") ? tok[3] : "");
            rs->npick++;
        } else bad = 1;
    done:
        if (bad) { SLOG_W("ui_layout: rules line %d not understood", lineno); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------------------ scene tracking */
/* The value of pick k for the file that matched it. */
static void pick_value(const Pick *k, const char *path, char out[96])
{
    const char *star = strchr(k->value, '*'), *last = strrchr(k->pat, '*');
    size_t tail = last ? strlen(last + 1) : 0, n = strlen(path);
    if (!star || !last) { snprintf(out, 96, "%s", k->value); return; }
    const char *lit = last;                              /* literal text before the pattern's last '*' */
    while (lit > k->pat && lit[-1] != '*') lit--;
    size_t nlit = (size_t)(last - lit);
    const char *from = path;
    for (const char *q = path; nlit && *q; q++) if (!strncasecmp(q, lit, nlit)) from = q + nlit;
    const char *end = path + n - tail, *dot = strrchr(from, '.');
    if (dot && dot < end) end = dot;
    snprintf(out, 96, "%.*s%.*s%s", (int)(star - k->value), k->value, end > from ? (int)(end - from) : 0, from, star + 1);
}

static void on_read(const char *path)
{
    /* Selections: the game loads the highlighted racer's / course's picture on each cursor move. */
    for (int i = 0; i < s_rs.npick; i++) {
        if (!sasr_romfs_match(s_rs.pick[i].pat, path)) continue;
        int c = s_rs.pick[i].cat;
        char value[96];
        pick_value(&s_rs.pick[i], path, value);
        if (s_pick_live[c] != i || strcmp(value, s_pick_text_live[c])) {
            memcpy(s_pick_text_live[c], value, sizeof value);
            s_pick_live[c] = i;
            s_pick_gen_live[c]++;
        }
        return;
    }
    for (int i = 0; i < s_rs.npat; i++) {
        if (!sasr_romfs_match(s_rs.pat[i].pat, path)) continue;
        if (s_rs.pat[i].scene < 0) return;
        if (s_scene_file_live != path) {
            /* A new screen: earlier selections belong to the old one. */
            s_scene_file_live = path;
            for (int c = 0; c < UI_PICK_COUNT; c++) if (s_pick_live[c] >= 0) { s_pick_live[c] = -1; s_pick_gen_live[c]++; }
        }
        if (s_rs.pat[i].scene != s_scene_live) {
            s_scene_live = s_rs.pat[i].scene;
            SLOG_I("ui_layout: scene '%s' (%s)", s_rs.scene[s_rs.pat[i].scene].name, path);
        }
        return;
    }
}

void ui_layout_init(void)
{
    if (!parse(&s_rs, k_default_rules)) SLOG_E("ui_layout: default rules do not parse");
    g_sasr_romfs_on_read = on_read;
}

int ui_layout_load(const char *text)
{
    static RuleSet tmp;
    if (!parse(&tmp, text)) return 0;
    char cur[24] = "";
    int sc = s_scene_live;
    if (sc >= 0) snprintf(cur, sizeof cur, "%s", s_rs.scene[sc].name);
    s_rs = tmp;
    s_scene_live = cur[0] ? find_scene(&s_rs, cur, 0) : -1;
    for (int c = 0; c < UI_PICK_COUNT; c++) { s_pick_live[c] = -1; s_pick_gen_live[c]++; }   /* indices changed */
    ui_layout_latch();
    return 1;
}

void ui_layout_latch(void)
{
    s_scene = s_scene_live;
    s_scene_file = s_scene_file_live;
    for (int c = 0; c < UI_PICK_COUNT; c++) {
        s_pick[c] = s_pick_live[c];
        s_pick_gen[c] = s_pick_gen_live[c];
        memcpy(s_pick_text[c], s_pick_text_live[c], sizeof s_pick_text[c]);
    }
}

static const Scene *cur_scene(void) { int s = s_scene; return s >= 0 && s < s_rs.nscene ? &s_rs.scene[s] : NULL; }
int ui_layout_scene_index(void) { return s_scene; }
int ui_layout_kind(void) { const Scene *S = cur_scene(); return S ? S->layout : UI_LAYOUT_NONE; }
const char *ui_layout_scene(void) { const Scene *S = cur_scene(); return S ? S->name : ""; }

int ui_layout_backdrop(int scr[2], int mode[2], float *x0, float *x1)
{
    const Scene *S = cur_scene();
    if (!S || !S->backdrop) return 0;
    for (int k = 0; k < 2; k++) { scr[k] = S->bd_scr[k]; mode[k] = S->bd_mode[k]; }
    *x0 = S->bd_x0; *x1 = S->bd_x1;
    return 1;
}

int ui_layout_background(const float **pos, const u32 **rgb)
{
    const Scene *S = cur_scene();
    if (!S) return 0;
    *pos = S->stop_pos; *rgb = S->stop_rgb;
    return S->nstops;
}

/* ------------------------------------------------------------------ geometry */
static void set_screen(int scr, float s, float x, float y)
{
    s_base[scr].sx = s_base[scr].sy = s;
    s_base[scr].ox = x; s_base[scr].oy = y;
    s_rect[scr][0] = (int)(x + 0.5f); s_rect[scr][1] = (int)(y + 0.5f);
    s_rect[scr][2] = (int)(256.0f * s + 0.5f); s_rect[scr][3] = (int)(192.0f * s + 0.5f);
}

void ui_layout_begin(int W, int H)
{
    s_W = W; s_H = H; s_ntouch = 0;
    memset(s_rect, 0, sizeof s_rect);
    memset(s_unless_hit, 0, sizeof s_unless_hit);
    memset(s_if_hit, 0, sizeof s_if_hit);
    const Scene *S = cur_scene();
    float fw = (float)W, fh = (float)H;
    if (S && S->layout == UI_LAYOUT_SINGLE) {
        float s = fh / 192.0f;
        if (256.0f * s > fw) s = fw / 256.0f;
        set_screen(0, s, (fw - 256.0f * s) * 0.5f, (fh - 192.0f * s) * 0.5f);
        s_base[1] = s_base[0];
        s_rect[1][2] = s_rect[1][3] = 0;            /* no area of its own */
    } else {
        float pw = S ? S->pair_width : 0.96f, pt = S ? S->pair_top : 0.04f;
        float s = pw * fw * 0.5f / 256.0f;
        if (192.0f * s > fh * 0.72f) s = fh * 0.72f / 192.0f;
        float y = pt * fh;
        set_screen(1, s, fw * 0.25f - 128.0f * s, y);
        set_screen(0, s, fw * 0.75f - 128.0f * s, y);
    }
}

void ui_layout_screen_rect(int screen, int r[4]) { memcpy(r, s_rect[screen & 1], sizeof s_rect[0]); }

static int cond_match(const Rule *r, int scr, const UiPoly *p)
{
    if (r->screen != 2 && r->screen != scr) return 0;
    if (p->w < r->wlo || p->w >= r->whi) return 0;
    float wd = p->x1 - p->x0;
    if (wd <= r->wider || wd >= r->narrower) return 0;
    if ((r->tex > 0 && !p->tex) || (r->tex < 0 && p->tex)) return 0;
    if (r->cover && (p->x0 > 1.0f || p->y0 > 1.0f || p->x1 < 255.0f || p->y1 < 191.0f)) return 0;
    if (r->has_in && (p->x0 < r->x0 - 1.0f || p->y0 < r->y0 - 1.0f || p->x1 > r->x1 + 1.0f || p->y1 > r->y1 + 1.0f)) return 0;
    return 1;
}

static const Rule *match(int scr, const UiPoly *p)
{
    for (int i = 0; i < s_rs.nrule; i++) {
        const Rule *r = &s_rs.rule[i];
        if (r->scene == s_scene && cond_match(r, scr, p)) return r;
    }
    return NULL;
}

static int panel_active(const Panel *P)
{
    const char *f = s_scene_file;
    return s_scene >= 0 && f && sasr_romfs_match(P->pat, f);
}

int ui_layout_panels(UiPanelInfo *out, int max)
{
    int n = 0;
    for (int i = 0; i < s_rs.npanel && n < max; i++) {
        const Panel *P = &s_rs.panel[i];
        if (!panel_active(P) || s_unless_hit[i] || (P->has_if && !s_if_hit[i])) continue;
        int c = P->kind == UI_PANEL_STATS ? UI_PICK_RACER : UI_PICK_COURSE;
        int k = s_pick[c];
        UiPanelInfo *o = &out[n++];
        o->kind = P->kind;
        o->x0 = P->x0 * (float)s_W; o->y0 = P->y0 * (float)s_H;
        o->x1 = P->x1 * (float)s_W; o->y1 = P->y1 * (float)s_H;
        o->value = k >= 0 && k < s_rs.npick ? s_pick_text[c] : "";
        o->gen = s_pick_gen[c];
        o->scale = s_base[0].sx;
    }
    return n;
}

static void add_touch(float x0, float y0, float x1, float y1, const UiXform *xf)
{
    for (int i = 0; i < s_ntouch; i++)
        if (!memcmp(&s_touch[i].xf, xf, sizeof *xf)) {
            if (x0 < s_touch[i].x0) s_touch[i].x0 = x0;
            if (y0 < s_touch[i].y0) s_touch[i].y0 = y0;
            if (x1 > s_touch[i].x1) s_touch[i].x1 = x1;
            if (y1 > s_touch[i].y1) s_touch[i].y1 = y1;
            return;
        }
    if (s_ntouch >= MAX_TOUCH) return;
    s_touch[s_ntouch].x0 = x0; s_touch[s_ntouch].y0 = y0; s_touch[s_ntouch].x1 = x1; s_touch[s_ntouch].y1 = y1;
    s_touch[s_ntouch].xf = *xf;
    s_ntouch++;
}

void ui_layout_screen(int scr, const UiPoly *p, int n, UiXform *xf, u8 *vis)
{
    scr &= 1;
    const Scene *S = cur_scene();
    float fw = (float)s_W, fh = (float)s_H, m = (S ? S->margin : 0.02f) * fh;
    const UiXform *B = &s_base[scr];
    /* Corner groups: polygons that touch (gap <= 6 px) share a group (union-find on indices). */
    static int parent[SASR_UI_MAX_POLYS];
    static float gx0[SASR_UI_MAX_POLYS], gx1[SASR_UI_MAX_POLYS];
    static const Rule *rule_of[SASR_UI_MAX_POLYS];
    if (n > SASR_UI_MAX_POLYS) n = SASR_UI_MAX_POLYS;
    for (int i = 0; i < n; i++) { rule_of[i] = match(scr, &p[i]); parent[i] = i; }
    /* Native panels: shown while the game offers the thing ('if'), stepping aside while it shows
     * its own version ('unless'). */
    for (int k = 0; k < s_rs.npanel; k++) {
        const Panel *P = &s_rs.panel[k];
        if ((!P->has_unless && !P->has_if) || !panel_active(P)) continue;
        for (int i = 0; i < n && P->has_unless && !s_unless_hit[k]; i++) s_unless_hit[k] = (u8)cond_match(&P->unless, scr, &p[i]);
        for (int i = 0; i < n && P->has_if && !s_if_hit[k]; i++) s_if_hit[k] = (u8)cond_match(&P->ifc, scr, &p[i]);
    }
    for (int i = 0; i < n; i++) {
        if (!rule_of[i] || rule_of[i]->action != A_CORNER) continue;
        for (int j = 0; j < i; j++) {
            if (rule_of[j] != rule_of[i]) continue;
            if (p[i].x0 > p[j].x1 + 6.0f || p[j].x0 > p[i].x1 + 6.0f || p[i].y0 > p[j].y1 + 6.0f || p[j].y0 > p[i].y1 + 6.0f) continue;
            int a = i, b = j;
            while (parent[a] != a) a = parent[a];
            while (parent[b] != b) b = parent[b];
            if (a != b) parent[a] = b;
        }
    }
    for (int i = 0; i < n; i++) { gx0[i] = 1e9f; gx1[i] = -1e9f; }
    for (int i = 0; i < n; i++) {
        if (!rule_of[i] || rule_of[i]->action != A_CORNER) continue;
        int r = i;
        while (parent[r] != r) r = parent[r];
        parent[i] = r;
        if (p[i].x0 < gx0[r]) gx0[r] = p[i].x0;
        if (p[i].x1 > gx1[r]) gx1[r] = p[i].x1;
    }
    for (int i = 0; i < n; i++) {
        const Rule *r = rule_of[i];
        int action = r ? r->action : A_KEEP;
        vis[i] = 1;
        switch (action) {
        case A_HIDE: vis[i] = 0; break;
        case A_BACKDROP: vis[i] = 2; xf[i] = *B; break;
        case A_BAR: {
            float cs = r->a0 * B->sx, wd = p[i].x1 - p[i].x0;
            xf[i].sy = cs;
            xf[i].oy = fh - m - 192.0f * cs;
            xf[i].sx = wd > 0.0f ? (fw - 2.0f * m) / wd : cs;
            xf[i].ox = m - p[i].x0 * xf[i].sx;
            break;
        }
        case A_STRETCH:
            xf[i] = *B;
            xf[i].sx = fw / 256.0f; xf[i].ox = 0.0f;
            break;
        case A_FILL:
            xf[i].sx = fw / 256.0f; xf[i].ox = 0.0f;
            xf[i].sy = fh / 192.0f; xf[i].oy = 0.0f;
            break;
        case A_MOVE:
            xf[i] = s_base[r->a0 > 0.5f ? 1 : 0];
            xf[i].ox += r->a1 * xf[i].sx; xf[i].oy += r->a2 * xf[i].sy;
            break;
        case A_CORNER: {
            float cs = r->a0 * B->sx, c = (gx0[parent[i]] + gx1[parent[i]]) * 0.5f;
            xf[i].sx = xf[i].sy = cs;
            xf[i].oy = fh - m - 192.0f * cs;
            if (c < 256.0f / 3.0f) xf[i].ox = m;
            else if (c > 512.0f / 3.0f) xf[i].ox = fw - m - 256.0f * cs;
            else xf[i].ox = fw * 0.5f - 128.0f * cs;
            break;
        }
        default:
            xf[i] = *B;
            if (s_rect[scr][2] == 0) vis[i] = 0;        /* the screen has no area of its own */
            break;
        }
        if (scr == 1 && vis[i] == 1 && action != A_KEEP && action != A_BAR) add_touch(p[i].x0, p[i].y0, p[i].x1, p[i].y1, &xf[i]);
    }
}

int ui_layout_touch(float px, float py, int *tx, int *ty)
{
    for (int i = 0; i < s_ntouch; i++) {
        const UiXform *X = &s_touch[i].xf;
        float x = (px - X->ox) / X->sx, y = (py - X->oy) / X->sy;
        if (x >= s_touch[i].x0 - 2.0f && x <= s_touch[i].x1 + 2.0f && y >= s_touch[i].y0 - 2.0f && y <= s_touch[i].y1 + 2.0f) {
            *tx = (int)x; *ty = (int)y;
            goto clamp;
        }
    }
    if (s_rect[1][2] > 0) {
        *tx = (int)((px - (float)s_rect[1][0]) * 256.0f / (float)s_rect[1][2]);
        *ty = (int)((py - (float)s_rect[1][1]) * 192.0f / (float)s_rect[1][3]);
        if (*tx < 0 || *ty < 0 || *tx >= 256 || *ty >= 192) return 0;
        return 1;
    }
    /* No bottom-screen area (single layout): the whole output stands for the touch screen. */
    *tx = (int)(px * 256.0f / (float)(s_W > 0 ? s_W : 1));
    *ty = (int)(py * 192.0f / (float)(s_H > 0 ? s_H : 1));
clamp:
    if (*tx < 0) *tx = 0;
    if (*tx > 255) *tx = 255;
    if (*ty < 0) *ty = 0;
    if (*ty > 191) *ty = 191;
    return 1;
}
