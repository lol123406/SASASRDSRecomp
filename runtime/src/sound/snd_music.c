/* Replacement music: the official Android release's MP3 themes in place of the DS sequenced music
 * (sasr/hq.h, class SASR_HQ_AUDIO).
 *
 * The DS side is left alone: the sequencer still plays every sequence (player and track state,
 * tick counters and channel allocation stay exactly as on the DS, so the game cannot tell), only
 * the hardware channels owned by a replaced player's tracks are left out of the mix (snd_hw.c
 * mute mask, kept by snd_driver.c). The MP3 follows that player: start, pause, stop, its volume
 * and fader (= NNS fades). Because both run all the time, the switch can flip mid-song.
 *
 * Which sequence started: a sequence is known by its data, matched against the SSEQ files of the
 * ROM's /Audio/ssr.sdat (names from its SYMB block). No game code is hooked, and a mod folder's
 * replacement SDAT is matched the same way.
 *
 * Which MP3: a table from sequence name to res/raw/<file>.mp3 in the APK, "{theme}" standing for
 * the course theme (from the last /Tracks/<dir>/ file the game read: bh cp ff hd js sa sm sh).
 * The default table is below; /Audio/hq_music.txt in the ROM image (= <mods>/Audio/hq_music.txt)
 * changes it, lines "SEQ_name = file [loop|once]" or "SEQ_name = ds", and "level = 1.3".
 * Unmapped sequences (sound effect sequences, SEQ_lose, the podium, credits, ...) stay DS.
 *
 * Streaming: the member is read in place from the APK (stored, 16 KB window), decoded frame by
 * frame with minimp3 on the game thread when the mixer needs samples (~1 frame of MP3 per 26 ms of
 * audio), gapless (LAME encoder delay/padding), resampled to the output clock with a cubic
 * (Hermite) interpolator. The resampling step follows the mixer's output clock, which runs on
 * emulated time, so the music keeps the same pace as the DS channels including rate control. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "snd_internal.h"
#include "sasr/apk.h"
#include "sasr/hq.h"
#include "sasr/romfs.h"
#include "minimp3.h"

#define BUS_HZ 33513982.0
#define MAX_SEQ 128
#define MAX_STREAMS 3
#define IN_BUF 16384
#define PLAYERS 16

/* ------------------------------------------------------------------ sequence table */
typedef struct {
    char name[40];
    int index;                  /* sequence number in the archive */
    const u8 *data;             /* SSEQ data (after the header) in the ROM image */
    u32 len;
    char file[40];              /* mapped APK file stem ("music_{theme}_intro"), "" = DS */
    u8 loop;
} SeqInfo;

static SeqInfo s_seq[MAX_SEQ];
static int s_nseq, s_built;
static float s_level = 1.3f;    /* MP3 level against the DS mix (host WAV RMS match, menu music) */

static const struct { const char *seq, *file; u8 loop; } k_default_map[] = {
    { "SEQ_menu", "music_main_menu", 1 },
    { "SEQ_missionmode", "music_mission_menu", 1 },
    { "SEQ_networkmode", "music_network_menu", 1 },
    { "SEQ_raceintro", "music_{theme}_intro", 0 },
    { "SEQ_samba_raceintro", "music_sa_intro", 0 },
    { "SEQ_jsr_raceintro", "music_js_intro", 0 },
    { "SEQ_win", "music_{theme}_ending", 0 },
    { "SEQ_billy_volcanicorchestra", "music_bh_main_a", 1 },
    { "SEQ_billy_jackinthebox", "music_bh_main_a", 1 },
    { "SEQ_billy_xylophone", "music_bh_main_a", 1 },
    { "SEQ_casinopark_stage5", "music_cp_main_a", 1 },
    { "SEQ_casinopark_supersonic_racing", "music_cp_main_a", 1 },
    { "SEQ_casinopark_be_cool", "music_cp_main_a", 1 },
    { "SEQ_seasidehill", "music_sh_main_a", 1 },
    { "SEQ_seasidehill_sunshine", "music_sh_main_a", 1 },
    { "SEQ_seasidehill_windyriply", "music_sh_main_a", 1 },
    { "SEQ_hotd_themofmagician", "music_hd_main_a", 1 },
    { "SEQ_hotd_hopewithout", "music_hd_main_a", 1 },
    { "SEQ_hotd_restoration", "music_hd_main_a", 1 },
    { "SEQ_smb_monkey_race1", "music_sm_main_a", 1 },
    { "SEQ_smb_ultra_heaven", "music_sm_main_a", 1 },
    { "SEQ_smb_monkey_island", "music_sm_main_a", 1 },
    { "SEQ_ff_finalfortress", "music_ff_main_a", 1 },
    { "SEQ_ff_cuth", "music_ff_main_a", 1 },
    { "SEQ_ff_eggman", "music_ff_main_a", 1 },
    { "SEQ_samba_carnival", "music_sa_main_alt", 1 },
    { "SEQ_jsr_funkydealer", "music_js_main_a", 1 },
    { "SEQ_jsr_concept_of_love", "music_js_main_a", 1 },
    { "SEQ_jsr_butterfly", "music_js_main_a", 1 },
};

