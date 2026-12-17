/* ARM7 side, high-level: answers the NitroSDK PXI protocol the ARM9 code speaks.
 * FIFO words: bits 0-4 tag, bit 5 error, bits 6-31 data. Services are added as the game needs them;
 * everything unknown is logged once so bring-up shows what to implement next. */
#include <time.h>
#include "sasr/runtime.h"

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
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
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

void sasr_arm7_fifo_recv(u32 word)
{
    u32 tag = word & 31u, data = word >> 6;
    switch (tag) {
    case TAG_RTC: rtc_request(data); return;
    default: break;
    }
    sasr_log_once(0xF1F00000u | tag, "PXI ARM9->ARM7 tag %s (%u) data %07X%s: no ARM7 handler yet",
                  tag_name(tag), tag, data, (word & 0x20u) ? " [err]" : "");
}

void sasr_arm7_vblank(void) {}
