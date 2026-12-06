#include <mutex>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/system/interfaces/graphics.h>

#include "fable3_globals.h"
#include "generated/default/fable_3_pch.h"

REXCVAR_DEFINE_BOOL(fable3_60fps, false, "Fable3",
                    "Experimental: use a one-vblank frame interval outside Bink movies")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REX_EXTERN(__imp__sub_8323DFE0);
REX_EXTERN(__imp__sub_83240658);

namespace {

std::mutex movie_mutex;
std::unordered_set<uint32_t> open_movies;


template <typename Graphics>
bool CannotConsumeDeferredOcclusion(Graphics* graphics, uint32_t address) {
  // The standard build may still be using the SDK from before this hook.
  if constexpr (requires { graphics->ConsumeDeferredMemexport(address); }) {
    return graphics && !graphics->ConsumeDeferredMemexport(address);
  }
  return false;
}

}  // namespace

bool fable3_hook_consume_occlusion_readback(PPCRegister& buffer) {
  return CannotConsumeDeferredOcclusion(g_fable3_graphics, buffer.u32);
}

// BinkOpen returns a playback handle or null if the movie failed to open.
REX_HOOK_RAW(sub_8323DFE0) {
  __imp__sub_8323DFE0(ctx, base);
  if (REXCVAR_GET(fable3_60fps) && ctx.r3.u32 != 0) {
    std::lock_guard lock(movie_mutex);
    const bool first_movie = open_movies.empty();
    open_movies.insert(ctx.r3.u32);
    if (first_movie) {
      REXLOG_INFO("Fable III frame pacing: Bink movie opened, using the original interval");
    }
  }
}

REX_HOOK_RAW(sub_83240658) {
  if (REXCVAR_GET(fable3_60fps)) {
    std::lock_guard lock(movie_mutex);
    if (open_movies.erase(ctx.r3.u32) && open_movies.empty()) {
      REXLOG_INFO("Fable III frame pacing: Bink movie closed, restoring the one-vblank interval");
    }
  }
  __imp__sub_83240658(ctx, base);
}

// sub_82D273E8 (D3D swap) queues a flip for the vblank handler: target vblank =
// previous target + ((r3 >> 8) & 0xF), the presentation interval (Fable III
// passes 2 = 30 FPS). With fable3_60fps the interval becomes 1 outside Bink
// movies. (The previous hook on sub_821B77B8 changed device+10908, which is the
// D3D fence counter, not a deadline - removed.)
REX_EXTERN(__imp__sub_82D273E8);
REX_HOOK_RAW(sub_82D273E8) {
  if (REXCVAR_GET(fable3_60fps)) {
    bool movie;
    {
      std::lock_guard lock(movie_mutex);
      movie = !open_movies.empty();
    }
    const uint32_t interval = (ctx.r3.u32 >> 8) & 0xF;
    if (!movie && interval > 1) {
      ctx.r3.u64 = (ctx.r3.u32 & ~uint32_t(0xF00)) | (1u << 8);
      static uint32_t applied = 0;
      if ((applied++ % 1800) == 0) {
        REXLOG_INFO("Fable III frame pacing: presentation interval {} -> 1 ({} swaps)",
                    interval, applied);
      }
    }
  }
  __imp__sub_82D273E8(ctx, base);
}

