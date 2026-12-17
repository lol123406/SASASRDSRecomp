/* 3D geometry engine front end. Bring-up stub: unpacks the command stream and counts commands so
 * the game sees an idle engine; the real decoder (matrix stacks, lighting, polygon setup ->
 * renderer back end) replaces the bodies here. */
#include "sasr/runtime.h"

/* Parameter word counts per command (0x10-0x72); 0 = no parameters, -1 = invalid. */
static const s8 k_params[128] = {
    [0x00] = 0,
    [0x10] = 1, [0x11] = 0, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 0, [0x16] = 16, [0x17] = 12,
    [0x18] = 16, [0x19] = 12, [0x1A] = 9, [0x1B] = 3, [0x1C] = 3,
    [0x20] = 1, [0x21] = 1, [0x22] = 1, [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1,
    [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1,
    [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32,
    [0x40] = 1, [0x41] = 0, [0x50] = 1, [0x60] = 1, [0x70] = 3, [0x71] = 2, [0x72] = 1,
};
static u32 s_pending_cmds;       /* up to 4 packed command bytes still to consume */
static int s_ncmds;
static int s_params_left;
static u32 s_cur;
static u64 s_cmd_count, s_swap_count;
static int s_swap_pending;

void sasr_gx_reset(void) { s_pending_cmds = 0; s_ncmds = 0; s_params_left = 0; s_swap_pending = 0; }

static void exec(u32 cmd, u32 param) { (void)param; if (cmd == 0x50) s_swap_pending = 1; s_cmd_count++; }

static void next_cmd(void)
{
    while (s_ncmds > 0 && s_params_left == 0) {
        s_cur = s_pending_cmds & 0xFFu;
        s_pending_cmds >>= 8;
        s_ncmds--;
        int n = s_cur < 128 ? k_params[s_cur] : 0;
        if (n == 0) { if (s_cur) exec(s_cur, 0); }
        else s_params_left = n;
    }
}

void sasr_gx_fifo_write(u32 word)
{
    if (s_params_left > 0) {
        exec(s_cur, word);
        s_params_left--;
        next_cmd();
        return;
    }
    s_pending_cmds = word;
    s_ncmds = 4;
    next_cmd();
}

void sasr_gx_port_write(u32 addr, u32 val)
{
    u32 cmd = (addr - 0x04000400u) >> 2;
    exec(cmd, val);
}

u32 sasr_gx_read(u32 addr, int size)
{
    u32 off = addr & 0xFFFu;
    u32 v = 0;
    if ((off & ~3u) == 0x600) v = (IO32(0x600) & 0xC0008000u) | (1u << 26) | (1u << 25);  /* FIFO empty, < half */
    else sasr_log_once(addr & ~3u, "GX read %08X (stub returns 0)", addr);
    v >>= (off & 3u) * 8u;
    return size == 4 ? v : size == 2 ? (v & 0xFFFFu) : (v & 0xFFu);
}

void sasr_gx_swap(void)
{
    if (s_swap_pending) { s_swap_pending = 0; s_swap_count++; }
}

u64 sasr_gx_stat_commands(void) { return s_cmd_count; }
u64 sasr_gx_stat_swaps(void) { return s_swap_count; }
