/* Racers' voices and gestures when karts are close together. Both faults are in the original game (DeSmuME shows the same
 * rates as this port, and the .so has the same code): these hooks go beyond it on purpose.
 *
 *  - 0x02028D84 (STRacer::TriggerCHVOAttack: attacker, victim) speaks when a weapon hits. A weapon that stays in the world
 *    reports the hit in every frame it touches the victim: 0x0201EED4 gives the victim 180 frames of immunity, but not when
 *    it is already spinning (+0x834 == 1), which the first frame of the hit has just made it do. The victim's half of the
 *    voice has no cooldown, so one hit queued up to 6 clips (the whole speech queue) in 6 frames. Here one contact is one
 *    hit: the voice comes again only after the two were apart.
 *  - 0x0202F0AC / 0x0202F218 (STRacerAnimation::ReactPositive / ReactNegative, player only) play a gesture at every change
 *    of place. Two karts side by side swap places every few frames, and each swap started a new gesture over the one still
 *    playing. Here a gesture that has started is played to its end. */
#include "sasr/runtime.h"

void O_02028D84(Cpu *c);
void O_0202F0AC(Cpu *c);
void O_0202F218(Cpu *c);

#define RACER_FRAMES 0x8A0u             /* counts the racer's updates */
#define ANIM_STATE 0x104u               /* 0 none, 1 gesture, 2 boost, 3 jump, 4 stunt, 5 spin.. */
#define ANIM_ID 0x108u
#define CONTACT_GAP 30u                 /* frames apart before the next touch is a new hit */
#define MAX_CONTACTS 16u

static struct { u32 attacker, victim, frame; } s_contact[MAX_CONTACTS];
static u32 s_next;

static int same_contact(u32 attacker, u32 victim)
{
    u32 now = rd32(attacker + RACER_FRAMES), i;
    for (i = 0; i < MAX_CONTACTS; i++)
        if (s_contact[i].attacker == attacker && s_contact[i].victim == victim) break;
    if (i == MAX_CONTACTS) {
        i = s_next++ % MAX_CONTACTS;
        s_contact[i].attacker = attacker;
        s_contact[i].victim = victim;
        s_contact[i].frame = now;
        return 0;
    }
    u32 gap = now - s_contact[i].frame; /* a new race counts from 0 again: a huge gap */
    s_contact[i].frame = now;
    return gap <= CONTACT_GAP;
}

void hle_racer_hit_voice(Cpu *c)
{
    if (c->r[1] && same_contact(c->r[0], c->r[1])) return;
    O_02028D84(c);
}

static int gesture_playing(u32 anim)
{
    u32 id = rd32(anim + ANIM_ID);
    return rd32(anim + ANIM_STATE) == 1u && id >= 4u && id <= 9u;
}

void hle_racer_react_positive(Cpu *c)
{
    if (!gesture_playing(c->r[0])) O_0202F0AC(c);
}

void hle_racer_react_negative(Cpu *c)
{
    if (!gesture_playing(c->r[0])) O_0202F218(c);
}
