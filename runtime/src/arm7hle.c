/* ARM7 side, high-level: answers the NitroSDK PXI protocol the ARM9 code speaks.
 * FIFO words: bits 0-4 tag, bit 5 error, bits 6-31 data. Services are added as the game needs them;
 * everything unknown is logged once so bring-up shows what to implement next. */
#include <string.h>
#include <time.h>
#include "sasr/runtime.h"

void sasr_trace_dump(int n);
static void fw_build(void);

static u32 s_sync_out;
/* PXI FIFO init handshake (ARM9 side at 0x020D87B0): the ARM9 echoes our 4-bit IPCSYNC value and
 * finishes once it has seen it change more than 4 times and reach 0. Step 0 -> 15 -> ... -> 0 once. */
static u32 s_sync_in;
static int s_handshake;  /* 0 not started, 1 counting, 2 done */

static const char *tag_name(u32 tag)
{
    static const char *n[32] = { "EX", "USER0", "USER1", "SYSTEM", "NVRAM", "RTC", "TOUCHPANEL", "SOUND",
                                 "PM", "MIC", "WM", "FS", "OS", "CTRDG", "CARD", "WVR", "CTRDG_Ex", "CTRDG_PHI",
                                 "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31" };
    return n[tag & 31];
}

void sasr_arm7_reset(void)
{
    s_sync_out = 0;
    s_sync_in = 0;
    s_handshake = 0;
    sasr_ipc_set_sync_in(0);
    /* PXI "callback ready" bitmasks (OSSharedArea +0x388 + 4*proc); PXI_IsCallbackReady at 0x020D88A4.
     * Claim every service tag on the ARM7 side: unimplemented requests then show up in the log. */
    wr32(0x027FFF8Cu, 0xFFFFFFFEu);
    fw_build();
}

void sasr_arm7_ipcsync(u32 arm9_out, int irq)
{
    if (arm9_out != s_sync_out || irq)
        SLOG_D("ARM9 IPCSYNC out=%u%s", arm9_out, irq ? " (irq)" : "");
    s_sync_out = arm9_out;
    if (s_handshake < 2 && arm9_out == s_sync_in) {
        s_sync_in = (s_sync_in - 1u) & 15u;
        if (s_handshake == 0) s_handshake = 1;
        else if (s_sync_in == 0) { s_handshake = 2; SLOG_I("ARM7 HLE: PXI sync handshake done"); }
        sasr_ipc_set_sync_in(s_sync_in);
    }
}

enum { TAG_RTC = 5 };

static void reply(u32 tag, u32 data) { sasr_ipc_fifo_push_to_arm9((tag & 31u) | (data << 6)); }

/* ------------------------------------------------------------------ RTC (NitroSDK rtc, ARM9 side at 0x020D89E4+)
 * Request: data bits 8-14 = command. Reply: (command << 8) | result (0 = success).
 * Raw registers go to OSSystemWork.real_time_clock (0x027FFDE8): +0 date (BCD year, month, day,
 * weekday in bits 24-26), +4 time (BCD hour bits 0-5 (+bit 6 PM), minute 8-14, second 16-22). */
static u32 bcd(u32 v) { return ((v / 10u) << 4) | (v % 10u); }

static void rtc_fill(int date, int time_)
{
    time_t now = g_sasr_rtc_fixed ? (time_t)g_sasr_rtc_fixed : time(NULL);
    struct tm *t = g_sasr_rtc_fixed ? gmtime(&now) : localtime(&now);
    if (date)
        wr32(0x027FFDE8u, bcd((u32)(t->tm_year % 100)) | (bcd((u32)t->tm_mon + 1u) << 8) |
                          (bcd((u32)t->tm_mday) << 16) | ((u32)t->tm_wday << 24));
    if (time_)
        wr32(0x027FFDECu, bcd((u32)t->tm_hour) | ((t->tm_hour >= 12 ? 1u : 0u) << 6) |
                          (bcd((u32)t->tm_min) << 8) | (bcd((u32)t->tm_sec) << 16));
}

