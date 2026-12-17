// NX_SPROF=1: sampling profiler for the CP thread (diagnostics only). Every ~0.5 ms the CP thread is suspended, its RIP
// and up to 24 unwound return addresses are recorded, and every 10 s the histogram is written to sprof.txt:
//   "S <count> <leaf> <own1> <own2> <own3>"  leaf = module!rva (or own rva), ownN = first frames inside fable3.exe.
// tools/sprof.py symbolizes it with llvm-symbolizer (gpu/*.cpp are built with line tables).
#include <windows.h>
#include <psapi.h>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace nx {
uint32_t GraphicsFrameCount();
namespace {
constexpr int kOwn = 8;
struct Sample { uint64_t leaf; uint64_t own[kOwn]; };
uint64_t own_base = 0, own_end = 0;
std::string ModuleOf(uint64_t a, uint64_t& rva) {
  HMODULE m = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) { rva = a; return "?"; }
  char p[MAX_PATH]; GetModuleFileNameA(m, p, MAX_PATH); const char* s = strrchr(p, '\\'); rva = a - (uint64_t)m; return s ? s + 1 : p;
}
// Stack bounds of the sampled thread (NT_TIB of its TEB): the unwinder never reads outside them.
struct ThreadStack { const NT_TIB* tib = nullptr; };
ThreadStack StackOf(HANDLE th) {
  struct TBI { LONG ExitStatus; PVOID TebBaseAddress; PVOID pid, tid; ULONG_PTR Affinity; LONG Prio, BasePrio; } tbi{};
  using QueryFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  auto q = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
  ThreadStack s;
  if (q && q(th, 0 /*ThreadBasicInformation*/, &tbi, sizeof tbi, nullptr) == 0 && tbi.TebBaseAddress) {
    s.tib = (const NT_TIB*)tbi.TebBaseAddress;
  }
  return s;
}
void Sampler(HANDLE th, std::string tag) {
  std::vector<Sample> buf; buf.reserve(1 << 16);
  const ThreadStack stk = StackOf(th);
  // StackLimit (lowest committed page) is read live: the stack grows, and pages below it are guard/reserved pages whose
  // touch from this thread would raise an exception here.
  auto in_stack = [&](uint64_t a) { if (!stk.tib) return false; uint64_t lo = (uint64_t)stk.tib->StackLimit, hi = (uint64_t)stk.tib->StackBase; return a >= lo && a + 64 <= hi; };
  std::map<std::vector<uint64_t>, uint32_t> hist;
  DWORD last = GetTickCount(); uint32_t win = 0, f0 = GraphicsFrameCount();
  for (;;) {
    Sleep(0); SwitchToThread();
    LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&f);
    do { YieldProcessor(); QueryPerformanceCounter(&t1); } while ((t1.QuadPart - t0.QuadPart) * 2000 < f.QuadPart);  // ~0.5 ms
    if (SuspendThread(th) == (DWORD)-1) return;
    CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    Sample s{};
    if (GetThreadContext(th, &c)) {
      s.leaf = c.Rip; int n = 0;
      if (c.Rip >= own_base && c.Rip < own_end) s.own[n++] = c.Rip;
      for (int d = 0; d < 64 && n < kOwn && c.Rip; ++d) {  // unwind (no allocation while the thread is suspended)
        if (!in_stack(c.Rsp)) break;  // never read memory outside the sampled thread's stack
        DWORD64 ib = 0; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &ib, nullptr);
        if (!rf) { if (d) break; c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; }  // leaf function: only valid for the first frame
        else { PVOID hd; DWORD64 ef; RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, rf, &c, &hd, &ef, nullptr); }
        if (c.Rip >= own_base && c.Rip < own_end) s.own[n++] = c.Rip - 1;  // return address - 1 = the call
      }
    }
    ResumeThread(th);
    buf.push_back(s);
    if (GetTickCount() - last >= 10000) {
      last = GetTickCount();
      for (auto& x : buf) { std::vector<uint64_t> k{x.leaf}; k.insert(k.end(), x.own, x.own + kOwn); ++hist[k]; }
      buf.clear();
      char fn[96]; snprintf(fn, sizeof fn, "sprof%s_%02u.txt", tag.c_str(), win++);
      FILE* fo = fopen(fn, "w");
      if (fo) {
        fprintf(fo, "F %u\n", GraphicsFrameCount() - f0); f0 = GraphicsFrameCount();
        for (auto& [k, n] : hist) {
          uint64_t rva; std::string mod = ModuleOf(k[0], rva);
          fprintf(fo, "S %u %s!%llx", n, mod.c_str(), (unsigned long long)rva);
          for (size_t i = 1; i < k.size(); i++) fprintf(fo, " %llx", (unsigned long long)(k[i] ? k[i] - own_base : 0));
          fprintf(fo, "\n");
        }
        fclose(fo);
      }
      hist.clear();
    }
  }
}
}  // namespace

// Samples any thread (handle needs SUSPEND_RESUME | GET_CONTEXT); output sprof<tag>_NN.txt.
void SprofStartForThread(HANDLE src, const char* tag) {
  MODULEINFO mi{}; GetModuleInformation(GetCurrentProcess(), GetModuleHandleA(nullptr), &mi, sizeof mi);
  own_base = (uint64_t)mi.lpBaseOfDll; own_end = own_base + mi.SizeOfImage;
  HANDLE th = nullptr;
  DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &th, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
  std::thread(Sampler, th, std::string(tag)).detach();
}
void SprofStartForThisThread() {
  if (!getenv("NX_SPROF")) return;
  SprofStartForThread(GetCurrentThread(), "");
}
}  // namespace nx
