/* High quality asset switches (sasr/hq.h). */
#include "sasr/runtime.h"
#include "sasr/hq.h"
#include "sasr/hq_track.h"
#include "sasr/apk.h"
#include "sasr/portcfg.h"

static const char *const k_name[SASR_HQ_COUNT] = { "tracks", "racers", "audio" };
/* One file per class that a usable APK must have. */
static int class_files(int cls)
{
    switch (cls) {
    case SASR_HQ_TRACKS: return sasr_apk_pack_find("tracks/samba_jumpparade.sig", NULL, NULL);
    case SASR_HQ_RACERS: return sasr_apk_pack_find("racers/sonic.sig", NULL, NULL);
    case SASR_HQ_AUDIO: return sasr_apk_find("res/raw/music_main_menu.mp3", NULL, NULL);
    default: return 0;
    }
}

const char *sasr_hq_name(int cls) { return cls >= 0 && cls < SASR_HQ_COUNT ? k_name[cls] : "?"; }

/* Cached per APK (sasr_hq_active runs every sound driver interval). */
int sasr_hq_assets_found(int cls)
{
    static u32 gen = ~0u;
    static u8 found[SASR_HQ_COUNT];
    if (cls < 0 || cls >= SASR_HQ_COUNT) return 0;
    if (gen != sasr_apk_generation()) {
        gen = sasr_apk_generation();
        for (int i = 0; i < SASR_HQ_COUNT; i++) found[i] = (u8)(sasr_apk_present() && class_files(i));
    }
    return found[cls];
}

int sasr_hq_available(int cls)
{
    /* Racers: the APK's skinned models are not drawn yet. Tracks: the GL renderer draws them
     * (hle/hq_track.c; the software reference raster3d keeps drawing the DS chunks). */
    return (cls == SASR_HQ_AUDIO || cls == SASR_HQ_TRACKS) && sasr_hq_assets_found(cls);
}

int sasr_hq_active(int cls)
{
    return sasr_hq_available(cls) && sasr_portcfg_get(SASR_CFG_HQ + cls) > 0;
}

void sasr_hq_report(void)
{
    sasr_hqtrack_init();      /* track-folder listener (hle/hq_track.c) */
    if (!sasr_apk_present()) { SLOG_I("hq: no official APK next to the ROM: DS assets only"); return; }
    for (int i = 0; i < SASR_HQ_COUNT; i++)
        SLOG_I("hq: %-6s setting %s, %s", k_name[i], sasr_portcfg_get(SASR_CFG_HQ + i) > 0 ? "on " : "off",
               sasr_hq_available(i) ? (sasr_hq_active(i) ? "in use" : "available")
               : sasr_hq_assets_found(i) ? "in the APK, not supported by the port yet" : "missing from the APK");
}