static void rtc_request(u32 data)
{
    u32 cmd = (data >> 8) & 0x7Fu;
    switch (cmd) {
    case 0x12: rtc_fill(1, 1); break;              /* read date + time */
    case 0x13: rtc_fill(1, 0); break;              /* read date */
    case 0x14: rtc_fill(0, 1); break;              /* read time */
    case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A: case 0x1B:
        wr32(0x027FFDE8u, 0); wr32(0x027FFDECu, 0); break;   /* pulse/alarm/status/adjust/free: zero */
    default:
        if (cmd < 0x10 || cmd > 0x2F) sasr_log_once(0xF1F05000u | cmd, "RTC command %02X unknown", cmd);
        break;                                     /* reset, hour format, writes: accept */
    }
    reply(TAG_RTC, cmd << 8);
}

/* ------------------------------------------------------------------ CARD backup (NitroSDK card, tag 11)
 * ARM9 side: CARDi_Request at 0x020C9944, FIFO callback 0x020C991C (any tag-11 word with the error
 * bit = "request done": clears CARD_STAT_REQ and wakes the waiting thread). Request word = request
 * type; CARD_REQ_INIT (0) is followed by a second word holding the shared command buffer address.
 * CARDiCommandArg: +0 result, +4 backup type, +8 id, +0C src, +10 dest, +14 len,
 * +18 spec.total_size, +1C spec.page_size (this game: type 0x1001 = 64 KB EEPROM, 128 B pages). */
u8 g_sasr_save[SASR_SAVE_MAX];
u32 g_sasr_save_size;
volatile int g_sasr_save_dirty;
static u32 s_card_cmd;              /* guest address of CARDiCommandArg */
static int s_card_want_addr;

enum { CARD_OK = 0, CARD_FAILURE = 1, CARD_INVALID_PARAM = 2 };

static u32 card_do(u32 req)
{
    u32 cmd = s_card_cmd;
    u32 src = rd32(cmd + 0x0Cu), dst = rd32(cmd + 0x10u), len = rd32(cmd + 0x14u);
    switch (req) {
    case 1: case 3: case 13: case 14: return CARD_OK;          /* ACK, READ_ID, status */
    case 2:                                                     /* IDENTIFY */
        g_sasr_save_size = rd32(cmd + 0x18u);
        if (g_sasr_save_size > SASR_SAVE_MAX) g_sasr_save_size = SASR_SAVE_MAX;
        SLOG_I("ARM7 HLE: backup type %08X, %u bytes", rd32(cmd + 4u), g_sasr_save_size);
        return CARD_OK;
    case 6:                                                     /* READ_BACKUP: save[src] -> guest dst */
        if ((u64)src + len > SASR_SAVE_MAX) return CARD_INVALID_PARAM;
        for (u32 i = 0; i < len; i++) wr8(dst + i, g_sasr_save[src + i]);
        return CARD_OK;
    case 7: case 8:                                             /* WRITE / PROGRAM: guest src -> save[dst] */
        if ((u64)dst + len > SASR_SAVE_MAX) return CARD_INVALID_PARAM;
        for (u32 i = 0; i < len; i++) g_sasr_save[dst + i] = (u8)rd8(src + i);
        g_sasr_save_dirty = 1;
        return CARD_OK;
    case 9:                                                     /* VERIFY */
        if ((u64)dst + len > SASR_SAVE_MAX) return CARD_INVALID_PARAM;
        for (u32 i = 0; i < len; i++) if (g_sasr_save[dst + i] != (u8)rd8(src + i)) return CARD_FAILURE;
        return CARD_OK;
    case 10: case 11: case 12: case 15: {                       /* ERASE page / sector / chip / subsector */
        u32 off = req == 12 ? 0 : dst, n = req == 12 ? g_sasr_save_size : len;
        if ((u64)off + n > SASR_SAVE_MAX) return CARD_INVALID_PARAM;
        for (u32 i = 0; i < n; i++) g_sasr_save[off + i] = 0xFF;
        g_sasr_save_dirty = 1;
        return CARD_OK;
    }
    default:
        sasr_log_once(0xCA0D0000u | req, "CARD request %u not handled (src %08X dst %08X len %u)", req, src, dst, len);
        return CARD_OK;
    }
}

static void card_request(u32 data)
{
    if (s_card_want_addr) {
        s_card_cmd = data;
        s_card_want_addr = 0;
        wr32(s_card_cmd, CARD_OK);
    } else if (data == 0) {
        s_card_want_addr = 1;       /* INIT: the buffer address comes next, reply after it */
        return;
    } else if (s_card_cmd) {
        wr32(s_card_cmd, card_do(data));
    }
    sasr_ipc_fifo_push_to_arm9(11u | 0x20u | (data << 6));
}

