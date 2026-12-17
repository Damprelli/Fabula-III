// Fable III lightmap streaming: keep the decompression worker from reusing its
// scratch buffer before the GPU has copied the tiles out of it.
//
// sub_82CC8C40 (main thread, once per frame) hands finished jobs to
// sub_82CC9C18, which issues GPU copies of the decompressed tiles into the
// lightmap atlases and toggles the double-buffered scratch area (0x12444000 /
// 0x124F2000 physical). It then queues new jobs and wakes the worker thread
// (sub_82CFC9A8), whose sub_82CFC8C8 inflates them into the other half. The
// game assumes the GPU has executed the previous cycle's copies by then. The
// emulated command processor can lag further behind than real hardware (full
// memexport readback stalls it), so the copies read tiles of the next batch:
// wrong layers in the atlas, shown as green/white lightmap blocks.
//
// Fix: before the worker inflates, wait until the command processor has
// executed everything the guest has submitted so far.

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/runtime.h>
#include <rex/system/interfaces/graphics.h>

#include "fable3_globals.h"

REXCVAR_DEFINE_BOOL(lightmap_stream_sync, true, "Fable3",
                    "Wait for the GPU to consume streamed lightmap tiles before the "
                    "decompression worker overwrites them (fixes green lightmap blocks)");

REX_EXTERN(__imp__sub_82CFC8C8);

REX_HOOK_RAW(sub_82CFC8C8) {
  if (REXCVAR_GET(lightmap_stream_sync)) {
    if (auto* graphics = g_fable3_graphics) {
      if (!graphics->WaitForSubmittedCommands(250)) {
        static int warned = 0;
        if (warned < 5) {
          ++warned;
          REXLOG_WARN("lightmap_stream_sync: GPU wait timed out");
        }
      }
    }
  }
  __imp__sub_82CFC8C8(ctx, base);
}
