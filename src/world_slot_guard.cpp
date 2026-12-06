// Fable III: crash at the character-creation (gender) screen.
//
// The game keeps its worlds in a global vector (begin at 0x8355F454) indexed
// by a world id. A slot is NULL while its world is being created or after it
// was torn down, and most of the game checks for that (0x82C4F5C8 and
// siblings are IsValidWorld(id)). sub_821F17B0, which creates an object in a
// world (all 29 callers pass worlds[id] in r5), does not: it calls the new
// object's vfunc 0x34 with the world, which ends in sub_82258F00 ->
// sub_821DBAE0(world + 0x3E8) and reads NULL + 0x3EC.
//
// Seen in player crash reports (0.4.2 and 0.5.0, RTX 4070 SUPER): worker
// thread, sub_82302EB8 -> sub_821F17B0(world = NULL) at the gender screen.
// The world table is filled on the main thread while the worker runs; on the
// console that window is never hit, on PC thread timing sometimes hits it.
//
// Fix: with a NULL world, take sub_821F17B0's own failure path (as if the
// factory returned no object): create nothing and return the id passed in r6.

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/runtime.h>

REXCVAR_DEFINE_BOOL(fable3_null_world_guard, true, "Fable3",
                    "Skip creating an object in a world that does not exist yet "
                    "(fixes the crash at the character gender screen)");

REX_EXTERN(__imp__sub_821F17B0);

REX_HOOK_RAW(sub_821F17B0) {
  if (ctx.r5.u32 == 0 && REXCVAR_GET(fable3_null_world_guard)) {
    static int warned = 0;
    if (warned < 10) {
      ++warned;
      REXLOG_WARN("null_world_guard: object created in a NULL world (id {}), skipped",
                  static_cast<int32_t>(ctx.r6.u32));
    }
    ctx.r3.u64 = ctx.r6.u64;  // failure path: mr r31, r6 ... mr r3, r31
    return;
  }
  __imp__sub_821F17B0(ctx, base);
}
