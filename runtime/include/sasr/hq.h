/* High quality assets from the official Android release (sasr/apk.h), per asset class.
 *
 * Each class has a port setting (sasr/portcfg.h: SASR_CFG_HQ + class, "hq.<class>" in sasr.cfg,
 * default on) and an availability: the APK was found AND the port can use that class. A class is
 * used only when both hold, so a missing APK or an unfinished class always means the DS data.
 *
 *   SASR_HQ_AUDIO   music: the APK's MP3 themes replace the DS sequenced music (snd_music.c).
 *                   Sound effects and voices stay DS (the APK's audio.wad is not decoded yet).
 *   SASR_HQ_TRACKS  course models (packres tracks/NAME.sif + .sig) drawn by the GL renderer in
 *                   place of the DS track chunks (sasr/hq_track.h; 19 of the 27 DS courses).
 *   SASR_HQ_RACERS  racer models (packres racers/NAME.sif + .sig) drawn by the GL renderer in
 *                   place of the DS ones in races (sasr/hq_racer.h; 13 of the 20 racers).
 *
 * The settings menu is not finished: until it is, the switches are reached through sasr.cfg, the
 * script natives (fe_natives.c, setting ids SASR_CFG_HQ..), host -hq and Android debug.sasr.hq. */
#ifndef SASR_HQ_H
#define SASR_HQ_H

enum { SASR_HQ_TRACKS, SASR_HQ_RACERS, SASR_HQ_AUDIO, SASR_HQ_COUNT };

/* The APK is present and the port supports this class (0 for an unknown class). */
int sasr_hq_available(int cls);
/* The APK has this class's files, whether or not the port can use them yet (for a menu note). */
int sasr_hq_assets_found(int cls);
/* available && the setting is on: what the runtime checks before using APK data. */
int sasr_hq_active(int cls);
const char *sasr_hq_name(int cls);      /* "tracks", "racers", "audio" */

/* Logs what was found and what is in use (platforms call this once after the APK and settings
 * are loaded; the runtime picks setting changes up by itself). */
void sasr_hq_report(void);

#endif