/* ------------------------------------------------------------------ SOUND (NitroSDK snd, tag 7)
 * The ARM9 sends the address of a linked list of SNDCommand {next, id, arg[4]} (24 bytes). The
 * ARM7 driver executes them and advances SNDSharedWork.finishCommandTag (+0), which the ARM9 polls.
 * Stage 1 (bring-up): no audio yet. Commands are walked, the shared work area is learned and the
 * finish tag advanced; each command id is logged once. The native sequencer/mixer replaces this. */
static u32 s_snd_shared;

/* Alarms (SND_COMMAND_SETUP_ALARM 18: alarmNo, tick, period, id; START_TIMER 12 / STOP_TIMER 13:
 * chMask, capMask, alarmMask, flags). Ticks are OSTicks (64 bus cycles). When an alarm fires the
 * ARM7 driver sends `alarmNo | id << 8` on the SOUND tag; SNDi_CallAlarmHandler (0x020D97B8)
 * checks the id and calls the handler (the movie player uses one as its audio clock). */
#define SND_ALARMS 8
#define OSTICK_CYCLES 64u
static struct { u32 tick, period, id; int active; u64 when; } s_alarm[SND_ALARMS];

static void alarm_resched(void)
{
    u64 m = ~(u64)0;
    for (int i = 0; i < SND_ALARMS; i++) if (s_alarm[i].active && s_alarm[i].when < m) m = s_alarm[i].when;
    if (m == ~(u64)0) sasr_unsched(EV_SND_ALARM); else sasr_sched(EV_SND_ALARM, m);
}

void sasr_arm7_snd_alarm_event(void)
{
    u64 now = sasr_now();
    for (int i = 0; i < SND_ALARMS; i++) {
        if (!s_alarm[i].active || s_alarm[i].when > now) continue;
        reply(7, (u32)i | ((s_alarm[i].id & 0xFFu) << 8));
        if (s_alarm[i].period) s_alarm[i].when += (u64)s_alarm[i].period * OSTICK_CYCLES;
        else s_alarm[i].active = 0;
    }
    alarm_resched();
}

static void snd_timer(u32 alarm_mask, int start)
{
    u64 now = sasr_now();
    for (int i = 0; i < SND_ALARMS; i++) {
        if (!(alarm_mask & (1u << i))) continue;
        s_alarm[i].active = start;
        if (start) s_alarm[i].when = now + (u64)(s_alarm[i].tick ? s_alarm[i].tick : 1u) * OSTICK_CYCLES;
    }
    alarm_resched();
}

static void snd_commands(u32 list)
{
    for (int guard = 0; list && guard < 4096; guard++) {
        u32 next = rd32(list), id = rd32(list + 4u);
        u32 a0 = rd32(list + 8u), a1 = rd32(list + 12u), a2 = rd32(list + 16u), a3 = rd32(list + 20u);
        sasr_log_once(0x5D000000u | id, "SND command %u args %08X %08X %08X %08X", id, a0, a1, a2, a3);
        switch (id) {
        case 29:                                    /* SHARED_WORK */
            if ((a0 >> 24) == 0x02) { s_snd_shared = a0; SLOG_I("ARM7 HLE: sound shared work at %08X", a0); }
            break;
        case 18:                                    /* SETUP_ALARM */
            if (a0 < SND_ALARMS) { s_alarm[a0].tick = a1; s_alarm[a0].period = a2; s_alarm[a0].id = a3; s_alarm[a0].active = 0; }
            break;
        case 12: snd_timer(a2, 1); break;           /* START_TIMER */
        case 13: snd_timer(a2, 0); break;           /* STOP_TIMER */
        default: break;
        }
        list = next;
    }
    if (s_snd_shared) wr32(s_snd_shared, rd32(s_snd_shared) + 1u);
}

/* ------------------------------------------------------------------ TOUCHPANEL (NitroSDK tp, tag 6)
 * ARM9 side: init 0x020D9C8C, FIFO callback 0x020D9B20. Request: bit 25 start / bit 24 end of a
 * packet, command in bits 8-14 (0 sample once, 1 auto sampling on, 2 off, 3 stability setup).
 * Reply: bit 24 | command << 8 | result (0 ok). Samples: raw TPData at 0x027FFFAA (x 12 bits,
 * y 12 bits, bit 24 touch, bits 25-26 validity 0). Auto mode: notify command 0x10 every frame.
 * Raw values use the calibration boot.c writes (ADC 0x200 -> pixel 32, 16 ADC units per pixel). */
