// Native runtime: xboxkrnl memory, objects, Rtl*, Ex*, C runtime imports.
#define NOMINMAX
#include "kernel.h"
#include <windows.h>
#include <string>
#include <algorithm>

using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

// ------------------------------------------------------------------ virtual memory
namespace { constexpr uint32_t KX_LARGE = 0x20000000, KX_16MB = 0x10000000;
}
NX_IMPORT(NtAllocateVirtualMemory) {   // (base_ptr, size_ptr, type, protect, debug)
  auto& mem = GetMemory();
  uint32_t gbase = rd32(A(3).u32), size = rd32(A(4).u32), type = A(5).u32;
  bool commit = (type & MEM_COMMIT) != 0, reserve = (type & MEM_RESERVE) != 0;
  if (!size) { ret(ctx, X_STATUS_INVALID_PARAMETER); return; }
  Heap* h;
  if (gbase) h = &mem.HeapFor(gbase);
  else h = (type & (KX_LARGE | KX_16MB)) ? &mem.v40000000 : &mem.v00000000;
  uint32_t pg = h->page_size();
  uint32_t asz = (size + pg - 1) & ~(pg - 1);
  uint32_t out = 0;
  if (gbase) {
    uint32_t bb, bs; bool bc;
    if (h->Query(gbase, &bb, &bs, &bc)) {   // inside an existing reservation: commit a sub-range
      if (commit) h->Commit(gbase & ~(pg - 1), asz);
      out = gbase;
    } else {
      if (!h->AllocFixed(gbase, asz, commit && !reserve ? true : commit)) { ret(ctx, X_STATUS_UNSUCCESSFUL); return; }
      out = gbase & ~(pg - 1);
    }
  } else {
    out = h->Alloc(asz, (type & KX_LARGE) ? 0x10000 : pg, commit, (type & MEM_TOP_DOWN) != 0);
    if (!out) { ret(ctx, X_STATUS_NO_MEMORY); return; }
  }
  if (commit) memset(host(out), 0, 0);   // pages are fresh/zeroed by the OS on commit
  wr32(A(3).u32, out); wr32(A(4).u32, asz);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtFreeVirtualMemory) {       // (base_ptr, size_ptr, type, unused)
  auto& mem = GetMemory();
  uint32_t gbase = rd32(A(3).u32), type = A(5).u32;
  Heap& h = mem.HeapFor(gbase);
  uint32_t freed = 0;
  if (type & MEM_RELEASE) { if (!h.Release(gbase, &freed)) { ret(ctx, X_STATUS_UNSUCCESSFUL); return; } }
  else if (type & MEM_DECOMMIT) { h.Decommit(gbase, rd32(A(4).u32)); freed = rd32(A(4).u32); }
  wr32_opt(A(4).u32, freed);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtQueryVirtualMemory) {      // (gbase, info_ptr)
  auto& mem = GetMemory();
  uint32_t addr = A(3).u32, info = A(4).u32;
  uint32_t bb = 0, bs = 0; bool bc = false;
  bool found = mem.HeapFor(addr).Query(addr, &bb, &bs, &bc);
  memset(host(info), 0, 28);
  if (!found) { wr32(info, addr & ~0xFFFu); wr32(info + 12, 0x1000); wr32(info + 16, 0x10000); ret(ctx, X_STATUS_SUCCESS); return; }
  wr32(info + 0, bb); wr32(info + 4, bb); wr32(info + 8, 0x04); wr32(info + 12, bs);
  wr32(info + 16, bc ? MEM_COMMIT : MEM_RESERVE); wr32(info + 20, bc ? 0x04 : 0); wr32(info + 24, 0x20000);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(MmAllocatePhysicalMemoryEx) {  // (type, size, protect, min, max, alignment)
  uint32_t size = A(4).u32, prot = A(5).u32, align = A(8).u32;
  uint32_t view = (prot & KX_16MB) ? 0xC0000000 : (prot & KX_LARGE) ? 0xA0000000 : 0xE0000000;
  uint32_t a = GetMemory().AllocPhysical(size, align ? align : 4096, view);
  if (a && WatchOverlap(GetMemory().PhysicalOf(a), size)) Log("nx: WATCH MmAllocatePhysicalMemoryEx -> %08X size=%X lr=%08X", a, size, (uint32_t)ctx.lr);
  if (!a) { static int n = 0; if (n++ < 20) Log("nx: MmAllocatePhysicalMemoryEx FAILED size=%X prot=%X align=%X min=%X max=%X lr=%08X", size, prot, align, A(6).u32, A(7).u32, (uint32_t)ctx.lr); }
  ret(ctx, a);
}
NX_IMPORT(MmFreePhysicalMemory) {   // (type, gbase)
  auto& mem = GetMemory();
  uint32_t p = mem.PhysicalOf(A(4).u32);
  mem.physical.Release(p);
}
NX_IMPORT(MmGetPhysicalAddress) { ret(ctx, GetMemory().PhysicalOf(A(3).u32)); }
NX_IMPORT(MmQueryAddressProtect) { ret(ctx, 0x04); }
NX_IMPORT(MmSetAddressProtect) {}
NX_IMPORT(MmQueryAllocationSize) {
  uint32_t bb, bs; bool bc;
  ret(ctx, GetMemory().HeapFor(A(3).u32).Query(A(3).u32, &bb, &bs, &bc) ? bs : 0);
}
NX_IMPORT(MmQueryStatistics) { ret(ctx, X_STATUS_SUCCESS); }
NX_IMPORT(MmMapIoSpace) { ret(ctx, A(4).u32); }

// ------------------------------------------------------------------ Ex / Ob
NX_IMPORT(ExAllocatePoolTypeWithTag) { ret(ctx, SystemAlloc(A(3).u32)); }
NX_IMPORT(ExFreePool) { SystemFree(A(3).u32); }
static std::vector<uint32_t> g_terminate_notifications;
NX_IMPORT(ExRegisterTitleTerminateNotification) {
  // (struct{ptr routine; u32 priority}, register)
  if (A(4).u32) g_terminate_notifications.push_back(rd32(A(3).u32));
}
NX_IMPORT(ObReferenceObjectByHandle) {   // (handle, object_type, out_object_ptr)
  auto o = LookupHandle(A(3).u32);
  if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  wr32_opt(A(5).u32, GuestPtrFor(o)); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(ObDereferenceObject) {}
NX_IMPORT(ObReferenceObject) {}
NX_IMPORT(ObIsTitleObject) { ret(ctx, 1); }
NX_IMPORT(ObCreateSymbolicLink) { ret(ctx, X_STATUS_SUCCESS); }
NX_IMPORT(ObDeleteSymbolicLink) { ret(ctx, X_STATUS_SUCCESS); }

// ------------------------------------------------------------------ Rtl strings / time
NX_IMPORT(RtlInitAnsiString) {
  uint32_t dst = A(3).u32, src = A(4).u32;
  uint16_t len = src ? (uint16_t)GuestString(src).size() : 0;
  wr16(dst, len); wr16(dst + 2, src ? len + 1 : 0); wr32(dst + 4, src);
}
NX_IMPORT(RtlInitUnicodeString) {
  uint32_t dst = A(3).u32, src = A(4).u32; uint16_t n = 0;
  if (src) while (rd16(src + n * 2)) n++;
  wr16(dst, n * 2); wr16(dst + 2, src ? n * 2 + 2 : 0); wr32(dst + 4, src);
}
NX_IMPORT(RtlFreeAnsiString) {}
NX_IMPORT(RtlUnicodeStringToAnsiString) {   // (dest ANSI_STRING*, src UNICODE_STRING*, alloc)
  auto w = GuestUnicodeString(A(4).u32); std::string s;
  for (char16_t c : w) s.push_back(c < 256 ? (char)c : '?');
  uint32_t dst = A(3).u32; uint32_t buf = rd32(dst + 4);
  if (A(5).u32) { buf = SystemAlloc((uint32_t)s.size() + 1); wr32(dst + 4, buf); wr16(dst + 2, (uint16_t)s.size() + 1); }
  memcpy(host(buf), s.c_str(), s.size() + 1); wr16(dst, (uint16_t)s.size());
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(RtlMultiByteToUnicodeN) {   // (dest, dest_cap, written_ptr, src, src_len)
  uint32_t dst = A(3).u32, cap = A(4).u32, src = A(6).u32, n = A(7).u32;
  uint32_t cnt = std::min(n, cap / 2);
  for (uint32_t i = 0; i < cnt; i++) wr16(dst + i * 2, rd8(src + i));
  wr32_opt(A(5).u32, cnt * 2); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(RtlUnicodeToMultiByteN) {   // (dest, dest_cap, written_ptr, src, src_len_bytes)
  uint32_t dst = A(3).u32, cap = A(4).u32, src = A(6).u32, n = A(7).u32 / 2;
  uint32_t cnt = std::min(n, cap);
  for (uint32_t i = 0; i < cnt; i++) { uint16_t c = rd16(src + i * 2); wr8(dst + i, c < 256 ? (uint8_t)c : '?'); }
  wr32_opt(A(5).u32, cnt); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(RtlUpcaseUnicodeChar) { uint16_t c = (uint16_t)A(3).u32; ret(ctx, (c >= 'a' && c <= 'z') ? c - 32 : (c > 127 ? towupper(c) : c)); }
NX_IMPORT(RtlCompareStringN) {   // (a, a_len, b, b_len, ignore_case)
  std::string a = GuestString(A(3).u32, A(4).u32), b = GuestString(A(5).u32, A(6).u32);
  if (A(7).u32) { for (auto& c : a) c = (char)tolower(c); for (auto& c : b) c = (char)tolower(c); }
  int r = a.compare(b); ret(ctx, (uint64_t)(int64_t)(r < 0 ? -1 : r > 0 ? 1 : 0));
}
NX_IMPORT(RtlNtStatusToDosError) { uint32_t s = A(3).u32; ret(ctx, s == 0 ? 0 : (s == X_STATUS_NO_SUCH_FILE ? 2 : s == X_STATUS_ACCESS_DENIED ? 5 : 317)); }
NX_IMPORT(RtlFillMemoryUlong) {   // (dest, length, pattern)
  uint32_t d = A(3).u32, n = A(4).u32 / 4, p = A(5).u32;
  for (uint32_t i = 0; i < n; i++) wr32(d + i * 4, p);
}
NX_IMPORT(RtlCompareMemoryUlong) {
  uint32_t s = A(3).u32, n = A(4).u32 / 4, p = A(5).u32, i = 0;
  while (i < n && rd32(s + i * 4) == p) i++;
  ret(ctx, i * 4);
}
NX_IMPORT(RtlImageXexHeaderField) { ret(ctx, 0); }
NX_IMPORT(RtlCaptureContext) {}
NX_IMPORT(RtlRaiseException) {
  uint32_t r = A(3).u32;   // EXCEPTION_RECORD: code, flags, record, address, nparams, params...
  if (rd32(r) == 0x406D1388) {   // MS_VC_EXCEPTION: the game naming a thread, not an error
    if (CurrentThread()) CurrentThread()->name = GuestString(rd32(r + 24), 64);
    Log("nx: thread name '%s'", GuestString(rd32(r + 24), 64).c_str());
    return;
  }
  Log("nx: RtlRaiseException code=%08X flags=%08X addr=%08X nparams=%u p0=%08X p1=%08X p2=%08X lr=%08X",
      rd32(r), rd32(r + 4), rd32(r + 12), rd32(r + 16), rd32(r + 20), rd32(r + 24), rd32(r + 28), (uint32_t)A(1).u32);
  Fatal("RtlRaiseException(code %08X) from guest address %08X", rd32(r), rd32(r + 12));
}
NX_IMPORT(RtlUnwind) {}
NX_IMPORT(__C_specific_handler) { ret(ctx, 1); }

static void TimeFieldsToTime(PPCContext& ctx) {   // (TIME_FIELDS* in, LARGE_INTEGER* out)
  uint32_t p = A(3).u32;
  SYSTEMTIME st{}; st.wYear = rd16(p); st.wMonth = rd16(p + 2); st.wDay = rd16(p + 4); st.wHour = rd16(p + 6);
  st.wMinute = rd16(p + 8); st.wSecond = rd16(p + 10); st.wMilliseconds = rd16(p + 12);
  FILETIME ft; if (!SystemTimeToFileTime(&st, &ft)) { ret(ctx, 0); return; }
  wr64(A(4).u32, ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime); ret(ctx, 1);
}
NX_IMPORT(RtlTimeFieldsToTime) { TimeFieldsToTime(ctx); }
NX_IMPORT(RtlTimeToTimeFields) {   // (LARGE_INTEGER* in, TIME_FIELDS* out)
  uint64_t t = rd64(A(3).u32); FILETIME ft{(DWORD)t, (DWORD)(t >> 32)}; SYSTEMTIME st{};
  FileTimeToSystemTime(&ft, &st); uint32_t p = A(4).u32;
  wr16(p, st.wYear); wr16(p + 2, st.wMonth); wr16(p + 4, st.wDay); wr16(p + 6, st.wHour);
  wr16(p + 8, st.wMinute); wr16(p + 10, st.wSecond); wr16(p + 12, st.wMilliseconds); wr16(p + 14, st.wDayOfWeek);
}

// ------------------------------------------------------------------ printf family
namespace {
struct Args {
  PPCContext* ctx; int next_int;   // next integer register index (3..10) then stack
  int next_fp = 1; uint32_t va = 0; bool use_va = false; uint32_t va_off = 0;
  uint64_t Int() {
    if (use_va) { uint64_t v = rd64(va + va_off); va_off += 8; return v; }
    if (next_int <= 10) { uint64_t v = ctx->r3.u64; switch (next_int) { case 3: v = ctx->r3.u64; break; case 4: v = ctx->r4.u64; break; case 5: v = ctx->r5.u64; break;
      case 6: v = ctx->r6.u64; break; case 7: v = ctx->r7.u64; break; case 8: v = ctx->r8.u64; break; case 9: v = ctx->r9.u64; break; default: v = ctx->r10.u64; }
      next_int++; return v; }
    uint32_t sp = ctx->r1.u32 + 0x54 + (next_int - 11) * 8; next_int++; return rd64(sp);
  }
  double Dbl() {
    if (use_va) { uint64_t v = rd64(va + va_off); va_off += 8; double d; memcpy(&d, &v, 8); return d; }
    double* f[] = {&ctx->f1.f64, &ctx->f2.f64, &ctx->f3.f64, &ctx->f4.f64, &ctx->f5.f64, &ctx->f6.f64, &ctx->f7.f64, &ctx->f8.f64, &ctx->f9.f64, &ctx->f10.f64, &ctx->f11.f64, &ctx->f12.f64, &ctx->f13.f64};
    if (next_fp <= 13) { next_int++; return *f[next_fp++ - 1]; }
    uint64_t v = Int(); double d; memcpy(&d, &v, 8); return d;
  }
};
std::string Format(uint32_t fmt_addr, Args& args) {
  std::string out, f = GuestString(fmt_addr, 1 << 16);
  for (size_t i = 0; i < f.size(); i++) {
    if (f[i] != '%') { out.push_back(f[i]); continue; }
    size_t j = i + 1; std::string spec = "%";
    while (j < f.size() && strchr("-+ #0", f[j])) spec.push_back(f[j++]);
    if (j < f.size() && f[j] == '*') { spec += std::to_string((int)args.Int()); j++; } else while (j < f.size() && isdigit((uint8_t)f[j])) spec.push_back(f[j++]);
    if (j < f.size() && f[j] == '.') { spec.push_back(f[j++]); if (j < f.size() && f[j] == '*') { spec += std::to_string((int)args.Int()); j++; } else while (j < f.size() && isdigit((uint8_t)f[j])) spec.push_back(f[j++]); }
    int lng = 0; bool wide = false;
    while (j < f.size() && strchr("hlIwLzjt", f[j])) { if (f[j] == 'l') lng++; if (f[j] == 'I' && f.compare(j, 3, "I64") == 0) { lng = 2; j += 2; } if (f[j] == 'w') wide = true; j++; }
    if (j >= f.size()) break;
    char c = f[j]; char buf[512]; i = j;
    switch (c) {
      case '%': out.push_back('%'); break;
      case 'd': case 'i': { int64_t v = lng >= 2 ? (int64_t)args.Int() : (int64_t)(int32_t)args.Int(); std::string s = spec + "lld"; snprintf(buf, sizeof buf, s.c_str(), (long long)v); out += buf; break; }
      case 'u': case 'x': case 'X': case 'o': { uint64_t v = lng >= 2 ? args.Int() : (uint32_t)args.Int(); std::string s = spec + "ll" + c; snprintf(buf, sizeof buf, s.c_str(), (unsigned long long)v); out += buf; break; }
      case 'p': { snprintf(buf, sizeof buf, "%08X", (uint32_t)args.Int()); out += buf; break; }
      case 'c': { out.push_back((char)args.Int()); break; }
      case 's': case 'S': {
        uint32_t p = (uint32_t)args.Int();
        bool w = (c == 'S') != (wide || lng > 0 ? true : false); if (c == 's' && (wide || lng)) w = true; else if (c == 's') w = false; else w = !(wide || lng);
        std::string s;
        if (!p) s = "(null)";
        else if (w) { std::u16string u; for (uint32_t k = 0; rd16(p + k * 2); k++) u.push_back((char16_t)rd16(p + k * 2)); s = Utf16ToUtf8(u); }
        else s = GuestString(p);
        std::string sp = spec + "s"; snprintf(buf, sizeof buf, sp.c_str(), s.c_str()); out += buf; break; }
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': { double d = args.Dbl(); std::string s = spec + c; snprintf(buf, sizeof buf, s.c_str(), d); out += buf; break; }
      default: out += spec; out.push_back(c); break;
    }
  }
  return out;
}
void WriteOut(PPCContext& ctx, uint32_t dst, uint32_t cap, const std::string& s, bool limited) {
  uint32_t n = (uint32_t)s.size();
  if (limited) {
    uint32_t copy = std::min(n, cap);
    memcpy(host(dst), s.data(), copy);
    if (copy < cap) wr8(dst + copy, 0);
    ret(ctx, n > cap ? (uint64_t)(int64_t)-1 : n);
  } else { memcpy(host(dst), s.c_str(), n + 1); ret(ctx, n); }
}
}  // namespace
NX_IMPORT(sprintf) { Args a{&ctx, 5}; std::string s = Format(A(4).u32, a); WriteOut(ctx, A(3).u32, 0, s, false); }
NX_IMPORT(_snprintf) { Args a{&ctx, 6}; std::string s = Format(A(5).u32, a); WriteOut(ctx, A(3).u32, A(4).u32, s, true); }
NX_IMPORT(_vsnprintf) { Args a{&ctx, 7}; a.use_va = true; a.va = A(6).u32; std::string s = Format(A(5).u32, a); WriteOut(ctx, A(3).u32, A(4).u32, s, true); }
