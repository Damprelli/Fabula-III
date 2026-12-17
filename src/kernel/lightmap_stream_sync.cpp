// Fable III lightmap streaming (port of Fable3-ReX src/lightmap_stream_sync.cpp).
//
// sub_82CC8C40 (main thread, once per frame) hands finished jobs to sub_82CC9C18, which issues GPU copies of the
// decompressed tiles into the lightmap atlases and toggles the double-buffered scratch area (0x12444000 / 0x124F2000
// physical). It then wakes the worker (sub_82CFC9A8), whose sub_82CFC8C8 inflates the next jobs into the other half.
// The game assumes the GPU has executed the previous cycle's copies by then; our command processor can lag further
// behind, so the copies read tiles of the next batch (a G-only layer) -> green/washed lightmaps.
// Fix: before the worker inflates, wait until the command processor has executed everything submitted so far.
// NX_NOLIGHTMAPSYNC=1 disables.
//
// 2026-12-12: the native texture cache checks a guest texture against memory once per CP frame (GuestTex::checked).
// Xenia's cache is write-watched instead, so a CPU write is seen by the very next draw. The worker's writes into the
// scratch half are reported to the cache (GpuTexNoteCpuWrite) before and after it inflates, so a copy that reads that
// half later in the same CP frame re-checks it instead of using the host copy from before the write. Worker state
// (sub_82CFC8C8): *0x835569AC -> +28 write cursor, +24 bytes left in the current half. NX_NOLMCPUW=1 disables.
#include "../runtime/guest.h"
#include "../runtime/runtime.h"
#include <cstdlib>

namespace nx { void GpuTexNoteCpuWrite(uint32_t phys, uint32_t len); }  // native_graphics.cpp

extern "C" void __imp__sub_82CFC8C8(PPCContext& __restrict ctx, uint8_t* base);

extern "C" void sub_82CFC8C8(PPCContext& __restrict ctx, uint8_t* base) {
  static const bool off = getenv("NX_NOLIGHTMAPSYNC") != nullptr, nocpuw = getenv("NX_NOLMCPUW") != nullptr;
  static bool once = (nx::Log("nx: lightmap_stream_sync active (off=%d, cpu-write notes=%d)", (int)off, (int)!nocpuw), true); (void)once;
  // 2026-12-16: wait until done (5 s cap), not 250 ms. During loading the CP lagged > 250 ms; the worker then rewrote
  // scratch before the copies ran (PERF7: 828 snapshot uploads found live memory rewritten) and a later snapshot
  // replaced the one those copies needed -> wrong tiles baked into the atlas (green/black lightmaps). The worker is a
  // background thread: blocking it only delays streaming, as the real GPU would never be that far behind.
  if (!off) {
    int slices = 0; bool ok = false;
    while (!(ok = nx::GpuWaitForSubmitted(250)) && ++slices < 20) {}
    static int warned = 0;
    if (slices && warned++ < 30) nx::Log("nx: lightmap_stream_sync: GPU wait %s after %d x 250 ms", ok ? "finished" : "GAVE UP", slices);
  }
  uint32_t dst = 0, len = 0;
  if (!nocpuw) {
    uint32_t st = nx::rd32(0x835569ACu);
    if (st) { dst = nx::rd32(st + 28); len = nx::rd32(st + 24); }
    static int ln = 0;
    if (ln < 6) { ++ln; nx::Log("nx: lightmap worker writes %08X + %X (state %08X)", dst, len, st); }
    if (dst < 0xA0000000u || !len || len > (16u << 20)) len = 0;  // only the physical views map 1:1 to the GPU's addresses
    if (len) nx::GpuTexNoteCpuWrite(dst & 0x1FFFFFFFu, len);
  }
  __imp__sub_82CFC8C8(ctx, base);
  if (len) nx::GpuTexNoteCpuWrite(dst & 0x1FFFFFFFu, len);
}