static int s_tp_auto;

static void tp_store_sample(void)
{
    u32 v = 0;
    if (g_sasr_touch_down) {
        u32 x = (u32)(0x200 + (g_sasr_touch_x - 32) * 16), y = (u32)(0x200 + (g_sasr_touch_y - 32) * 16);
        v = (x & 0xFFFu) | ((y & 0xFFFu) << 12) | (1u << 24);
    }
    wr16(0x027FFFAAu, (u16)v);
    wr16(0x027FFFACu, (u16)(v >> 16));
}

static void tp_request(u32 data)
{
    u32 cmd = (data >> 8) & 0x7Fu;
    switch (cmd) {
    case 0: tp_store_sample(); break;
    case 1: s_tp_auto = 1; break;
    case 2: s_tp_auto = 0; break;
    case 3: break;
    default: sasr_log_once(0xF1F06000u | cmd, "TP command %02X unknown", cmd); break;
    }
    reply(6, (1u << 24) | (cmd << 8));
}

/* ------------------------------------------------------------------ NVRAM (firmware flash, tag 4)
 * NitroSDK SPI PXI framing: each request is a run of words, data bit 25 = first, bit 24 = last,
 * bits 16-19 = word index, bits 0-15 = payload; the first word's bits 8-15 are the command. The
 * ARM9 callback takes (data & 0xFF) as the result (0 = success). Used by the DWC (Wi-Fi) library,
 * which keeps its user data next to the Wi-Fi settings: online is stripped, but its local init
 * still reads and may write here. The image lives in memory only. */
#define FW_SIZE 0x40000u
static u8 s_fw[FW_SIZE];
static u32 s_nv_words[16];
static u8 s_nv_status;              /* flash status register: bit 0 WIP (never busy here), bit 1 WEL */
static u32 s_nv_n;

static u16 crc16(u16 crc, const u8 *p, u32 n)
{
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = (crc & 1u) ? (u16)((crc >> 1) ^ 0xA001u) : (u16)(crc >> 1);
    }
    return crc;
}

static void fw_build(void)
{
    s_nv_status = 0;
    memset(s_fw, 0xFF, FW_SIZE);
    memset(s_fw, 0, 0x200);
    s_fw[0x1D] = 0xFF;                                  /* console type: DS */
    s_fw[0x20] = (u8)(0x3FE00u / 8u); s_fw[0x21] = (u8)((0x3FE00u / 8u) >> 8);   /* user settings offset */
    /* Wi-Fi access point slots 0x3FA00-0x3FCFF: blank, status 0xFF = not configured, valid CRC. */
    for (u32 ap = 0; ap < 3; ap++) {
        u8 *a = s_fw + 0x3FA00u + ap * 0x100u;
        memset(a, 0, 0x100);
        a[0xE7] = 0xFF;
        u16 c = crc16(0, a, 0xFE);
        a[0xFE] = (u8)c; a[0xFF] = (u8)(c >> 8);
    }
    /* User settings, both copies, from the shared-area copy boot.c already wrote. */
    for (u32 k = 0; k < 2; k++) {
        u8 *u = s_fw + 0x3FE00u + k * 0x100u;
        memset(u, 0, 0x100);
        for (u32 i = 0; i < 0x70; i++) u[i] = (u8)rd8(0x027FFC80u + i);
        u[0x70] = (u8)k;                                /* update counter */
        u16 c = crc16(0xFFFF, u, 0x70);
        u[0x72] = (u8)c; u[0x73] = (u8)(c >> 8);
    }
}

