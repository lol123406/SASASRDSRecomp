/* Video settings from the port settings store (sasr/portcfg.h) applied to the renderer's layout
 * parameters. Registered by the platform as g_sasr_video_apply before sasr_portcfg_load. */
#include "sasr/portcfg.h"
#include "sasr/scene_light.h"
#include "sasr/shiny.h"
#include "gl_renderer.h"

void sasr_glr_apply_settings(void)
{
    static const float k_map_h[3] = { 0.34f, 0.42f, 0.50f };   /* 0.42 = the layout default */
    g_sasr_layout.wide3d = sasr_portcfg_get(SASR_VID_WIDE3D);
    g_sasr_layout.anchor_hud = sasr_portcfg_get(SASR_VID_HUD_EDGES);
    g_sasr_layout.map_native = sasr_portcfg_get(SASR_VID_MAP_NATIVE);
    g_sasr_layout.map_follow = sasr_portcfg_get(SASR_VID_MAP_FOLLOW);
    int sz = sasr_portcfg_get(SASR_VID_MAP_SIZE);
    g_sasr_layout.map_h = k_map_h[sz < 0 ? 1 : sz > 2 ? 2 : sz];
    int fps = sasr_portcfg_get(SASR_VID_FPS);
    g_sasr_glr_want120 = fps == 2;
    g_sasr_glr_want30 = fps == 0;
    int aa = sasr_portcfg_get(SASR_VID_MSAA), af = sasr_portcfg_get(SASR_VID_ANISO);
    g_sasr_glr_msaa = aa > 0 ? 1 << aa : 0;
    g_sasr_glr_aniso = af > 0 ? 1 << af : 0;
    g_sasr_glr_res3d = 1 << sasr_portcfg_get(SASR_CFG_VIDEO2 + SASR_V2_RES3D);    /* 1, 2, 4 */
    g_sasr_light_level = sasr_portcfg_get(SASR_VID_LIGHTING);
    g_sasr_light_night = sasr_portcfg_get(SASR_VID_MOOD);
    g_sasr_bloom = sasr_portcfg_get(SASR_VID_BLOOM) ? 80 : 0;
    g_sasr_shiny = (sasr_portcfg_get(SASR_VID_SHADOW_RACERS) ? SASR_SHINY_RACERS : 0)
                 | (sasr_portcfg_get(SASR_VID_SHADOW_TRACK) ? SASR_SHINY_TRACK : 0)
                 | (sasr_portcfg_get(SASR_VID_REFLECTIONS) ? SASR_SHINY_SHINE : 0)
                 | (sasr_portcfg_get(SASR_VID_REFL_FILTER) ? SASR_SHINY_FILTER : 0);
}