// sub_82CC9C18(this): issues the GPU tile copies of the finished jobs from the current scratch half, then toggles the
// half (this+32 index, halves at this+36 / this+40, current at this+148). It returns at once while the worker is busy
// (this+152) or there are no jobs (this+124 == this+128). When it will issue, the worker is idle: both halves hold what
// every copy issued so far must read -> snapshot them for the texture cache (native_graphics.cpp LmSnapFor).
namespace nx { void GpuLmSnapshot(uint32_t phys, uint32_t len); }
extern "C" void __imp__sub_82CC9C18(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void sub_82CC9C18(PPCContext& __restrict ctx, uint8_t* base) {
  static const bool nosnap = getenv("NX_NOLMSNAP") != nullptr;
  const uint32_t o = ctx.r3.u32;
  if (!nosnap && o && nx::rd8(o + 152) == 0 && nx::rd32(o + 124) != nx::rd32(o + 128)) {
    uint32_t h0 = nx::rd32(o + 36), h1 = nx::rd32(o + 40), lo = h0 < h1 ? h0 : h1, half = h0 < h1 ? h1 - h0 : h0 - h1;
    static int ln = 0;
    if (ln < 4) { ++ln; nx::Log("nx: lightmap copies issue: halves %08X %08X (snapshot %08X + %X)", h0, h1, lo, half * 2); }
    if (lo >= 0xA0000000u && half && half <= (4u << 20)) nx::GpuLmSnapshot(lo & 0x1FFFFFFFu, half * 2);
  }
  __imp__sub_82CC9C18(ctx, base);
}

// NX_LMTRACE2 (diagnostic): the mesh loader's lightmap-UV stream copy (memcpy called from 82C9C124, stream in r28).
namespace nx { void LmTrace2Copy(uint32_t dst, uint32_t src, uint32_t len, uint32_t strm); }
extern "C" void __imp__sub_82E32EF0(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void sub_82E32EF0(PPCContext& __restrict ctx, uint8_t* base) {
  static const bool on = getenv("NX_LMTRACE2") != nullptr;
  if (on && (uint32_t)ctx.lr == 0x82C9C128u) nx::LmTrace2Copy(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r28.u32);
  if (on && ctx.r5.u32 >= 16 && ctx.r4.u32 > 0x10000 && nx::rd32(ctx.r4.u32) == 0x6B1AC563u) {
    static int n = 0;
    if (n++ < 40) {
      uint32_t src = ctx.r4.u32, len = ctx.r5.u32, z = 0; for (uint32_t i = 0; i + 4 <= len; i += 4) z += nx::rd32(src + i) == 0;
      uint32_t sp = ctx.r1.u32, ch[4] = {}; for (int i = 0; i < 4 && sp > 0x1000 && sp < 0xA0000000u; ++i) { uint32_t pv = nx::rd32(sp); if (pv <= sp || pv >= 0xA0000000u) break; ch[i] = nx::rd32(pv - 8); sp = pv; }
      nx::Log("nx: LMT2 memcpy of a 6B1AC563 resource: dst=%08X src=%08X len=%X (zero dwords %u, last 0x900 zero dwords %u) lr=%08X <- %08X <- %08X <- %08X",
              ctx.r3.u32, src, len, z, [&] { uint32_t c = 0; for (uint32_t i = len > 0x900 ? len - 0x900 : 0; i + 4 <= len; i += 4) c += nx::rd32(src + i) == 0; return c; }(), (uint32_t)ctx.lr, ch[0], ch[1], ch[2]);
    }
  }
  __imp__sub_82E32EF0(ctx, base);
}

// NX_LMTRACE2: zlib inflate inside the game (sub_82D9DF30, all zlib messages; sub_82D74500 is not it).
namespace nx { void LmTraceInflate(uint32_t strm, uint32_t flush, int32_t ret, const uint32_t pre[4], uint32_t lr); }
extern "C" void __imp__sub_82D9DF30(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void sub_82D9DF30(PPCContext& __restrict ctx, uint8_t* base) {
  static const bool on = getenv("NX_LMTRACE2") != nullptr;
  if (!on) { __imp__sub_82D9DF30(ctx, base); return; }
  uint32_t strm = ctx.r3.u32, flush = ctx.r4.u32, lr = (uint32_t)ctx.lr;
  uint32_t pre[4] = {strm ? nx::rd32(strm) : 0, strm ? nx::rd32(strm + 4) : 0, strm ? nx::rd32(strm + 12) : 0, strm ? nx::rd32(strm + 16) : 0};
  __imp__sub_82D9DF30(ctx, base);
  if (strm) nx::LmTraceInflate(strm, flush, ctx.r3.s32, pre, lr);
}
