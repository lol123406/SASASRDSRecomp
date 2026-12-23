/* Analog controls in races (sasr/analog.h): analog steering and gas for the human racer, and the
 * right stick turning the race camera. Both hooks run the game's own code and only adjust its
 * inputs/outputs; with the sticks at rest they change nothing.
 *
 * Found by RAM diffs + write watches (AGENT_LOG "analog controls"):
 *   0x02027294  racer controls setter (racer, &steer, gas, brake, stack: more button flags).
 *               Stores steer (fx32, -4096 left .. 4096 right) at racer+0x840, gas at +0x844, brake
 *               at +0x845, look-back at +0x866. Callers: AI (0x01FF90EC, 0x02019790, 0x0201AD08)
 *               and the human controller 0x0201AD64, call returning to 0x0201B235.
 *   racer+0x8C4 current speed, racer+0x6A8 Max Speed (RacerParams); the handling update
 *               (0x01FFB00C) only accelerates while gas != 0 and speed < max.
 *   0x020CD078  MTX_LookAt (camPos, camUp, target, out mtx43): the scene render loop (0x01FFF010)
 *               builds its view with it, call returning to 0x01FFF10B. Turning the eye around the
 *               target by the stick's yaw orbits the camera; the game's own camera state (used by
 *               its logic and the race camera update 0x02039C84) is left alone. */
#include <math.h>
#include "sasr/runtime.h"
#include "sasr/track_registry.h"
#include "sasr/analog.h"
#include "sasr/portcfg.h"
#include "sasr/touchpad.h"
#include "sasr/cheats.h"

void O_02027294(Cpu *c);
void O_020CD078(Cpu *c);

SasrAnalogIn g_sasr_analog;

#define RET_HUMAN_CONTROLS 0x0201B235u
#define RET_SCENE_LOOKAT   0x01FFF10Bu
#define R_STEER 0x840u
#define R_SPEED 0x8C4u
#define R_MAXSPEED 0x6A8u

#define STICK_DEAD 0.15f
#define GAS_DEAD 0.06f

/* stick -> -1..1 outside the dead zone, 0 inside; a gentle curve for fine control near the middle */
static float stick_axis(s16 raw)
{
    float x = raw / 4096.0f, a = fabsf(x);
    if (a <= STICK_DEAD) return 0.0f;
    a = (a - STICK_DEAD) / (1.0f - STICK_DEAD);
    if (a > 1.0f) a = 1.0f;
    a = 0.4f * a + 0.6f * a * a;
    return x < 0 ? -a : a;
}

void hle_racer_set_controls(Cpu *c)
{
    if (c->ret != RET_HUMAN_CONTROLS) {
        u32 ai = c->r[0];
        O_02027294(c);
        sasr_cheats_ai(ai);
        return;
    }
    u32 racer = c->r[0];
    int gas_src = sasr_portcfg_get(SASR_CFG_ANALOG + SASR_AN_GAS);
    if (gas_src) {
        float t = (gas_src == 1 ? g_sasr_analog.rt : g_sasr_analog.lt) / 4096.0f;
        if (t > 1.0f - GAS_DEAD) c->r[2] = 1;
        else if (t > GAS_DEAD) {
            /* target speed = the trigger's share of Max Speed: accelerate below it, coast above */
            s32 max = (s32)rd32(racer + R_MAXSPEED), speed = (s32)rd32(racer + R_SPEED);
            float u = (t - GAS_DEAD) / (1.0f - 2.0f * GAS_DEAD);
            if (speed < (s32)(u * (float)max)) c->r[2] = 1;
        }
    }
    float s = sasr_portcfg_get(SASR_CFG_ANALOG + SASR_AN_STEER) ? stick_axis(g_sasr_analog.lx) : 0.0f;
    s32 touch_steer;
    int touch = sasr_touchpad_steer(&touch_steer);   /* on-screen steering slider (sasr/touchpad.h) */
    sasr_touchpad_player(racer);
    O_02027294(c);
    sasr_cheats_player(c, racer);
    if (touch) wr32(racer + R_STEER, (u32)touch_steer);
    else if (s != 0.0f) wr32(racer + R_STEER, (u32)(s32)lrintf(s * 4096.0f));
}

/* ------------------------------------------------------------------ camera */
static float s_cam_yaw;   /* radians, eased toward the stick's direction */

static void camera_step(void)
{
    float target = 0.0f;
    if (sasr_portcfg_get(SASR_CFG_ANALOG + SASR_AN_CAMERA)) {
        float x = g_sasr_analog.rx / 4096.0f, y = g_sasr_analog.ry / 4096.0f;
        /* up = normal, down = from the front; right swings the camera round to the car's right
         * (user: the first sign felt inverted) */
        if (x * x + y * y > 0.35f * 0.35f) target = atan2f(-x, -y);
    }
    float d = target - s_cam_yaw;
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    s_cam_yaw += d * 0.22f;
    while (s_cam_yaw > 3.14159265f) s_cam_yaw -= 6.2831853f;
    while (s_cam_yaw < -3.14159265f) s_cam_yaw += 6.2831853f;
    if (target == 0.0f && fabsf(s_cam_yaw) < 0.002f) s_cam_yaw = 0.0f;   /* back exactly: no drift */
}

float sasr_track_view_pitch(void);      /* hle/track_registry.c: steepness of a flight through a cannon */

void hle_mtx_lookat(Cpu *c)
{
    if (c->ret != RET_SCENE_LOOKAT) { O_020CD078(c); return; }
    camera_step();
    s32 v[6];
    for (u32 i = 0; i < 3; i++) { v[i] = (s32)rd32(c->r[0] + 4u * i); v[3 + i] = (s32)rd32(c->r[2] + 4u * i); }
    if (sasr_track_camera_held(v, v + 3)) {
        u32 sp = c->r[13], at = sp - 24u;
        for (u32 i = 0; i < 6; i++) wr32(at + 4u * i, (u32)v[i]);
        c->r[13] = c->r[0] = at;
        c->r[2] = at + 12u;
        O_020CD078(c);
        c->r[13] = sp;
        return;
    }
    float pitch = sasr_track_view_pitch();
    if (s_cam_yaw == 0.0f && pitch == 0.0f) { O_020CD078(c); return; }
    u32 eye = c->r[0], tgt = c->r[2];
    s32 tx = (s32)rd32(tgt), tz = (s32)rd32(tgt + 8);
    float dx = (float)((s32)rd32(eye) - tx), dz = (float)((s32)rd32(eye + 8) - tz);
    float dy = (float)((s32)rd32(eye + 4) - (s32)rd32(tgt + 4)), flat = sqrtf(dx * dx + dz * dz);
    if (pitch != 0.0f && flat > 0.0f) {     /* swing the camera down behind the car, so it looks along the climb */
        float cp = cosf(pitch), sp_ = sinf(pitch), k = (flat * cp + dy * sp_) / flat;
        dy = dy * cp - flat * sp_;
        dx *= k; dz *= k;
    }
    float cs = cosf(s_cam_yaw), sn = sinf(s_cam_yaw);
    /* the turned eye goes in 16 bytes taken off the stack, below which the call itself runs */
    u32 sp = c->r[13], tmp = sp - 16u;
    wr32(tmp, (u32)(tx + (s32)lrintf(dx * cs + dz * sn)));
    wr32(tmp + 4, (u32)((s32)rd32(tgt + 4) + (s32)lrintf(dy)));
    wr32(tmp + 8, (u32)(tz + (s32)lrintf(dz * cs - dx * sn)));
    c->r[13] = tmp;
    c->r[0] = tmp;
    O_020CD078(c);
    c->r[13] = sp;
}
