// Debug: NX_WATCH=<physical hex>[:<size hex>] logs who allocates / writes / reads files into that physical range.
// The pages are made read-only in every view (A/C/E mirrors and the physical view) and re-armed every 50 ms by a
// background thread; a write faults, is logged (host RVA, a few host return RVAs, guest lr and guest back-chain),
// the range is made writable again and the write retried. Off unless NX_WATCH is set.
#include "kernel.h"
#include <windows.h>
#include <atomic>
#include <set>
#include <mutex>
#include <thread>
#include <map>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>

namespace nx {
namespace {
uint32_t g_lo = 0, g_hi = 0;
std::atomic<bool> g_armed{false};
std::atomic<int> g_hits{0};
std::atomic<uint64_t> g_pause_until{0};  // file reads into the range: stay writable (ReadFile fails on read-only pages)
const uint64_t kViewOff[4] = {0xA0000000ull, 0xC0000000ull, 0xE0000000ull, 0x100000000ull};

uint8_t* Base() { return GetMemory().Translate(0); }
void ProtectAll(DWORD prot) {
  uint8_t* b = Base();
  for (uint64_t o : kViewOff)
    for (uint32_t p = g_lo; p < g_hi; p += 4096) { DWORD old; VirtualProtect(b + o + p, 4096, prot, &old); }
}
uint64_t Rva(uint64_t a) { uint64_t m = (uint64_t)GetModuleHandleW(nullptr); return a >= m && a < m + 0x10000000 ? a - m : 0xFFFFFFFFull; }

LONG CALLBACK Veh(EXCEPTION_POINTERS* e) {
  auto* r = e->ExceptionRecord;
  if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
  uint8_t* a = (uint8_t*)r->ExceptionInformation[1]; uint8_t* b = Base();
  for (uint64_t o : kViewOff) {
    uint8_t* lo = b + o + g_lo;
    if (a < lo || a >= lo + (g_hi - g_lo)) continue;
    g_armed = false; ProtectAll(PAGE_READWRITE);
    int n = g_hits++;
    static std::mutex mu; static std::set<uint64_t> seen; bool fresh;
    { std::lock_guard lk(mu); fresh = seen.size() < 64 && seen.insert(Rva(e->ContextRecord->Rip) ^ ((uint64_t)(CurrentThread() && CurrentThread()->ctx ? (uint32_t)CurrentThread()->ctx->lr : 0) << 32)).second; }
    if (fresh || n % 100 == 0) {
      // Host return addresses by unwinding a copy of the faulting context.
      char chain[160] = ""; size_t cl = 0;
      CONTEXT c = *e->ContextRecord;
      for (int i = 0; i < 5; ++i) {
        DWORD64 ib; auto* fe = RtlLookupFunctionEntry(c.Rip, &ib, nullptr);
        if (!fe) break;
        void* hd; DWORD64 ef; RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, fe, &c, &hd, &ef, nullptr);
        if (!c.Rip) break;
        cl += snprintf(chain + cl, sizeof chain - cl, " %llX", (unsigned long long)Rva(c.Rip));
      }
      GuestThread* t = CurrentThread();
      std::string gs;
      if (t && t->ctx) {
        char q[24]; snprintf(q, sizeof q, " lr=%08X", (uint32_t)t->ctx->lr); gs += q;
        uint32_t sp = t->ctx->r1.u32;
        for (int i = 0; i < 6 && sp > 0x1000 && sp < 0xA0000000u; i++) {
          uint32_t prev = rd32(sp); if (prev <= sp || prev >= 0xA0000000u) break;
          snprintf(q, sizeof q, " %08X", rd32(prev - 8)); gs += q; sp = prev;
        }
      }
      Log("nx: WATCH write #%d phys=%08X view=%llX rip=%llX host:%s | thread %u%s", n, g_lo + (uint32_t)(a - lo),
          (unsigned long long)o, (unsigned long long)Rva(e->ContextRecord->Rip), chain, t ? t->id : 0, gs.c_str());
    }
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

struct Init {
  Init() {
    const char* s = getenv("NX_WATCH");
    if (!s) return;
    char* end; g_lo = strtoul(s, &end, 16) & ~0xFFFu; uint32_t size = *end == ':' ? strtoul(end + 1, nullptr, 16) : 0x1000;
    g_hi = (g_lo + size + 0xFFF) & ~0xFFFu;
    AddVectoredExceptionHandler(1, Veh);
    std::thread([] {
      while (!GetMemory().Translate(0)) Sleep(10);
      Sleep(500);
      for (;;) { if (GetTickCount64() >= g_pause_until) { ProtectAll(PAGE_READONLY); g_armed = true; } Sleep(50); }
    }).detach();
  }
} g_init;
}  // namespace

bool WatchOverlap(uint32_t phys, uint32_t len) { return g_hi && phys < g_hi && g_lo < phys + len; }
void WatchDisarm() { if (g_hi) { g_pause_until = GetTickCount64() + 3000; g_armed = false; ProtectAll(PAGE_READWRITE); } }

// ---------------------------------------------------------------------------------------------------------------
// NX_LMTRACE=1 (diagnostic, 2026-12-16): who writes the lightmap-UV vertex streams (F195DF3A draws, vfetch const 94).
// One mesh's stream is all zero in every capture (green floor). Every store into physical [lo,hi) (default
// 02000000-02200000) is trapped from startup: write fault -> record (host rip, guest lr + 3 back-chain lrs, 16-byte
// line) -> page writable + single-step -> page read-only again. File reads into the range are recorded too. At the
// first F195 draws the CP dumps, for zero and for good UV buffers, every writer and file read that touched them.
namespace {
struct LmKey { uint64_t rip; uint32_t g[4]; uint32_t tid; bool operator<(const LmKey& o) const { return memcmp(this, &o, sizeof *this) < 0; } };
struct LmFile { uint32_t phys, len, lr, frame; uint64_t off; std::wstring path; };
uint32_t g_lm_lo = 0, g_lm_hi = 0;
std::atomic<bool> g_lm_armed{false};
std::atomic<uint64_t> g_lm_faults{0};
std::mutex g_lm_mu;
std::map<LmKey, std::map<uint32_t, uint32_t>>* g_lm_w;  // key -> merged [start,end) intervals
std::vector<LmFile>* g_lm_files;
std::vector<uint8_t> g_lm_hostw;  // pages left writable during a file read
thread_local uint32_t t_lm_pend[8]; thread_local int t_lm_npend = 0;
void LmProt(uint32_t page, DWORD prot) {
  uint8_t* b = Base();
  for (uint64_t o : kViewOff) { DWORD old; VirtualProtect(b + o + ((uint64_t)page << 12), 4096, prot, &old); }
}
void LmAdd(std::map<uint32_t, uint32_t>& iv, uint32_t a, uint32_t e) {
  auto it = iv.upper_bound(a);
  if (it != iv.begin()) { auto pv = std::prev(it); if (pv->second >= a) { a = pv->first; e = std::max(e, pv->second); it = iv.erase(pv); } }
  while (it != iv.end() && it->first <= e) { e = std::max(e, it->second); it = iv.erase(it); }
  if (iv.size() < 20000) iv[a] = e;
}
LONG CALLBACK LmVeh(EXCEPTION_POINTERS* e) {
  auto* r = e->ExceptionRecord;
  if (r->ExceptionCode == EXCEPTION_SINGLE_STEP) {
    if (!t_lm_npend) return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < t_lm_npend; ++i) if (g_lm_armed && !g_lm_hostw[t_lm_pend[i] - (g_lm_lo >> 12)]) LmProt(t_lm_pend[i], PAGE_READONLY);
    t_lm_npend = 0; e->ContextRecord->EFlags &= ~0x100u; return EXCEPTION_CONTINUE_EXECUTION;
  }
  if (!g_lm_armed || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
  uint8_t* a = (uint8_t*)r->ExceptionInformation[1]; uint8_t* b = Base();
  for (uint64_t o : kViewOff) {
    uint8_t* lo = b + o + g_lm_lo;
    if (a < lo || a >= lo + (g_lm_hi - g_lm_lo)) continue;
    uint32_t phys = g_lm_lo + (uint32_t)(a - lo), page = phys >> 12;
    PagesInvalidate(page << 12, 4096);  // the GPU page tracker must see this write too
    LmKey k{}; k.rip = Rva(e->ContextRecord->Rip);
    GuestThread* t = CurrentThread();
    if (t && t->ctx) {
      k.tid = t->id; k.g[0] = (uint32_t)t->ctx->lr; uint32_t sp = t->ctx->r1.u32;
      for (int i = 1; i < 4 && sp > 0x1000 && sp < 0xA0000000u; i++) { uint32_t prev = rd32(sp); if (prev <= sp || prev >= 0xA0000000u) break; k.g[i] = rd32(prev - 8); sp = prev; }
    }
    { std::lock_guard lk(g_lm_mu); LmAdd((*g_lm_w)[k], phys & ~15u, (phys & ~15u) + 16); }
    if (++g_lm_faults > 6000000) { g_lm_armed = false; Log("nx: LMTRACE fault budget hit, disarmed"); }
    LmProt(page, PAGE_READWRITE);
    if (t_lm_npend < 8) t_lm_pend[t_lm_npend++] = page;
    e->ContextRecord->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
struct LmInit {
  LmInit() {
    const char* s = getenv("NX_LMTRACE"); if (!s) return;
    g_lm_lo = 0x02000000; g_lm_hi = 0x02200000;
    if (strchr(s, ':')) { char* end; g_lm_lo = strtoul(s, &end, 16) & ~0xFFFu; g_lm_hi = (strtoul(end + 1, nullptr, 16) + 0xFFF) & ~0xFFFu; }
    g_lm_w = new std::map<LmKey, std::map<uint32_t, uint32_t>>(); g_lm_files = new std::vector<LmFile>();
    g_lm_hostw.assign((g_lm_hi - g_lm_lo) >> 12, 0);
    AddVectoredExceptionHandler(1, LmVeh);
    std::thread([] {
      while (!GetMemory().Translate(0)) Sleep(1);
      for (uint32_t p = g_lm_lo >> 12; p < g_lm_hi >> 12; ++p) LmProt(p, PAGE_READONLY);
      g_lm_armed = true; Log("nx: LMTRACE armed %08X-%08X", g_lm_lo, g_lm_hi);
    }).detach();
  }
} g_lm_init;
void LmDumpRange(const char* tag, uint32_t a, uint32_t len) {
  std::lock_guard lk(g_lm_mu);
  Log("nx: LMTRACE %s %08X-%08X (faults so far %llu)", tag, a, a + len, (unsigned long long)g_lm_faults.load());
  for (auto& f : *g_lm_files) if (f.phys < a + len && a < f.phys + f.len)
    Log("nx: LMTRACE   file-read %08X+%X off=%llX lr=%08X frame=%u %ls", f.phys, f.len, (unsigned long long)f.off, f.lr, f.frame, f.path.c_str());
  int n = 0;
  for (auto& [k, iv] : *g_lm_w) {
    uint32_t bytes = 0, first = 0, last = 0;
    for (auto& [s, e2] : iv) { uint32_t s2 = std::max(s, a), e3 = std::min(e2, a + len); if (s2 < e3) { if (!bytes) first = s2; bytes += e3 - s2; last = e3; } }
    if (!bytes || n++ >= 40) continue;
    uint32_t tot = 0; for (auto& [s, e2] : iv) tot += e2 - s;
    Log("nx: LMTRACE   writer rip=exe+%llX t%u lr=%08X <- %08X <- %08X <- %08X : %X bytes here (%08X-%08X), %X bytes total", (unsigned long long)k.rip, k.tid, k.g[0], k.g[1], k.g[2], k.g[3], bytes, first, last, tot);
  }
}
}  // namespace

void LmTraceFileRead(uint32_t phys, uint32_t len, const wchar_t* path, uint64_t off, uint32_t lr, uint32_t frame, bool begin) {
  if (!g_lm_hi || !len || phys >= g_lm_hi || phys + len <= g_lm_lo) return;
  uint32_t p0 = std::max(phys, g_lm_lo) >> 12, p1 = (std::min(phys + len, g_lm_hi) + 0xFFF) >> 12;
  if (begin) {
    { std::lock_guard lk(g_lm_mu); if (g_lm_files->size() < 200000) g_lm_files->push_back({phys, len, lr, frame, off, path ? path : L""}); }
    for (uint32_t p = p0; p < p1; ++p) { g_lm_hostw[p - (g_lm_lo >> 12)] = 1; LmProt(p, PAGE_READWRITE); }
  } else {
    for (uint32_t p = p0; p < p1; ++p) { g_lm_hostw[p - (g_lm_lo >> 12)] = 0; if (g_lm_armed) LmProt(p, PAGE_READONLY); }
  }
}
// CP thread, every F195DF3A draw: regs = the register file.
void LmTraceDraw(const uint32_t* regs, uint32_t frame) {
  if (!g_lm_hi) return;
  static std::set<uint32_t> seen; static int nz = 0, ng = 0; static uint32_t first_frame = 0;
  if (!first_frame) first_frame = frame;
  if (g_lm_armed && frame > first_frame + 900) {
    g_lm_armed = false;
    for (uint32_t p = g_lm_lo >> 12; p < g_lm_hi >> 12; ++p) { PagesInvalidate(p << 12, 4096); LmProt(p, PAGE_READWRITE); }
    Log("nx: LMTRACE disarmed at frame %u (%llu faults)", frame, (unsigned long long)g_lm_faults.load());
  }
  uint32_t d0 = regs[0x4800 + 94 * 2], d1 = regs[0x4800 + 94 * 2 + 1];
  if ((d0 & 3) != 3) return;
  uint32_t a = d0 & 0x1FFFFFFC, sz = std::min<uint32_t>(((d1 >> 2) & 0xFFFFFF) * 4, 0x10000);
  if (!sz || !seen.insert(a).second) return;
  const uint8_t* m = Base() + 0x100000000ull + a; bool zero = true;
  for (uint32_t i = 0; i < sz && zero; ++i) zero = m[i] == 0;
  uint32_t p0 = regs[0x4800 + 95 * 2] & 0x1FFFFFFC, ps = ((regs[0x4800 + 95 * 2 + 1] >> 2) & 0xFFFFFF) * 4;
  Log("nx: LMTRACE uv-stream %08X+%X %s frame=%u (pos stream %08X+%X)", a, sz, zero ? "ZERO" : "ok", frame, p0, ps);
  if (zero ? nz++ < 6 : ng++ < 4) {
    LmDumpRange(zero ? "ZERO uv stream" : "good uv stream", a, sz);
    LmDumpRange("  its position stream", p0, std::min<uint32_t>(ps, 0x10000));
    LmDumpRange("  gap before uv stream", a >= 0x800 ? a - 0x800 : 0, 0x800);
  }
}

// NX_LMTRACE2=1 (diagnostic): the mesh loader (sub_82C9B0B8) copies the lightmap-UV stream from the mesh resource
// blob with memcpy (lr 82C9C128). Log every file read (guest VA) and, for copies whose source is all zero, the blob,
// its zero runs, the file reads that covered it and the last reads before it; dump the blob to lmt2_blob_N.bin.
namespace {
struct Rd { uint32_t va, len; uint64_t off; uint32_t frame; std::wstring path; };
std::vector<Rd>* g_rd; std::mutex g_rd_mu;
bool Lmt2() { static const bool on = getenv("NX_LMTRACE2") != nullptr; return on; }
}
void LmTrace2Read(uint32_t va, uint32_t len, const wchar_t* path, uint64_t off) {
  if (!Lmt2()) return;
  std::lock_guard lk(g_rd_mu); if (!g_rd) g_rd = new std::vector<Rd>();
  if (g_rd->size() < 400000) g_rd->push_back({va, len, off, GraphicsFrameCount(), path ? path : L""});
}
void LmTrace2Copy(uint32_t dst, uint32_t src, uint32_t len, uint32_t strm) {
  static int nz = 0, ok = 0;
  bool zero = len > 0; for (uint32_t i = 0; i < len && zero; i += 4) zero = rd32(src + i) == 0;
  uint32_t blob = rd32(strm + 28), bsz = rd32(strm + 8), cur = rd32(strm + 12);
  if (zero ? nz >= 8 : ok >= 12) return;
  int idx = zero ? nz++ : ok++;
  Log("nx: LMT2 uv copy %s dst=%08X src=%08X len=%X | stream %08X blob=%08X size=%X cur=%08X (src at blob+%X) frame=%u", zero ? "ZERO" : "ok", dst, src, len, strm, blob, bsz, cur, src - blob, GraphicsFrameCount());
  if (!zero && idx >= 3) return;
  if (bsz > (64u << 20) || blob < 0x1000) return;
  // zero runs of the blob (>= 64 bytes, 16-byte granularity)
  std::string zr; int nr = 0; uint32_t run = 0;
  for (uint32_t o = 0; o + 16 <= bsz; o += 16) {
    bool z = rd32(blob + o) == 0 && rd32(blob + o + 4) == 0 && rd32(blob + o + 8) == 0 && rd32(blob + o + 12) == 0;
    if (z) { if (!run) run = o + 1; } 
    if ((!z || o + 32 > bsz) && run) { uint32_t s0 = run - 1, e0 = z ? o + 16 : o; if (e0 - s0 >= 64 && nr++ < 60) { char q[40]; snprintf(q, sizeof q, " %X-%X", s0, e0); zr += q; } run = 0; }
  }
  Log("nx: LMT2   blob zero runs (%d):%s", nr, zr.c_str());
  { void LmTraceInflateDump(uint32_t a, uint32_t len); LmTraceInflateDump(blob, bsz); }
  { char nm[64]; snprintf(nm, sizeof nm, "lmt2_blob_%s%d.bin", zero ? "zero" : "ok", idx);
    if (FILE* f = fopen(nm, "wb")) { std::vector<uint8_t> b(bsz); for (uint32_t i = 0; i < bsz; ++i) b[i] = GetMemory().Translate(blob)[i]; fwrite(b.data(), 1, bsz, f); fclose(f); } }
  std::lock_guard lk(g_rd_mu);
  if (!g_rd) return;
  for (auto& r : *g_rd) if (r.va < blob + bsz && blob < r.va + r.len)
    Log("nx: LMT2   read covers blob: va=%08X+%X off=%llX frame=%u %ls", r.va, r.len, (unsigned long long)r.off, r.frame, r.path.c_str());
  size_t n = g_rd->size();
  for (size_t i = n > 25 ? n - 25 : 0; i < n; ++i) { auto& r = (*g_rd)[i];
    Log("nx: LMT2   recent read #%zu va=%08X+%X off=%llX frame=%u %ls", i, r.va, r.len, (unsigned long long)r.off, r.frame, r.path.c_str()); }
}

// NX_LMTRACE3=1 (diagnostic): after every NtReadFile from globals_models.bnk.dat, trap all guest stores into the
// read buffer's pages for 3 s (single-step re-protect) and then log who wrote where (offsets from the buffer start).
namespace {
struct L3Reg { uint32_t va, len, lo, hi; uint64_t off, t0; int id; std::map<LmKey, std::map<uint32_t, uint32_t>> w; uint8_t head[32]; };
std::mutex g_l3_mu; std::vector<L3Reg*> g_l3; std::atomic<int> g_l3_n{0};
thread_local uint32_t t_l3_pend[8]; thread_local int t_l3_np = 0;
bool L3() { static const bool on = getenv("NX_LMTRACE3") != nullptr; return on; }
void L3Prot(uint32_t lo, uint32_t hi, DWORD prot) { DWORD old; VirtualProtect(GetMemory().Translate(lo), hi - lo, prot, &old); }
L3Reg* L3Find(uint32_t va) { for (auto* r : g_l3) if (va >= r->lo && va < r->hi) return r; return nullptr; }
void L3Dump(L3Reg* r) {
  Log("nx: LMT3 region #%d va=%08X+%X off=%llX head=%02X%02X%02X%02X%02X%02X%02X%02X writers=%zu", r->id, r->va, r->len, (unsigned long long)r->off,
      r->head[0], r->head[1], r->head[2], r->head[3], r->head[4], r->head[5], r->head[6], r->head[7], r->w.size());
  int n = 0;
  for (auto& [k, iv] : r->w) {
    if (n++ >= 12) break;
    std::string q; int m = 0; uint32_t tot = 0;
    for (auto& [a, e] : iv) { tot += e - a; if (m++ < 8) { char b[40]; snprintf(b, sizeof b, " %X-%X", a - r->va, e - r->va); q += b; } }
    Log("nx: LMT3   rip=exe+%llX t%u lr=%08X <- %08X <- %08X <- %08X : %X bytes, %zu runs (rel):%s", (unsigned long long)k.rip, k.tid, k.g[0], k.g[1], k.g[2], k.g[3], tot, iv.size(), q.c_str());
  }
}
LONG CALLBACK L3Veh(EXCEPTION_POINTERS* e) {
  auto* r = e->ExceptionRecord;
  if (r->ExceptionCode == EXCEPTION_SINGLE_STEP) {
    if (!t_l3_np) return EXCEPTION_CONTINUE_SEARCH;
    { std::lock_guard lk(g_l3_mu); for (int i = 0; i < t_l3_np; ++i) if (L3Find(t_l3_pend[i])) L3Prot(t_l3_pend[i], t_l3_pend[i] + 4096, PAGE_READONLY); }
    t_l3_np = 0; e->ContextRecord->EFlags &= ~0x100u; return EXCEPTION_CONTINUE_EXECUTION;
  }
  if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
  uint8_t* a = (uint8_t*)r->ExceptionInformation[1]; uint8_t* b = Base();
  if (a < b || a >= b + 0x100000000ull) return EXCEPTION_CONTINUE_SEARCH;
  uint32_t va = (uint32_t)(a - b);
  std::lock_guard lk(g_l3_mu);
  L3Reg* rg = L3Find(va); if (!rg) return EXCEPTION_CONTINUE_SEARCH;
  LmKey k{}; k.rip = Rva(e->ContextRecord->Rip);
  GuestThread* t = CurrentThread();
  if (t && t->ctx) {
    k.tid = t->id; k.g[0] = (uint32_t)t->ctx->lr; uint32_t sp = t->ctx->r1.u32;
    for (int i = 1; i < 4 && sp > 0x1000 && sp < 0xA0000000u; i++) { uint32_t prev = rd32(sp); if (prev <= sp || prev >= 0xA0000000u) break; k.g[i] = rd32(prev - 8); sp = prev; }
  }
  auto& iv = rg->w[k]; LmAdd(iv, va & ~15u, (va & ~15u) + 16);
  uint32_t pg = va & ~0xFFFu; L3Prot(pg, pg + 4096, PAGE_READWRITE);
  if (t_l3_np < 8) t_l3_pend[t_l3_np++] = pg;
  e->ContextRecord->EFlags |= 0x100u;
  return EXCEPTION_CONTINUE_EXECUTION;
}
void L3Expire(bool all) {
  std::lock_guard lk(g_l3_mu);
  for (size_t i = 0; i < g_l3.size();) {
    L3Reg* r = g_l3[i];
    if (all || GetTickCount64() - r->t0 > 3000) { L3Prot(r->lo, r->hi, PAGE_READWRITE); L3Dump(r); delete r; g_l3.erase(g_l3.begin() + i); }
    else ++i;
  }
}
}  // namespace
// Before a host write (ReadFile) into [va, va+len): end overlapping trap regions. after=true: start a new one.
void LmTrace3Read(uint32_t va, uint32_t len, const wchar_t* path, uint64_t off, bool after) {
  if (!L3() || !len) return;
  static bool init = [] { AddVectoredExceptionHandler(1, L3Veh); std::thread([] { for (;;) { Sleep(200); L3Expire(false); } }).detach(); return true; }(); (void)init;
  uint32_t lo = va & ~0xFFFu, hi = (va + len + 0xFFF) & ~0xFFFu;
  if (!after) {
    std::lock_guard lk(g_l3_mu);
    for (size_t i = 0; i < g_l3.size();) { L3Reg* r = g_l3[i]; if (r->lo < hi && lo < r->hi) { L3Prot(r->lo, r->hi, PAGE_READWRITE); L3Dump(r); delete r; g_l3.erase(g_l3.begin() + i); } else ++i; }
    return;
  }
  if (!path || !wcsstr(path, L"globals_models") || g_l3_n >= 400) return;
  L3Reg* r = new L3Reg(); r->va = va; r->len = len; r->lo = lo; r->hi = hi; r->off = off; r->t0 = GetTickCount64(); r->id = g_l3_n++;
  memcpy(r->head, GetMemory().Translate(va), 32);
  std::lock_guard lk(g_l3_mu); g_l3.push_back(r); L3Prot(lo, hi, PAGE_READONLY);
}

// NX_LMTRACE2: zlib inflate (sub_82D74500) calls, ring of the last 4096; errors logged at once; dumped for ZERO UV copies.
namespace {
struct Inf { uint32_t strm, in0, ain0, out0, aout0, in1, ain1, out1, aout1, flush, tid, lr; int32_t ret; uint32_t frame; };
Inf g_inf[4096]; std::atomic<uint32_t> g_inf_n{0}; std::mutex g_inf_mu;
}
void LmTraceInflate(uint32_t strm, uint32_t flush, int32_t ret, const uint32_t pre[4], uint32_t lr) {
  if (!Lmt2()) return;
  Inf r{strm, pre[0], pre[1], pre[2], pre[3], rd32(strm), rd32(strm + 4), rd32(strm + 12), rd32(strm + 16), flush, CurrentThread() ? CurrentThread()->id : 0, lr, ret, GraphicsFrameCount()};
  { std::lock_guard lk(g_inf_mu); g_inf[g_inf_n++ & 4095] = r; }
  if (ret == -5 || (ret == 0 && r.ain1 == 0 && r.aout1 != 0 && flush == 4)) {
    static std::atomic<int> nb{0};
    if (nb++ < 300) Log("nx: LMT2 INFLATE short ret=%d strm=%08X in %08X+%X -> out %08X+%X (after: in +%X left, out %08X +%X left, total_out %X) flush=%u t%u lr=%08X frame=%u", ret, strm, r.in0, r.ain0, r.out0, r.aout0, r.ain1, r.out1, r.aout1, rd32(strm + 20), flush, r.tid, lr, r.frame);
  }
  if (ret < 0 && ret != -5) {
    static std::atomic<int> n{0};
    if (n++ < 200) { uint32_t msg = rd32(strm + 24); char m[64] = ""; if (msg) for (int i = 0; i < 63; ++i) { m[i] = (char)GetMemory().Translate(msg)[i]; if (!m[i]) break; }
      Log("nx: LMT2 INFLATE ERROR ret=%d msg='%s' strm=%08X in %08X+%X -> out %08X+%X (after: in %08X+%X out %08X+%X) flush=%u t%u lr=%08X frame=%u", ret, m, strm, r.in0, r.ain0, r.out0, r.aout0, r.in1, r.ain1, r.out1, r.aout1, flush, r.tid, lr, r.frame); }
  }
}
void LmTraceInflateDump(uint32_t a, uint32_t len) {
  std::lock_guard lk(g_inf_mu);
  uint32_t n = g_inf_n.load();
  for (uint32_t i = n > 4096 ? n - 4096 : 0; i < n; ++i) { const Inf& r = g_inf[i & 4095];
    uint32_t o0 = r.out0, o1 = r.out1;  // bytes written [o0, o1)
    static int dumped = 0; if (dumped > 400) break;
    if (i + 150 >= n || (o0 < a + len + 0x100 && a < o1 + 0x100))
      if (++dumped <= 400)
      Log("nx: LMT2   inflate #%u ret=%d strm=%08X in %08X+%X -> out %08X+%X | after in %08X+%X out %08X+%X (wrote %X) flush=%u t%u lr=%08X frame=%u",
          i, r.ret, r.strm, r.in0, r.ain0, r.out0, r.aout0, r.in1, r.ain1, r.out1, r.aout1, o1 - o0, r.flush, r.tid, r.lr, r.frame);
  }
}
}  // namespace nx
