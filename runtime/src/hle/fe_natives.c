/* Script native library 12 ("Port"): lets the front-end scripts (FrontEndScripts.sbn) read and
 * change the port's own settings (sasr/portcfg.h). The game has 11 libraries (0..11, table at
 * 0x021082A0); the dispatcher F_02054450 indexes it without a bounds check, so lib 12 is
 * intercepted here and everything else goes to the original.
 *
 * Reverse engineered (CS3E): the interpreter (func_0206b4c0, opcodes 0x12/0x32) builds a call
 * record on its stack and calls vtable slot +0x10 = F_02054450(vm, call):
 *   +0x00 u16 native id (lib << 8 | fn)   +0x08 u8* argument types   +0x0C u32* argument values
 *   +0x10 argc   +0x14 result value   +0x18 result type (0 nil when called; 2 int)
 * A plain int result needs no release of the previous (nil) value.
 *
 * Functions (ids as the assembler writes them: `native n12_0 1` or the names in smos_natives.txt):
 *   12:0 Port_Get(id) -> int        12:1 Port_Set(id, value) -> stored value
 *   12:2 Port_Count(id) -> values   12:3 Port_Save() -> 1 ok / 0 failed
 *   12:4 Port_Defaults(group)       (0 video, 1 controller map)
 *   12:5 Port_Unmapped() -> mask of DS actions no input reaches (bit = SASR_ACT_*)
 *   12:6 Port_Version() -> 1
 * Scripts that call these only run on the port (on a DS the dispatcher would jump through the
 * word after the library table). */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/portcfg.h"

void O_02054450(Cpu *c);

#define PORT_LIB 12u

static s32 arg_int(u32 call, int i)
{
    if ((s32)rd32(call + 0x10u) <= i) return 0;
    u32 v = rd32(rd32(call + 0x0Cu) + 4u * (u32)i);
    u8 t = rd8(rd32(call + 0x08u) + (u32)i);
    if (t == 1) { float f; memcpy(&f, &v, 4); return (s32)f; }   /* float */
    return (s32)v;
}

static void ret_int(u32 call, s32 v)
{
    wr32(call + 0x14u, (u32)v);
    wr32(call + 0x18u, 2u);
}

void hle_fe_native(Cpu *c)
{
    u32 call = c->r[1];
    u32 id = rd16(call) & 0xFFFFu;
    if ((id >> 8) != PORT_LIB) { O_02054450(c); return; }
    switch (id & 0xFFu) {
    case 0: ret_int(call, sasr_portcfg_get(arg_int(call, 0))); break;
    case 1: ret_int(call, sasr_portcfg_set(arg_int(call, 0), arg_int(call, 1))); break;
    case 2: ret_int(call, sasr_portcfg_count(arg_int(call, 0))); break;
    case 3: ret_int(call, sasr_portcfg_save()); break;
    case 4: sasr_portcfg_defaults(arg_int(call, 0)); ret_int(call, 0); break;
    case 5: ret_int(call, (s32)sasr_portcfg_unmapped()); break;
    case 6: ret_int(call, 1); break;
    default: SLOG_W("fe native 12:%u unknown", id & 0xFFu); break;
    }
}