static u32 rd_le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u32 rd_le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }

static SeqInfo *seq_by_name(const char *n)
{
    for (int i = 0; i < s_nseq; i++) if (!strcmp(s_seq[i].name, n)) return &s_seq[i];
    return NULL;
}

static void set_map(SeqInfo *q, const char *file, int loop)
{
    snprintf(q->file, sizeof q->file, "%s", file);
    q->loop = (u8)loop;
}

/* /Audio/hq_music.txt: "SEQ_x = file [loop|once]", "SEQ_x = ds", "level = 1.3", '#' comments. */
static void parse_map_file(void)
{
    u32 size;
    const u8 *t = sasr_romfs_file("/Audio/hq_music.txt", &size);
    if (!t) return;
    int n = 0;
    for (u32 i = 0; i < size; ) {
        char line[160];
        u32 k = 0;
        while (i < size && t[i] != '\n') { if (k < sizeof line - 1) line[k++] = (char)t[i]; i++; }
        i++;
        line[k] = 0;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char key[64], val[64], opt[16] = "";
        if (sscanf(line, " %63[^= \t] = %63s %15s", key, val, opt) < 2) continue;
        if (!strcmp(key, "level")) { s_level = (float)atof(val); n++; continue; }
        SeqInfo *q = seq_by_name(key);
        if (!q) { SLOG_W("music: hq_music.txt: no sequence %s", key); continue; }
        if (!strcmp(val, "ds")) q->file[0] = 0;
        else set_map(q, val, strcmp(opt, "once") != 0);
        n++;
    }
    SLOG_I("music: /Audio/hq_music.txt: %d entries", n);
}

/* SDAT: header offsets SYMB 0x10, INFO 0x18, FAT 0x20. SYMB/INFO record 0 = sequences; INFO SEQ
 * entry u16 file id; FAT entries {u32 off, u32 size, 8 reserved} after 'FAT ' size count; SSEQ
 * data offset at file +0x18. */
static void build_table(void)
{
    s_built = 1;
    u32 size;
    const u8 *d = sasr_romfs_file("/Audio/ssr.sdat", &size);
    if (!d || size < 0x40 || memcmp(d, "SDAT", 4)) { SLOG_W("music: no /Audio/ssr.sdat"); return; }
    u32 symb = rd_le32(d + 0x10), info = rd_le32(d + 0x18), fat = rd_le32(d + 0x20);
    if (!symb || info + 12 > size || fat + 12 > size) return;
    u32 srec = symb + rd_le32(d + symb + 8), irec = info + rd_le32(d + info + 8);
    u32 nfat = rd_le32(d + fat + 8);
    u32 n = rd_le32(d + irec);
    for (u32 i = 0; i < n && s_nseq < MAX_SEQ; i++) {
        u32 io = rd_le32(d + irec + 4 + i * 4);
        if (!io || info + io + 2 > size) continue;
        u32 fid = rd_le16(d + info + io);
        if (fid >= nfat) continue;
        u32 foff = rd_le32(d + fat + 12 + fid * 16), fsz = rd_le32(d + fat + 16 + fid * 16);
        if (foff + 0x1C > size || foff + fsz > size || memcmp(d + foff, "SSEQ", 4)) continue;
        u32 doff = rd_le32(d + foff + 0x18);
        if (doff >= fsz) continue;
        SeqInfo *q = &s_seq[s_nseq++];
        memset(q, 0, sizeof *q);
        u32 so = i < rd_le32(d + srec) ? rd_le32(d + srec + 4 + i * 4) : 0;
        if (so && symb + so < size) snprintf(q->name, sizeof q->name, "%s", (const char *)d + symb + so);
        else snprintf(q->name, sizeof q->name, "SEQ#%u", i);
        q->index = (int)i;
        q->data = d + foff + doff;
        q->len = fsz - doff;
    }
    for (size_t i = 0; i < sizeof k_default_map / sizeof k_default_map[0]; i++) {
        SeqInfo *q = seq_by_name(k_default_map[i].seq);
        if (q) set_map(q, k_default_map[i].file, k_default_map[i].loop);
    }
    parse_map_file();
    SLOG_I("music: %d sequences in /Audio/ssr.sdat", s_nseq);
}