static void nvram_execute(void)
{
    const u32 *w = s_nv_words;
    u32 cmd = (w[0] >> 8) & 0xFFu, n = s_nv_n;
    u32 addr = (((w[0] & 0xFFu) << 16) | (n > 1 ? w[1] : 0)) % FW_SIZE;
    u32 result = 0;
    SLOG_D("NVRAM cmd %02X words %u: %04X %04X %04X %04X %04X %04X", cmd, n, w[0], w[1], w[2], w[3], w[4], w[5]);
    switch (cmd) {
    case 0x20: s_nv_status |= 2u; break;                                        /* WREN */
    case 0x21: s_nv_status &= (u8)~2u; break;                                   /* WRDI */
    case 0x29: case 0x2A: case 0x2C: case 0x2D: break;                          /* DP RDP SR reset */
    case 0x22:                                                                  /* RDSR -> buffer */
        /* Buffer address packed as w0[7:0] = bits 24-31, w1 = bits 8-23, w2[15:8] = bits 0-7. */
        if (n >= 3) wr8(((w[0] & 0xFFu) << 24) | (w[1] << 8) | (w[2] >> 8), s_nv_status);
        break;
    case 0x23: case 0x24: {                                                     /* READ / FAST_READ */
        u32 size = (w[2] << 16) | w[3], dst = (w[4] << 16) | w[5];
        SLOG_D("NVRAM read %05X+%X -> %08X", addr, size, dst);
        for (u32 i = 0; i < size; i++) wr8(dst + i, s_fw[(addr + i) % FW_SIZE]);
        break;
    }
    case 0x25: case 0x26: case 0x27: case 0x28: case 0x2B:
        if (!(s_nv_status & 2u)) { SLOG_W("NVRAM write command %02X without WREN", cmd); result = 1; break; }
        s_nv_status &= (u8)~2u;
        if (cmd == 0x27) { memset(s_fw + (addr & ~0xFFu), 0xFF, 0x100); break; }        /* page erase */
        if (cmd == 0x28) { memset(s_fw + (addr & ~0xFFFFu), 0xFF, 0x10000); break; }    /* sector erase */
        if (cmd == 0x2B) { memset(s_fw, 0xFF, FW_SIZE); break; }                         /* chip erase */
        {                                                                       /* page write / program */
            /* 5 words: addr, 16-bit size (one page at most), src hi, src lo. */
            u32 size = w[2] > 0x100u ? 0x100u : w[2], src = (w[3] << 16) | w[4];
            SLOG_I("NVRAM %s %05X+%X from %08X", cmd == 0x25 ? "write" : "program", addr, size, src);
            for (u32 i = 0; i < size; i++) {
                u8 b = (u8)rd8(src + i);
                u8 *d = &s_fw[(addr + i) % FW_SIZE];
                *d = cmd == 0x25 ? b : (u8)(*d & b);
            }
        }
        break;
    default:
        sasr_log_once(0xF1F04000u | cmd, "NVRAM command %02X (%u words) unknown", cmd, n);
        result = 1;
        break;
    }
    reply(4, result);
}

static void nvram_request(u32 data)
{
    if (data & (1u << 25)) s_nv_n = 0;
    u32 idx = (data >> 16) & 15u;
    s_nv_words[idx] = data & 0xFFFFu;
    if (idx + 1u > s_nv_n) s_nv_n = idx + 1u;
    if (data & (1u << 24)) nvram_execute();
}

void sasr_arm7_fifo_recv(u32 word)
{
    u32 tag = word & 31u, data = word >> 6;
    switch (tag) {
    case 4: nvram_request(data); return;
    case TAG_RTC: rtc_request(data); return;
    case 6: tp_request(data); return;
    case 7: if (data) snd_commands(data); return;
    case 11: card_request(data); return;
    default: break;
    }
    static u32 s_seen;
    sasr_log_once(0xF1F00000u | tag, "PXI ARM9->ARM7 tag %s (%u) data %07X%s: no ARM7 handler yet",
                  tag_name(tag), tag, data, (word & 0x20u) ? " [err]" : "");
    if (!(s_seen & (1u << tag))) { s_seen |= 1u << tag; sasr_trace_dump(12); }
}

void sasr_arm7_vblank(void)
{
    /* ARM7-only buttons, NitroSDK HW_BUTTON_XY_BUF layout: the ARM9's PAD_Read ORs this word with
     * KEYINPUT, so X / Y / DEBUG sit at bits 10 / 11 / 13 (active low, EXTKEYIN << 10) and bit 15
     * is the "lid closed" flag (PAD_DetectFold). Bits 0-9 must stay 0. */
    u32 keys = g_sasr_keys;
    u16 xy = 0x2C00u;
    if (keys & (1u << 10)) xy &= (u16)~0x0400u;
    if (keys & (1u << 11)) xy &= (u16)~0x0800u;
    wr16(0x027FFFA8u, xy);
    if (s_tp_auto) {
        tp_store_sample();
        reply(6, (1u << 24) | (0x10u << 8));
    }
}
