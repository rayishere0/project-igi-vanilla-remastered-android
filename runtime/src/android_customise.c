/* See runtime/include/android_customise.h.
 *
 * The port's "Customise Controls" script function, registered the same way
 * as the Vita_* functions (runtime/src/vita_menu.c): a host thunk address
 * (runtime: thunk_register_unique, dispatched by rt_dispatch); the
 * interpreter CALLs it with the VM calling convention the game's own
 * handlers use (confirmed by decoding them):
 *
 *     void handler(void *argFrame, ValueCell *retOut);   // __cdecl
 *
 *   - return: a 24-byte ValueCell at retOut, value as a double at +0x08
 *     (and as an int at +0x00) and the VM "number" type tag 0x567C74 at
 *     +0x10.
 *
 * The thunk sets g_customise_mode = 1 and returns a truthy value (1.0), so
 * the pause-menu entry's Click script can chain it with && to
 * MenuManager_PopScreen(TRUE): the VM's logical-and short-circuits on a
 * falsy left side, like the stock commit scripts (see vita_menu.c do_set).
 * PopScreen closes the pause menu, so the customise overlay opens over
 * gameplay. */
#include "android_customise.h"

#include "recomp.h"
#include "runtime.h"

#include <string.h>

#define DEFINE_GAME_OPTIONS 0x00402FF0u
#define GAME_REGISTER_FUNC  0x004B8890u   /* register(name, fnptr, 0, argCount) */
#define VM_NUMBER_TAG       0x00567C74u   /* ValueCell type tag for a number */
/* The 24-byte ValueCell as the game's own handlers build it (decoded from
 * Config_GameOptionsInputGetInvertMouse): the value is stored BOTH as an int at
 * +0x00 (read by the integer evaluator 0x4B9120) AND as a double at +0x08
 * (read by the float evaluator 0x4B9660), with the "number" type descriptor
 * at +0x10. */
#define CELL_INT_OFF        0x00u
#define CELL_VALUE_OFF      0x08u
#define CELL_TAG_OFF        0x10u
#define CELL_SIZE           0x18u

int g_customise_mode;

/* Expected bytes at the two addresses the port uses, so it only runs on the
 * executable they were found in (DefineGameOptions: "sub esp, 0x500"; the
 * registrar: "mov eax, [esp+0x10]"). Same check as vita_menu.c. */
static int expected_exe(void)
{
    return RD32(DEFINE_GAME_OPTIONS) == 0x0500EC81u /* 81 EC 00 05 00 00 */ &&
           RD32(GAME_REGISTER_FUNC) == 0x1024448Bu; /* 8B 44 24 10 ... */
}

/* Fill the cell at `ret` with `value`, stored as both an int (+0x00) and a
 * double (+0x08) so either evaluator reads it, with the number type tag, as
 * the game's own handlers do. */
static void write_number(uint32_t ret, double value)
{
    if (!ret)
        return;
    for (uint32_t i = 0; i < CELL_SIZE; i++)
        g_mem[ret + i] = 0;
    WR32(ret + CELL_INT_OFF, (uint32_t)(int32_t)value);
    WRF64(ret + CELL_VALUE_OFF, value);
    WR32(ret + CELL_TAG_OFF, VM_NUMBER_TAG);
}

/* The handler ABI, confirmed by decoding the game's Config_* handlers: the
 * interpreter CALLs the handler with the return-value cell pointer as the
 * first stack argument ([esp+4]) and the argument frame at [esp+0xC]. */
#define RET_CELL(c) RD32((c)->r[4] + 4u)

/* Return from the handler. The evaluator (0x4B9660, native-call case) reads
 * the result as *(double *)(eax + 8), so the handler must return the cell
 * pointer in eax; it is cdecl, so only the return address is popped (the
 * interpreter cleans the args it pushed). */
static void handler_return(Ctx *c, uint32_t ret_cell)
{
    c->r[0] = ret_cell;
    c->r[4] += 4u;
}

/* The one dispatcher: entering customise mode. No arguments. */
static void dispatch(Ctx *c)
{
    uint32_t ret = RET_CELL(c);
    g_customise_mode = 1;
    rt_log("android: customise controls mode on");
    /* Truthy (1.0), so the entry's Click script
     * `Android_EnterCustomise() && MenuManager_PopScreen(TRUE)` continues to
     * PopScreen and closes the pause menu over gameplay. */
    write_number(ret, 1.0);
    handler_return(c, ret);
}

/* Register one script function (name -> thunk) with the game's registrar. */
static uint32_t register_func(Ctx *c, uint32_t sp, const char *name, uint32_t argc)
{
    uint32_t thunk = thunk_register_unique(dispatch, name);
    uint32_t name_ptr = scratch_strdup(name);
    const uint32_t args[4] = { name_ptr, thunk, 0u, argc };
    const uint32_t saved = c->r[4];
    c->r[4] = sp - 64u;   /* below the caller's frame */
    guest_call(c, GAME_REGISTER_FUNC, 4, args);
    c->r[4] = saved;
    return thunk;
}

void android_customise_probe(Ctx *c, uint32_t func, uint32_t sp)
{
    static int registered;
    if (func != DEFINE_GAME_OPTIONS || registered)
        return;
    if (!expected_exe()) {
        rt_log("android_customise: unexpected executable, not registered");
        registered = 1;
        return;
    }
    registered = 1;
    register_func(c, sp, "Android_EnterCustomise", 0u);
}
