/* Save persistence for the cartridge backup memory (runtime/src/save.c). Platform-neutral:
 * the platform picks the path and calls flush when the app is backgrounded or exits. */
#ifndef SASR_SAVE_H
#define SASR_SAVE_H

/* Before sasr_boot: fill g_sasr_save from <path> (raw .sav, falls back to <path>.bak), blank 0xFF
 * otherwise, and start the writer thread. NULL/"" = blank memory, nothing persisted. 1 = persisting. */
int sasr_save_open(const char *path);
/* Game thread, once per VBlank (called by the scheduler): writes the image once the game's save
 * burst has gone quiet. */
void sasr_save_vblank(void);
/* Any thread: write any unwritten change now and wait until it is on storage (pause/exit). */
void sasr_save_flush(void);

#endif
