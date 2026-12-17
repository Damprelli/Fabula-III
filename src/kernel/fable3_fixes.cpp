// Game-specific fixes carried over from Fable3-ReX (src/frame_pacing.cpp, src/world_slot_guard.cpp,
// src/timer_resolution.cpp), as native hooks: a strong sub_XXXXXXXX overrides the weak generated symbol and calls
// the original through __imp__sub_XXXXXXXX.
#include "../runtime/guest.h"
#include "../runtime/runtime.h"
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdlib>
#include <mutex>
#include <unordered_set>

extern "C" void __imp__sub_82D273E8(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_8323DFE0(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_83240658(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_821F17B0(PPCContext& __restrict ctx, uint8_t* base);

namespace nx { uint32_t GraphicsLastFrameDraws(); }
namespace {
// Windows timer resolution: without it every Sleep(1)/short guest wait rounds up to the 15.6 ms tick, which slows
// the file/streaming threads (long black screen after the logo) and the vblank pacing. Same as Xenia win32_high_freq.
struct TimerResolution {
  TimerResolution() {
    using SetFn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
    using QueryFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto set_res = ntdll ? (SetFn)GetProcAddress(ntdll, "NtSetTimerResolution") : nullptr;
    auto query_res = ntdll ? (QueryFn)GetProcAddress(ntdll, "NtQueryTimerResolution") : nullptr;
    if (!set_res || !query_res) return;
    ULONG mn = 0, mx = 0, cur = 0, actual = 0;
    query_res(&mn, &mx, &cur);
    set_res(mx, TRUE, &actual);
    PROCESS_POWER_THROTTLING_STATE st{};  // Windows 11 ignores the request for throttled processes otherwise
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
  }
} timer_resolution;

std::mutex movie_mu;
std::unordered_set<uint32_t> open_movies;
bool Want60() { static const bool on = getenv("NX_60FPS") != nullptr; return on; }  // opt-in: user saw the game sped up at 60
}  // namespace

// BinkOpen: returns the playback handle (or 0). Movies keep the original interval.
extern "C" void sub_8323DFE0(PPCContext& __restrict ctx, uint8_t* base) {
  __imp__sub_8323DFE0(ctx, base);
  if (Want60() && ctx.r3.u32) { std::lock_guard lk(movie_mu); open_movies.insert(ctx.r3.u32); }
}
// BinkClose
extern "C" void sub_83240658(PPCContext& __restrict ctx, uint8_t* base) {
  if (Want60()) { std::lock_guard lk(movie_mu); open_movies.erase(ctx.r3.u32); }
  __imp__sub_83240658(ctx, base);
}
// D3D swap: target vblank = previous + ((r3 >> 8) & 0xF). Fable III passes 2 (30 FPS); use 1 outside Bink movies.
// Game logic runs on real time, so 60 FPS does not change game speed. NX_60FPS=1 enables it.
extern "C" void sub_82D273E8(PPCContext& __restrict ctx, uint8_t* base) {
  if (Want60()) {
    bool movie; { std::lock_guard lk(movie_mu); movie = !open_movies.empty(); }
    uint32_t interval = (ctx.r3.u32 >> 8) & 0xF;
    // Boot/loading/UI scenes can exceed 100 draws without being gameplay. Keep their original interval;
    // the user's recent run had 242 draws/f in the menu and 921-2928 draws/f in gameplay. The old 100-draw
    // threshold still flickered in intermediate scenes, so only enable 60 FPS once the scene is substantial.
    bool scene = nx::GraphicsLastFrameDraws() >= 900;
    if (!movie && interval > 1 && scene) {
      ctx.r3.u64 = (ctx.r3.u32 & ~0xF00u) | (1u << 8);
      static bool once = (nx::Log("nx: frame pacing: presentation interval %u -> 1", interval), true); (void)once;
    }
  }
  __imp__sub_82D273E8(ctx, base);
}
// Object creation in a world that does not exist yet (worlds[id] == NULL while the main thread fills the table):
// take the function's own failure path (create nothing, return r6). Fixes the crash at the gender screen.
extern "C" void sub_821F17B0(PPCContext& __restrict ctx, uint8_t* base) {
  if (ctx.r5.u32 == 0) {
    static int warned = 0;
    if (warned++ < 10) nx::Log("nx: null_world_guard: object created in a NULL world (id %d), skipped", (int32_t)ctx.r6.u32);
    ctx.r3.u64 = ctx.r6.u64;
    return;
  }
  __imp__sub_821F17B0(ctx, base);
}
