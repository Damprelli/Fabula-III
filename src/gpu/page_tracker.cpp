// Physical-page write tracking for GPU caches (the approach of Xenia's SharedMemory watches): a cache protects the 4 KB
// pages of a range BEFORE reading it (read-only in every view that aliases physical memory: A/C/E mirrors, the physical
// view and the low 16 MB at 0x7F000000) and keeps the epoch PagesProtect returned. The first write to a protected page
// faults; the handler stamps the page with a new epoch, makes it writable again and retries the write. The cached copy
// is still exact while every page is protected and none was written after the cache's epoch (PagesCleanSince).
//
// Epochs, not a clean bit: a per-page "protected" bit alone says only "not written since the last protect by anyone".
// Two cache entries over one page (index rings drawn with different counts, vertex keys, textures) broke that: entry X
// uploads, the guest rewrites the page, entry Y re-protects it, and X looked clean with stale data (single-frame
// whole-screen garbage, the flicker that kept this off until 2026-12-11).
//
// Host syscalls that write guest memory (ReadFile) fail on read-only pages instead of faulting: they call
// PagesInvalidate first and retry on ERROR_NOACCESS (the CP may re-protect a page in between).
// On by default; NX_NOPAGETRACK=1 turns it off (every cache then hashes as before).
#include "../kernel/kernel.h"
#include "../core/memory.h"
#include "../runtime/runtime.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <intrin.h>