int sasr_sound_find_seq(const char *name)
{
    if (!s_built) build_table();
    SeqInfo *q = seq_by_name(name);
    return q ? q->index : -1;
}

static int s_own_seq = -1;

void sasr_sound_own_channels(int seq, float level)
{
    s_own_seq = seq;
    snd_hw_set_own_level(level);
}

static int identify(u32 seq, u32 off)
{
    const u8 *ram = off ? NULL : sasr_ram_ptr(seq);
    if (!ram || !sasr_is_ram(seq)) return -1;
    u32 room = (seq >> 24) == 0x02 ? 0x02000000u + SASR_MAIN_RAM_SIZE - seq : SASR_XRAM_BASE + g_xram_size - seq;
    for (int i = 0; i < s_nseq; i++) {
        u32 k = s_seq[i].len < 256 ? s_seq[i].len : 256;
        if (k <= room && !memcmp(ram, s_seq[i].data, k)) return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ course theme */
static char s_theme[4];

static int prefix_ieq(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++) {
        int a = (unsigned char)*s, b = (unsigned char)*prefix;
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}

static void on_read(const char *path)
{
    static const struct { const char *prefix, *theme; } k[] = {
        { "BH", "bh" }, { "CP", "cp" }, { "FF", "ff" }, { "HOTD", "hd" }, { "JSRF", "js" },
        { "SDA", "sa" }, { "SMB", "sm" }, { "Monkey", "sm" }, { "SeasideHill", "sh" }, { "SSH", "sh" },
    };
    if (strncmp(path, "/Tracks/", 8)) return;
    const char *dir = path + 8;
    const char *slash = strchr(dir, '/');
    if (!slash || !strncmp(dir, "Common/", 7)) return;
    const char *t = "";
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        if ((size_t)(slash - dir) >= strlen(k[i].prefix) && prefix_ieq(dir, k[i].prefix)) { t = k[i].theme; break; }
    }
    snprintf(s_theme, sizeof s_theme, "%s", t);
}

/* ------------------------------------------------------------------ streams */
typedef struct {
    u8 on, loop, paused, fading, ended;
    s8 player;                  /* owning SND player, -1 = detached (plays out alone) */
    u64 base;                   /* member data offset in the APK */
    u32 size, pos, data_off;    /* member size, bytes read, first audio frame offset */
    mp3dec_t dec;
    u8 in[IN_BUF];
    u32 in_len, in_pos;
    s16 pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int pcm_n, pcm_i, ch;
    s64 idx, start, end;        /* decoded sample index; valid range [start, end), end < 0 = to EOF */
    u32 hz;
    int rewinds;                /* rewinds without a sample: a file with no audio ends */
    s32 hist[4][2];             /* x[-1], x[0], x[1], x[2]; output lies between x[0] and x[1] */
    u64 frac, step;
    u32 step_gen;
    float gain, target, fade;
    s16 db;
    char name[40];
} Stream;

static Stream *s_st[MAX_STREAMS];
static int s_pl_seq[PLAYERS];          /* identified sequence per player, -1 = none */
static u8 s_pl_active[PLAYERS];
static double s_cyc_per_out = BUS_HZ / 48000.0;
static u32 s_step_gen = 1;
static int s_hq_was;
int g_snd_music_streams;                /* streams playing (snd_hw skips the music mix at 0) */

static void count_streams(void)
{
    int n = 0;
    for (int i = 0; i < MAX_STREAMS; i++) n += s_st[i] && s_st[i]->on;
    g_snd_music_streams = n;
}

static void refill(Stream *s)
{
    u32 rem = s->in_len - s->in_pos;
    if (s->in_pos) memmove(s->in, s->in + s->in_pos, rem);
    s->in_pos = 0;
    s->in_len = rem;
    u32 want = IN_BUF - rem, left = s->size - s->pos;
    if (want > left) want = left;
    if (want) {
        size_t got = sasr_apk_read(s->base + s->pos, s->in + rem, want);
        s->pos += (u32)got;
        s->in_len += (u32)got;
        if (got != want) s->pos = s->size;     /* read error: end of data */
    }
}

static void rewind_stream(Stream *s)
{
    mp3dec_init(&s->dec);
    s->pos = s->data_off;
    s->in_len = s->in_pos = 0;
    s->pcm_n = s->pcm_i = 0;
    s->idx = 0;
    refill(s);
}

/* Xing/Info + LAME tag in the first frame: frame count and encoder delay/padding (gapless). */
static void parse_first_frame(Stream *s)
{
    mp3dec_frame_info_t fi;
    mp3dec_decode_frame(&s->dec, s->in, (int)s->in_len, NULL, &fi);
    s->start = 0;
    s->end = -1;
    s->data_off = 0;
    if (!fi.frame_bytes) return;
    const u8 *f = s->in + fi.frame_offset;
    u32 fb = (u32)fi.frame_bytes;
    for (u32 i = 4; i + 8 <= fb && i < 64; i++) {
        if (memcmp(f + i, "Xing", 4) && memcmp(f + i, "Info", 4)) continue;
        u32 flags = (u32)f[i + 7], p = i + 8, frames = 0;
        if (flags & 1) { frames = (u32)f[p] << 24 | (u32)f[p + 1] << 16 | (u32)f[p + 2] << 8 | f[p + 3]; p += 4; }
        if (flags & 2) p += 4;
        if (flags & 4) p += 100;
        if (flags & 8) p += 4;
        s->data_off = (u32)fi.frame_offset + fb;   /* the tag frame carries no audio */
        if (frames && p + 24 <= fb) {
            u32 delay = ((u32)f[p + 21] << 4) | (f[p + 22] >> 4);
            u32 pad = ((u32)(f[p + 22] & 15u) << 8) | f[p + 23];
            u32 spf = fi.layer == 3 && fi.hz < 32000 ? 576u : 1152u;
            s->start = delay + 529;
            s->end = s->start + (s64)frames * spf - delay - pad;
        }
        break;
    }
}

static Stream *stream_open(const char *stem, int loop, int player)
{
    char member[96];
    snprintf(member, sizeof member, "res/raw/%s.mp3", stem);
    u64 off;
    u32 size;
    if (!sasr_apk_find(member, &off, &size)) { SLOG_W("music: %s not in the APK: DS music", member); return NULL; }
    int slot = -1;
    for (int i = 0; i < MAX_STREAMS; i++) if (!s_st[i] || !s_st[i]->on) { slot = i; break; }
    if (slot < 0) {                         /* all busy (fading): take the quietest fade */
        slot = 0;
        for (int i = 1; i < MAX_STREAMS; i++) if (s_st[i]->fade < s_st[slot]->fade) slot = i;
    }
    if (!s_st[slot] && !(s_st[slot] = malloc(sizeof(Stream)))) return NULL;
    Stream *s = s_st[slot];
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", stem);
    s->base = off;
    s->size = size;
    s->loop = (u8)loop;
    s->player = (s8)player;
    mp3dec_init(&s->dec);
    refill(s);
    parse_first_frame(s);
    rewind_stream(s);
    s->hz = 44100;
    s->fade = 1.0f;
    s->db = -32768;
    s->paused = 1;                          /* until the driver reports the player playing */
    s->on = 1;
    count_streams();
    SLOG_I("music: %s (%s, %u bytes) for player %d", stem, loop ? "loop" : "once", size, player);
    return s;
}

static void stream_fade_out(Stream *s) { if (s && s->on) { s->fading = 1; s->player = -1; } }

static Stream *stream_of(int player)
{
    for (int i = 0; i < MAX_STREAMS; i++)
        if (s_st[i] && s_st[i]->on && !s_st[i]->fading && s_st[i]->player == player) return s_st[i];
    return NULL;
}

/* Next decoded frame into pcm. 0 at the end of the data. */
static int next_frame(Stream *s)
{
    for (;;) {
        if (s->in_len - s->in_pos < 4096 && s->pos < s->size) refill(s);
        if (s->in_pos >= s->in_len) return 0;
        mp3dec_frame_info_t fi;
        int n = mp3dec_decode_frame(&s->dec, s->in + s->in_pos, (int)(s->in_len - s->in_pos), s->pcm, &fi);
        if (!fi.frame_bytes) {              /* no frame in what is buffered */
            if (s->pos >= s->size || s->in_len - s->in_pos >= IN_BUF / 2) return 0;
            refill(s);
            continue;
        }
        s->in_pos += (u32)fi.frame_bytes;
        if (n > 0) {
            s->pcm_n = n;
            s->pcm_i = 0;
            s->ch = fi.channels;
            if ((u32)fi.hz != s->hz) { s->hz = (u32)fi.hz; s->step_gen = 0; }
            return 1;
        }
    }
}

static void at_end(Stream *s)
{
    if (s->loop && s->rewinds < 2) {
        SLOG_D("music: %s loops after %lld samples", s->name, (long long)(s->idx - s->start));
        s->rewinds++;
        rewind_stream(s);
    }
    else s->ended = 1;
}

static void pull(Stream *s, s32 out[2])
{
    while (!s->ended) {
        if (s->pcm_i >= s->pcm_n && !next_frame(s)) { at_end(s); continue; }
        s64 idx = s->idx++;
        const s16 *p = s->pcm + s->pcm_i++ * s->ch;
        if (idx < s->start) continue;
        if (s->end >= 0 && idx >= s->end) { at_end(s); continue; }
        s->rewinds = 0;
        out[0] = p[0];
        out[1] = s->ch > 1 ? p[1] : p[0];
        return;
    }
    out[0] = out[1] = 0;
}

/* ------------------------------------------------------------------ interface (snd_internal.h) */
void snd_music_reset(void)
{
    for (int i = 0; i < MAX_STREAMS; i++) if (s_st[i]) s_st[i]->on = 0;
    for (int i = 0; i < PLAYERS; i++) { s_pl_seq[i] = -1; s_pl_active[i] = 0; }
    g_snd_music_streams = 0;
    s_hq_was = 0;
    sasr_romfs_add_listener(on_read);
}

void snd_music_set_out_step(u64 out_step_32_32)
{
    s_cyc_per_out = (double)out_step_32_32 / 4294967296.0;
    if (++s_step_gen == 0) s_step_gen = 1;
}

/* The APK file for sequence i now ("" = none: unmapped, or {theme} unknown). */
static const char *resolve(int i, char *buf, size_t n)
{
    const char *f = s_seq[i].file, *t = strstr(f, "{theme}");
    if (!f[0]) return "";
    if (!t) return f;
    if (!s_theme[0]) return "";
    snprintf(buf, n, "%.*s%s%s", (int)(t - f), f, s_theme, t + 7);
    return buf;
}

static void start_for(int player)
{
    int i = s_pl_seq[player];
    if (i < 0) return;
    char buf[48];
    const char *stem = resolve(i, buf, sizeof buf);
    if (stem[0]) stream_open(stem, s_seq[i].loop, player);
}

void snd_music_prepare(int player, u32 seq, u32 off)
{
    if ((unsigned)player >= PLAYERS) return;
    if (!s_built) build_table();
    stream_fade_out(stream_of(player));
    int i = identify(seq, off);
    s_pl_seq[player] = i;
    s_pl_active[player] = 1;
    if (i < 0) { SLOG_D("music: player %d starts an unknown sequence (%08X + %X)", player, seq, off); return; }
    SLOG_D("music: player %d starts %s", player, s_seq[i].name);
    if (!s_seq[i].file[0]) return;
    /* A new piece of music: a once-only MP3 still playing out after its sequence ended stops. */
    for (int k = 0; k < MAX_STREAMS; k++) if (s_st[k] && s_st[k]->on && s_st[k]->player < 0) stream_fade_out(s_st[k]);
    if (sasr_hq_active(SASR_HQ_AUDIO)) start_for(player);
}

void snd_music_stop(int player, int natural)
{
    if ((unsigned)player >= PLAYERS) return;
    SLOG_D("music: player %d %s", player, natural ? "ended" : "stopped");
    s_pl_seq[player] = -1;
    s_pl_active[player] = 0;
    Stream *s = stream_of(player);
    if (!s) return;
    if (natural && !s->loop) s->player = -1;    /* plays out to its own end */
    else stream_fade_out(s);
}

void snd_music_player(int player, int active, int paused, int db)
{
    if ((unsigned)player >= PLAYERS) return;
    s_pl_active[player] = (u8)active;
    Stream *s = stream_of(player);
    if (!s) return;
    if (s->paused != (u8)paused) SLOG_D("music: %s %s", s->name, paused ? "held" : "playing");
    s->paused = (u8)paused;
    if (db != s->db) {
        if (db / 30 != s->db / 30) SLOG_D("music: %s level %d.%d dB", s->name, db / 10, (db < 0 ? -db : db) % 10);
        s->db = (s16)db;
        s->target = db <= -723 ? 0.0f : s_level * powf(10.0f, (float)db / 200.0f);
        if (s->gain == 0.0f && s->idx == 0) s->gain = s->target;   /* first value: no ramp from silence */
    }
}

int snd_music_own_channels(int player)
{
    return (unsigned)player < PLAYERS && s_own_seq >= 0 && s_pl_seq[player] >= 0 && s_seq[s_pl_seq[player]].index == s_own_seq;
}

int snd_music_replaces(int player) { return (unsigned)player < PLAYERS && stream_of(player) != NULL; }

/* Once per driver interval: follow the setting (mid-song in both directions). */
void snd_music_update(void)
{
    int on = sasr_hq_active(SASR_HQ_AUDIO);
    if (on == s_hq_was) return;
    s_hq_was = on;
    if (!on) {
        for (int i = 0; i < MAX_STREAMS; i++) stream_fade_out(s_st[i]);
        SLOG_I("music: APK music off");
    } else {
        if (!s_built) build_table();
        for (int p = 0; p < PLAYERS; p++) if (s_pl_active[p] && !stream_of(p)) start_for(p);
        SLOG_I("music: APK music on");
    }
}

static inline float hermite(float xm1, float x0, float x1, float x2, float t)
{
    float c = (x1 - xm1) * 0.5f;
    float v = x0 - x1;
    float w = c + v;
    float a = w + v + (x2 - x0) * 0.5f;
    float b = w + a;
    return ((a * t - b) * t + c) * t + x0;
}

/* One output frame: adds every playing stream into *L, *R (s16 scale, before master volume). */
void snd_music_mix(s32 *L, s32 *R)
{
    for (int k = 0; k < MAX_STREAMS; k++) {
        Stream *s = s_st[k];
        if (!s || !s->on) continue;
        if (s->paused && !s->fading) continue;
        if (s->step_gen != s_step_gen) {
            s->step = (u64)((double)s->hz * s_cyc_per_out / BUS_HZ * 4294967296.0);
            s->step_gen = s_step_gen;
        }
        while (s->frac >= 0x100000000ull) {
            s->frac -= 0x100000000ull;
            memmove(s->hist[0], s->hist[1], sizeof s->hist[0] * 3);
            pull(s, s->hist[3]);
        }
        float t = (float)(s->frac >> 8) * (1.0f / 16777216.0f);
        s->gain += (s->target - s->gain) * 0.004f;          /* ~5 ms smoothing */
        if (s->fading) {
            s->fade -= 1.0f / 1440.0f;                      /* ~30 ms at 48 kHz */
            if (s->fade <= 0.0f) { s->on = 0; count_streams(); continue; }
        }
        float g = s->gain * s->fade;
        *L += (s32)(hermite((float)s->hist[0][0], (float)s->hist[1][0], (float)s->hist[2][0], (float)s->hist[3][0], t) * g);
        *R += (s32)(hermite((float)s->hist[0][1], (float)s->hist[1][1], (float)s->hist[2][1], (float)s->hist[3][1], t) * g);
        s->frac += s->step;
        /* A once-only file played out: done when detached; while its sequence still plays it stays
         * (silent) so that sequence's channels stay muted. */
        if (s->ended && s->player < 0 && !s->hist[1][0] && !s->hist[1][1] && !s->hist[3][0] && !s->hist[3][1]) {
            s->on = 0;
            count_streams();
        }
    }
}
