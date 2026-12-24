/* SASR runtime: the DS hardware the recompiled ARM9 code talks to, minus the CPU.
 * Platform-neutral C. The platform layer (host test app, Android) supplies the ROM bytes, a
 * thread to run the game on, input, and the video/audio back ends. */
#ifndef SASR_RUNTIME_H
#define SASR_RUNTIME_H

#include <stddef.h>
#include "sasr/cpu.h"

/* ------------------------------------------------------------------ logging */
enum { SASR_LOG_ERR, SASR_LOG_WARN, SASR_LOG_INFO, SASR_LOG_DEBUG };
extern int g_sasr_log_level;
/* Optional platform copy of every printed log line (formatted, no newline), e.g. a log file.
 * Called from any thread; NULL = none. */
extern void (*g_sasr_log_sink)(int level, const char *line);
void sasr_log(int level, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
#define SLOG_E(...) sasr_log(SASR_LOG_ERR, __VA_ARGS__)
#define SLOG_W(...) sasr_log(SASR_LOG_WARN, __VA_ARGS__)
#define SLOG_I(...) sasr_log(SASR_LOG_INFO, __VA_ARGS__)
#define SLOG_D(...) do { if (g_sasr_log_level >= SASR_LOG_DEBUG) sasr_log(SASR_LOG_DEBUG, __VA_ARGS__); } while (0)
/* Logs a message the first time a given key is seen (keys are hashed into a small table). */
void sasr_log_once(u32 key, const char *fmt, ...);
SASR_NORETURN void sasr_panic(const char *fmt, ...);

/* ------------------------------------------------------------------ time */
/* All hardware time is in 33.513982 MHz system-bus cycles (the DS timer/video clock). */
#define SASR_CYCLES_PER_LINE 2130u
#define SASR_LINES_PER_FRAME 263u
#define SASR_CYCLES_PER_FRAME (SASR_CYCLES_PER_LINE * SASR_LINES_PER_FRAME)
/* Cycles charged for one RT_POLL budget period / one slow-path I/O access. */
#define SASR_POLL_PERIOD 64
#define SASR_POLL_CYCLES g_sasr_poll_cycles
extern u32 g_sasr_poll_cycles;
#define SASR_IO_CYCLES g_sasr_io_cycles
extern u32 g_sasr_io_cycles;

typedef enum {
    EV_HBLANK, EV_LINE, EV_TIMER0, EV_TIMER1, EV_TIMER2, EV_TIMER3,
    EV_SND_ALARM,       /* ARM7 sound driver alarms (NitroSDK SND_SetupAlarm) */
    EV_SND_FRAME,       /* ARM7 sound driver interval (sequencer/envelopes, every 2728 OS ticks) */
    EV_COUNT
} SasrEvent;

void sasr_sched_init(void);
u64 sasr_now(void);
void sasr_advance(u32 cycles);                 /* run events up to now + cycles */
/* While > 0, guest code costs no emulated time (sasr_advance does nothing; a halt still waits for
 * its interrupt). Used around work the port adds on top of the DS (hle/fidelity.c), so the game's
 * own frame-time measurement - which switches it to 2 logic steps per frame - never sees it. */
extern int g_sasr_time_frozen;
void sasr_sched(SasrEvent ev, u64 when);        /* absolute time; replaces a pending one */
void sasr_unsched(SasrEvent ev);
void sasr_idle(Cpu *c);                         /* CPU halted: skip to the next event, deliver IRQs */

/* ------------------------------------------------------------------ interrupts */
enum {
    IRQ_VBLANK = 1u << 0, IRQ_HBLANK = 1u << 1, IRQ_VCOUNT = 1u << 2,
    IRQ_TIMER0 = 1u << 3, IRQ_DMA0 = 1u << 8, IRQ_KEYPAD = 1u << 12,
    IRQ_IPCSYNC = 1u << 16, IRQ_IPC_SEND_EMPTY = 1u << 17, IRQ_IPC_RECV = 1u << 18,
    IRQ_CARD_DONE = 1u << 19, IRQ_GXFIFO = 1u << 21
};
void sasr_irq_raise(u32 bits);
void sasr_irq_update(void);                     /* recompute g_sasr_poll after IME/IE/IF/CPSR change */
void sasr_irq_dispatch(Cpu *c);                 /* deliver a pending IRQ now (from a poll point) */

/* ------------------------------------------------------------------ memory */
extern u8 g_palette[0x800];
extern u8 g_oam[0x800];
extern u8 g_vram[0xA4000];                      /* banks A..I back to back (656 KB) */
extern u8 g_wram[0x8000];                       /* shared WRAM */
u8 *sasr_vram_ptr(u32 addr);                    /* NULL if unmapped */
void sasr_vram_remap(void);
/* Generic accessors (fast or slow path) for runtime-side DMA/HLE use. */
u32 sasr_read32(u32 a);
u16 sasr_read16(u32 a);
u8 sasr_read8(u32 a);
void sasr_write32(u32 a, u32 v);
void sasr_write16(u32 a, u16 v);
void sasr_write8(u32 a, u8 v);

/* ------------------------------------------------------------------ I/O */
extern u8 g_io[0x2000];                         /* 0x04000000-0x04001FFF backing store */
#define IO16(off) (*(u16 *)(g_io + (off)))
#define IO32(off) (*(u32 *)(g_io + (off)))
u32 sasr_io_read(u32 addr, int size);
void sasr_io_write(u32 addr, u32 val, int size);
void sasr_io_reset(void);
void sasr_dma_event(u32 timing);                /* start DMAs waiting on timing (1=VBlank, 2=HBlank...) */

/* Keypad, active high here: bit0 A,1 B,2 Select,3 Start,4 Right,5 Left,6 Up,7 Down,8 R,9 L,10 X,11 Y. */
extern volatile u32 g_sasr_keys;
extern volatile u32 g_sasr_movie_calls;
/* Determinism checks (debugstate.c): fixed RTC (Unix time, UTC; 0 = real clock) and a state hash log. */
extern u32 g_sasr_rtc_fixed;
void sasr_state_hash_log(long frame);
void sasr_state_dump(const char *path);
extern int g_sasr_div_log;                      /* debug: log the next N divider operations (io.c) */         /* main RAM + VRAM, raw */            /* Mobiclip decoder calls so far (hle/movie.c): movie playing */
extern volatile int g_sasr_touch_down, g_sasr_touch_x, g_sasr_touch_y;

/* ------------------------------------------------------------------ ARM7 side (HLE) */
void sasr_arm7_reset(void);
void sasr_arm7_ipcsync(u32 arm9_out, int irq);  /* ARM9 wrote IPCSYNC output bits (irq: bit 13 set) */
void sasr_arm7_fifo_recv(u32 word);             /* ARM9 sent a FIFO word to the ARM7 */
void sasr_arm7_vblank(void);                    /* once per frame: shared-memory input updates */
/* ARM7 -> ARM9 */
void sasr_ipc_set_sync_in(u32 bits4);
void sasr_ipc_sync_irq(void);                   /* ARM7 requested an IPCSYNC IRQ */
void sasr_ipc_fifo_push_to_arm9(u32 word);

/* Cartridge save memory (backup chip contents, emulated by the ARM7 HLE). The platform fills it
 * before boot (0xFF = blank) and persists it when g_sasr_save_dirty is set. */
#define SASR_SAVE_MAX (1u << 20)
extern u8 g_sasr_save[SASR_SAVE_MAX];
extern u32 g_sasr_save_size;          /* device size reported by the game (0 until identified) */
extern volatile int g_sasr_save_dirty;

/* ------------------------------------------------------------------ GX (3D engine) */
void sasr_gx_reset(void);
void sasr_gx_fifo_write(u32 word);              /* packed command words via GXFIFO / DMA */
void sasr_gx_fifo_write_block(const u8 *src, u32 count);   /* the same, count words from host memory */
void sasr_gx_port_write(u32 addr, u32 val);     /* direct command ports 0x04000440-0x040005FF */
u32 sasr_gx_read(u32 addr, int size);           /* GXSTAT, RAM counts, clip/vec results */
void sasr_gx_swap(void);                        /* SwapBuffers took effect (at VBlank) */

/* ------------------------------------------------------------------ cartridge / ROM */
extern const u8 *g_rom;
extern size_t g_rom_size;
void sasr_card_reset(void);
u32 sasr_card_chip_id(void);   /* also the boot-time ID at 0x027FF800: both must agree, or the SDK sees the card pulled out */
u32 sasr_card_read_data(void);                  /* 0x04100010 */
void sasr_card_write_romctrl(u32 v);

/* ------------------------------------------------------------------ boot / platform hooks */
/* Loads ROM (kept by reference), sets up memory as the BIOS/firmware leave it, returns the CPU. */
Cpu *sasr_boot(const u8 *rom, size_t size);
void sasr_run(Cpu *c);                          /* calls the ARM9 entry point; does not return */

typedef struct SasrPlatform {
    void (*vblank)(void *user);                 /* called once per emulated frame, in VBlank */
    void *user;
} SasrPlatform;
extern SasrPlatform g_sasr_platform;

/* CP15 state the rest of the runtime cares about. */
typedef struct {
    u32 control, dtcm_region, itcm_region;
    u32 regs[16][16][8];                        /* raw store for everything else: [crn][crm][opc2] */
} SasrCp15;
extern SasrCp15 g_cp15;

#endif