namespace nx {

// NX_ATLASWATCH=1 (diagnostic): who writes the lightmap atlases (0C3AF000/0C64F000, 2 MB each) besides the bake
// write-back. Write faults on protected atlas pages = CPU writes (guest code or host memset); PagesInvalidate callers
// over the atlas = host writers (ReadFile, write-back). Logs the host RIP / caller as an offset in fable3.exe (.map).
uint32_t GraphicsFrameCount();
namespace {
bool AtlasWatch() { static const bool on = getenv("NX_ATLASWATCH") != nullptr; return on; }
bool InAtlas(uint32_t phys) { phys &= 0x1FFFFFFF; return (phys >= 0x0C3AF000u && phys < 0x0C5AF000u) || (phys >= 0x0C64F000u && phys < 0x0C84F000u); }
std::atomic<int> g_aw_n{0};
void AtlasWatchLog(const char* what, uint32_t phys, uint64_t rip, uint32_t len) {
  static std::atomic<uint64_t> rips[64]; static std::atomic<int> cnt[64];  // first 20 events per distinct RIP
  int k = 0; for (; k < 64; ++k) { uint64_t z = 0; if (rips[k].load() == rip || rips[k].compare_exchange_strong(z, rip) || rips[k].load() == rip) break; }
  if (k < 64 && cnt[k].fetch_add(1) >= 20) return;
  if (g_aw_n.fetch_add(1) >= 4000) return;
  uint64_t base = (uint64_t)GetModuleHandleW(nullptr);
  Log("nx: ATLASWATCH %s phys=%08X len=%X rip=exe+%llX frame=%u", what, phys, len, (unsigned long long)(rip - base), GraphicsFrameCount());
}
}  // namespace
namespace {
constexpr uint32_t kPages = 0x20000000u >> 12;
const uint64_t kViewOff[4] = {0xA0000000ull, 0xC0000000ull, 0xE0000000ull, 0x100000000ull};
constexpr uint32_t kLow7F = 0x01000000u >> 12;  // pages of physical mirrored at 0x7F000000
std::atomic<uint8_t> g_state[kPages];     // 1 = read-only (no write since it was protected), 0 = writable
std::atomic<uint8_t> g_tracked[kPages];   // 1 = protected at least once (a write fault on it is ours)
std::atomic<uint32_t> g_dirty[kPages];    // epoch of the last write fault / invalidation
std::atomic<uint32_t> g_epoch{1};
SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<bool> g_veh{false};
std::atomic<uint64_t> g_faults{0}, g_prot_pages{0}, g_prot_calls{0};

bool Off() {
  static const bool off = getenv("NX_NOPAGETRACK") != nullptr;  // 2026-12-16: on (flicker was NX_60FPS on logo screens; 0 FLICKER events with it on, CP us/draw 7.1 -> 3.4)
  return off;
}

// All views of physical pages [p0, p0+n). false = some VirtualProtect failed (logged).
bool SetProt(uint32_t p0, uint32_t n, DWORD prot) {
  uint8_t* b = GetMemory().base(); bool ok = true;
  auto one = [&](uint8_t* a, SIZE_T sz) {
    DWORD old;
    if (VirtualProtect(a, sz, prot, &old)) return;
    for (SIZE_T i = 0; i < sz; i += 4096) if (!VirtualProtect(a + i, 4096, prot, &old)) {
      ok = false; static std::atomic<int> w{0}; if (w++ < 10) Log("nx: page_tracker VirtualProtect failed at %p (err %lu)", (void*)(a + i), GetLastError()); }
  };
  for (uint64_t o : kViewOff) one(b + o + ((uint64_t)p0 << 12), (SIZE_T)n << 12);
  // 0x7F000000-0x7FFFFFFF also aliases physical 0x00000000-0x00FFFFFF (Xenia's layout).
  if (p0 < kLow7F) { uint32_t m = std::min(n, kLow7F - p0); one(b + 0x7F000000ull + ((uint64_t)p0 << 12), (SIZE_T)m << 12); }
  return ok;
}

LONG CALLBACK Veh(EXCEPTION_POINTERS* e) {
  auto* r = e->ExceptionRecord;
  if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
  uint8_t* a = (uint8_t*)r->ExceptionInformation[1]; uint8_t* b = GetMemory().base();
  if (!b) return EXCEPTION_CONTINUE_SEARCH;
  for (int v = 0; v < 5; ++v) {
    uint8_t* lo = b + (v < 4 ? kViewOff[v] : 0x7F000000ull); uint32_t span = v < 4 ? 0x20000000u : 0x01000000u;
    if (a < lo || a >= lo + span) continue;
    uint32_t page = (uint32_t)((a - lo) >> 12);
    if (!g_tracked[page].load(std::memory_order_acquire)) return EXCEPTION_CONTINUE_SEARCH;
    AcquireSRWLockExclusive(&g_lock);
    // Dirty (new epoch) before writable. A second thread that faulted on the same page while the first one was
    // unprotecting it finds state 0: the page is (being made) writable, retry its write too.
    if (g_state[page].load() == 1) { g_dirty[page].store(++g_epoch); g_state[page].store(0, std::memory_order_release); ++g_faults; }
    if (AtlasWatch() && InAtlas(page << 12)) AtlasWatchLog("cpu-write", (page << 12) | (uint32_t)((uintptr_t)a & 0xFFF), e->ContextRecord->Rip, 0);
    bool ok = SetProt(page, 1, PAGE_READWRITE);  // also repairs a page left partly read-only by a failed protect
    ReleaseSRWLockExclusive(&g_lock);
    return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
void Range(uint32_t phys, uint32_t len, uint32_t& p0, uint32_t& p1) {
  phys &= 0x1FFFFFFF; p0 = phys >> 12; p1 = (uint32_t)std::min<uint64_t>(((uint64_t)phys + len + 0xFFF) >> 12, kPages);
}
}  // namespace

bool PagesEnabled() { return !Off(); }

// Call BEFORE reading [phys, phys+len): a write during or after the read faults and stamps a later epoch.
uint32_t PagesProtect(uint32_t phys, uint32_t len) {
  if (Off() || !len) return 0;
  if (!g_veh.exchange(true)) AddVectoredExceptionHandler(1, Veh);
  uint32_t p0, p1; Range(phys, len, p0, p1);
  AcquireSRWLockExclusive(&g_lock);
  uint32_t ep = ++g_epoch;  // pages already protected have no write since their own (earlier) protect: dirty < ep
  for (uint32_t p = p0; p < p1;) {
    if (g_state[p].load() == 1) { ++p; continue; }
    uint32_t q = p; while (q < p1 && g_state[q].load() != 1) { g_tracked[q].store(1, std::memory_order_release); ++q; }
    if (SetProt(p, q - p, PAGE_READONLY)) for (uint32_t k = p; k < q; ++k) g_state[k].store(1, std::memory_order_release);
    else { SetProt(p, q - p, PAGE_READWRITE); ep = 0; }  // could not protect: leave writable, nothing is "clean since"
    g_prot_pages += q - p; ++g_prot_calls; p = q;
  }
  ReleaseSRWLockExclusive(&g_lock);
  return ep;
}
// True when every page of the range is still read-only and none was written after PagesProtect returned `epoch`.
bool PagesCleanSince(uint32_t phys, uint32_t len, uint32_t epoch) {
  if (Off() || !epoch || !len) return false;
  uint32_t p0, p1; Range(phys, len, p0, p1);
  for (uint32_t p = p0; p < p1; ++p)
    if (g_state[p].load(std::memory_order_acquire) != 1 || g_dirty[p].load(std::memory_order_relaxed) >= epoch) return false;
  return true;
}
void PagesInvalidate(uint32_t phys, uint32_t len) {
  if (Off() || !len || !g_veh.load()) return;
  if (AtlasWatch() && (InAtlas(phys) || InAtlas(phys + len - 1))) AtlasWatchLog("invalidate", phys & 0x1FFFFFFF, (uint64_t)_ReturnAddress(), len);
  uint32_t p0, p1; Range(phys, len, p0, p1);
  AcquireSRWLockExclusive(&g_lock);
  for (uint32_t p = p0; p < p1;) {
    if (g_state[p].load() != 1) { ++p; continue; }
    uint32_t ep = ++g_epoch, q = p;
    while (q < p1 && g_state[q].load() == 1) { g_dirty[q].store(ep); g_state[q].store(0, std::memory_order_release); ++q; }
    SetProt(p, q - p, PAGE_READWRITE); p = q;
  }
  ReleaseSRWLockExclusive(&g_lock);
}
uint64_t PagesFaults() { return g_faults.load(); }
uint64_t PagesProtectedPages() { return g_prot_pages.load(); }
uint64_t PagesProtectCalls() { return g_prot_calls.load(); }
}  // namespace nx
