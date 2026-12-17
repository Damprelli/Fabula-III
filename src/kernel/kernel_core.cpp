// Native runtime: kernel objects, handles, threads, waits.
#define NOMINMAX
#include "kernel.h"
#include <windows.h>
#include <unordered_map>
#include <algorithm>
#include <cstdarg>
#include <thread>

namespace nx {

std::mutex g_wait_mu;
std::condition_variable g_wait_cv;
KernelConfig g_kcfg;

// ---------------------------------------------------------------- logging
static std::mutex g_log_mu;
void Log(const char* fmt, ...) {
  std::lock_guard lk(g_log_mu);
  va_list ap; va_start(ap, fmt);
  vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr);
}
void Fatal(const char* fmt, ...) {
  char buf[1024];
  va_list ap; va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  fprintf(stderr, "nx FATAL: %s\n", buf);
  fflush(stderr);
  MessageBoxA(nullptr, buf, "Fable 3 native - fatal", MB_OK | MB_ICONERROR);
  ExitProcess(1);
}

std::string GuestString(uint32_t a, uint32_t max) {
  std::string s;
  for (uint32_t i = 0; i < max; i++) { char c = (char)rd8(a + i); if (!c) break; s.push_back(c); }
  return s;
}
std::string GuestAnsiString(uint32_t p) {
  if (!p) return {};
  uint16_t len = rd16(p); uint32_t buf = rd32(p + 4);
  std::string s; for (uint32_t i = 0; i < len; i++) s.push_back((char)rd8(buf + i));
  return s;
}
std::u16string GuestUnicodeString(uint32_t p) {
  if (!p) return {};
  uint16_t len = rd16(p); uint32_t buf = rd32(p + 4);
  std::u16string s; for (uint32_t i = 0; i < len / 2; i++) s.push_back((char16_t)rd16(buf + i * 2));
  return s;
}
std::string Utf16ToUtf8(const std::u16string& s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  std::string r(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
  return r;
}

// ---------------------------------------------------------------- time
uint64_t SystemTime100ns() {
  FILETIME ft; GetSystemTimeAsFileTime(&ft);
  return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// ---------------------------------------------------------------- system allocator
static std::mutex g_sys_mu;
static uint32_t g_sys_cur = 0, g_sys_end = 0;
static std::map<uint32_t, uint32_t> g_sys_sizes;
static std::map<uint32_t, std::vector<uint32_t>> g_sys_free;  // size -> addrs

uint32_t SystemAlloc(uint32_t size, uint32_t align) {
  std::lock_guard lk(g_sys_mu);
  size = (size + 15) & ~15u;
  auto it = g_sys_free.find(size);
  if (it != g_sys_free.end() && !it->second.empty()) {
    uint32_t a = it->second.back(); it->second.pop_back();
    memset(host(a), 0, size); return a;
  }
  uint32_t a = (g_sys_cur + align - 1) & ~(align - 1);
  if (!g_sys_cur || a + size > g_sys_end) {
    uint32_t chunk = std::max<uint32_t>(size + align, 4u << 20);
    uint32_t base = GetMemory().v40000000.Alloc(chunk, 65536, true);
    if (!base) Fatal("SystemAlloc: out of memory");
    g_sys_cur = base; g_sys_end = base + chunk;
    a = (g_sys_cur + align - 1) & ~(align - 1);
  }
  g_sys_cur = a + size;
  g_sys_sizes[a] = size;
  memset(host(a), 0, size);
  return a;
}
void SystemFree(uint32_t addr) {
  std::lock_guard lk(g_sys_mu);
  auto it = g_sys_sizes.find(addr);
  if (it != g_sys_sizes.end()) g_sys_free[it->second].push_back(addr);
}

// ---------------------------------------------------------------- handles
static std::mutex g_h_mu;
static std::unordered_map<uint32_t, std::shared_ptr<KObject>> g_handles;
static std::unordered_map<uint32_t, std::shared_ptr<KObject>> g_guest_objs;   // header ptr -> object
static std::unordered_map<uint32_t, std::weak_ptr<GuestThread>> g_threads_by_kthread;
static uint32_t g_next_handle = 0xF8000100;

uint32_t AddHandle(const std::shared_ptr<KObject>& o) {
  std::lock_guard lk(g_h_mu);
  uint32_t h = g_next_handle; g_next_handle += 4;
  o->handle = h; g_handles[h] = o; return h;
}
static thread_local GuestThread* tl_cur = nullptr;
GuestThread* CurrentThread() { return tl_cur; }

std::shared_ptr<KObject> LookupHandle(uint32_t h) {
  if (h == 0xFFFFFFFE || h == 0xFFFFFFFF) {   // current thread / process pseudo handles
    if (tl_cur) return std::static_pointer_cast<KObject>(tl_cur->shared_from_this());
    return nullptr;
  }
  std::lock_guard lk(g_h_mu);
  auto it = g_handles.find(h);
  return it == g_handles.end() ? nullptr : it->second;
}
bool CloseHandle(uint32_t h) {
  std::lock_guard lk(g_h_mu);
  return g_handles.erase(h) != 0;
}

uint32_t GuestPtrFor(const std::shared_ptr<KObject>& o) {
  std::lock_guard lk(g_h_mu);
  if (o->guest_ptr) return o->guest_ptr;
  uint32_t p = SystemAlloc(0x40);
  uint8_t t = 0;
  switch (o->type) {
    case KType::Event: t = static_cast<KEvent*>(o.get())->manual_reset ? 0 : 1; break;
    case KType::Mutant: t = 2; break;
    case KType::Semaphore: t = 5; break;
    case KType::Thread: t = 6; break;
    case KType::Timer: t = static_cast<KTimer*>(o.get())->manual_reset ? 8 : 9; break;
    default: t = 0x0F; break;
  }
  wr8(p, t); wr8(p + 2, 0x10);   // type, size (in dwords)
  o->guest_ptr = p; g_guest_objs[p] = o;
  return p;
}

std::shared_ptr<KObject> ObjectFromGuest(uint32_t p) {
  if (!p) return nullptr;
  std::lock_guard lk(g_h_mu);
  auto it = g_guest_objs.find(p);
  if (it != g_guest_objs.end()) return it->second;
  auto th = g_threads_by_kthread.find(p);
  if (th != g_threads_by_kthread.end())
    if (auto sp = th->second.lock()) return sp;
  uint8_t type = rd8(p) & 0x7F;
  int32_t state = (int32_t)rd32(p + 4);
  std::shared_ptr<KObject> o;
  switch (type) {
    case 0: o = std::make_shared<KEvent>(true, state != 0); break;
    case 1: o = std::make_shared<KEvent>(false, state != 0); break;
    case 2: o = std::make_shared<KMutant>(); break;
    case 5: o = std::make_shared<KSemaphore>(state, (int32_t)rd32(p + 0x10)); break;
    case 8: o = std::make_shared<KTimer>(true); break;
    case 9: o = std::make_shared<KTimer>(false); break;
    default:
      Log("nx: ObjectFromGuest(%08X): unknown dispatcher type %u", p, type);
      return nullptr;
  }
  o->guest_ptr = p; g_guest_objs[p] = o;
  return o;
}

// ---------------------------------------------------------------- timers
bool KTimer::Signaled(GuestThread*) {
  if (armed && std::chrono::steady_clock::now() >= due) {
    signaled = true;
    if (period_ms > 0) due += std::chrono::milliseconds(period_ms); else armed = false;
  }
  return signaled;
}
bool KTimer::HasDeadline(std::chrono::steady_clock::time_point* when) {
  if (!armed) return false;
  *when = due; return true;
}

// ---------------------------------------------------------------- signaling
int32_t SetEvent(KEvent* e) {
  std::lock_guard lk(g_wait_mu);
  int32_t prev = e->signaled; e->signaled = true;
  g_wait_cv.notify_all(); return prev;
}
int32_t ResetEvent(KEvent* e) {
  std::lock_guard lk(g_wait_mu);
  int32_t prev = e->signaled; e->signaled = false; return prev;
}
int32_t ReleaseSemaphore(KSemaphore* s, int32_t n) {
  std::lock_guard lk(g_wait_mu);
  int32_t prev = s->count;
  s->count = std::min(s->maximum, s->count + n);
  g_wait_cv.notify_all(); return prev;
}

// ---------------------------------------------------------------- APCs
void QueueApc(GuestThread* t, uint32_t routine, uint32_t context, uint32_t a1, uint32_t a2) {
  if (!t || !routine) return;
  std::lock_guard lk(g_wait_mu);
  t->apcs.push_back({routine, context, a1, a2});
  g_wait_cv.notify_all();
}
bool RunPendingApcs() {
  GuestThread* me = tl_cur;
  if (!me) return false;
  bool ran = false;
  for (;;) {
    std::array<uint32_t, 4> a;
    { std::lock_guard lk(g_wait_mu); if (me->apcs.empty()) break; a = me->apcs.front(); me->apcs.pop_front(); }
    PPCContext tmp = *me->ctx;
    tmp.r1.u64 = (tmp.r1.u32 - 0x400) & ~0xFull;
    tmp.r3.u64 = a[1]; tmp.r4.u64 = a[2]; tmp.r5.u64 = a[3];
    CallGuest(tmp, a[0]);
    ran = true;
  }
  return ran;
}
static bool HasApc(GuestThread* me) { return me && !me->apcs.empty(); }
// arg1 of every APC still queued on the current thread (NtReadFile: the IO_STATUS_BLOCK of reads not yet completed).
std::vector<uint32_t> PendingApcArgs() {
  std::vector<uint32_t> v; GuestThread* me = tl_cur; if (!me) return v;
  std::lock_guard lk(g_wait_mu); for (auto& a : me->apcs) v.push_back(a[2]); return v;
}
X_STATUS AlertableSleep(uint32_t ms, bool alertable) {
  GuestThread* me = tl_cur;
  if (!alertable || !me) { if (ms) Sleep(ms); else SwitchToThread(); return X_STATUS_SUCCESS; }
  using clock = std::chrono::steady_clock;
  auto deadline = clock::now() + std::chrono::milliseconds(ms);
  {
    std::unique_lock lk(g_wait_mu);
    while (!HasApc(me) && clock::now() < deadline) g_wait_cv.wait_until(lk, deadline);
    if (!HasApc(me)) return X_STATUS_SUCCESS;
  }
  RunPendingApcs();
  return 0xC0;   // STATUS_USER_APC
}

// ---------------------------------------------------------------- waits
X_STATUS WaitMultiple(const std::vector<std::shared_ptr<KObject>>& objs, bool all,
                      uint32_t timeout_ptr, bool alertable) {
  GuestThread* me = tl_cur;
  using clock = std::chrono::steady_clock;
  bool infinite = (timeout_ptr == 0), poll = false;
  clock::time_point deadline{};
  if (!infinite) {
    int64_t t = (int64_t)rd64(timeout_ptr);
    int64_t us;
    if (t == 0) poll = true;
    if (t < 0) us = (-t) / 10;
    else { int64_t now = (int64_t)SystemTime100ns(); us = std::max<int64_t>(0, (t - now) / 10); }
    if (t == 0) us = 0;
    deadline = clock::now() + std::chrono::microseconds(us);
  }
  std::unique_lock lk(g_wait_mu);
  for (;;) {
    if (all) {
      bool ok = true;
      for (auto& o : objs) if (!o->Signaled(me)) { ok = false; break; }
      if (ok) { for (auto& o : objs) o->Acquire(me); return X_STATUS_WAIT_0; }
    } else {
      for (size_t i = 0; i < objs.size(); i++)
        if (objs[i]->Signaled(me)) { objs[i]->Acquire(me); return X_STATUS_WAIT_0 + (uint32_t)i; }
    }
    if (alertable && HasApc(me)) { lk.unlock(); RunPendingApcs(); return 0xC0; }
    if (poll) return X_STATUS_TIMEOUT;
    if (me && me->terminate_requested) { lk.unlock(); ExitCurrentThread(0); }
    clock::time_point wake = infinite ? clock::now() + std::chrono::seconds(1) : deadline;
    for (auto& o : objs) { clock::time_point w; if (o->HasDeadline(&w) && w < wake) wake = w; }
    if (!infinite && clock::now() >= deadline) return X_STATUS_TIMEOUT;
    if (me) { me->wait_kind = 1; me->wait_obj = objs.empty() ? 0 : (objs[0]->handle ? objs[0]->handle : objs[0]->guest_ptr); }
    g_wait_cv.wait_until(lk, wake);
    if (me) me->wait_kind = 0;
  }
}
X_STATUS WaitSingle(const std::shared_ptr<KObject>& o, uint32_t timeout_ptr, bool alertable) {
  return WaitMultiple({o}, false, timeout_ptr, alertable);
}

// ---------------------------------------------------------------- guest function dispatch
PPCFunc* GuestFunction(uint32_t addr) {
  uint8_t* base = GetMemory().base();
  if ((uint32_t)(addr - kCodeBase) < kCodeSize + 0x10000)
    return *(PPCFunc**)(base + kImageBase + kImageSize +
                        (uint64_t(addr - kCodeBase) * 2));
  return nullptr;
}
void CallGuest(PPCContext& ctx, uint32_t addr) {
  PPCFunc* f = GuestFunction(addr);
  if (!f) Fatal("CallGuest: no function at %08X", addr);
  f(ctx, GetMemory().base());
}

// ---------------------------------------------------------------- threads
static std::atomic<uint32_t> g_next_tid{6};
static std::mutex g_threads_mu;
static std::vector<std::shared_ptr<GuestThread>> g_all_threads;
static std::once_flag g_thread_clock_once;

// The game reads KTHREAD+0x58 directly as its millisecond clock while
// spinning in a few engine locks. Those loops do not call kernel imports, so
// advance the guest clock independently of guest execution.
static void StartGuestThreadClock() {
  std::call_once(g_thread_clock_once, [] {
    std::thread([] {
      const auto epoch = std::chrono::steady_clock::now();
      for (;;) {
        const uint32_t ms = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - epoch).count();
        {
          std::lock_guard lk(g_threads_mu);
          for (auto& t : g_all_threads) if (!t->finished && t->kthread)
            wr32(t->kthread + 0x58, ms);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }).detach();
  });
}

std::shared_ptr<GuestThread> CreateGuestThread(uint32_t stack_size, uint32_t entry, uint32_t arg,
                                               uint32_t startup, uint32_t flags) {
  StartGuestThreadClock();
  auto t = std::make_shared<GuestThread>();
  t->id = g_next_tid++;
  t->entry = entry; t->arg = arg; t->startup = startup; t->flags = flags;
  stack_size = std::max<uint32_t>((stack_size + 0xFFF) & ~0xFFFu, 0x10000);
  uint32_t stk = GetMemory().v40000000.Alloc(stack_size + 0x10000, 0x10000, true);
  if (!stk) return nullptr;
  t->stack_low = stk + 0x10000; t->stack_high = stk + 0x10000 + stack_size;
  // TLS block: static data + dynamic slots (slot area at the end).
  uint32_t slots = g_kcfg.tls_slot_count * 4, data = g_kcfg.tls_data_size;
  t->tls_static = SystemAlloc(slots + data + 16);
  t->tls_slots = t->tls_static + data;
  if (data) memcpy(host(t->tls_static), host(g_kcfg.tls_raw_addr), g_kcfg.tls_raw_size);
  // PCR / KTHREAD
  t->pcr = SystemAlloc(0x2D8 + 0x20, 0x100);
  t->kthread = SystemAlloc(0xAB0, 0x10);
  wr32(t->pcr + 0x00, t->tls_static);
  wr64(t->pcr + 0x30, t->pcr);
  wr32(t->pcr + 0x70, t->stack_high); wr32(t->pcr + 0x74, t->stack_low);
  wr32(t->pcr + 0x100, t->kthread);               // prcb.current_thread
  wr32(t->pcr + 0x2A8, t->pcr + 0x100);           // prcb ptr
  wr8(t->pcr + 0x10C, 0);                         // current_cpu
  wr32(t->pcr + 0x150, 0);                        // dpc_active
  wr8(t->kthread + 0, 6);                         // dispatch header: thread
  wr32(t->kthread + 0x5C, t->stack_high); wr32(t->kthread + 0x60, t->stack_low);
  wr32(t->kthread + 0x68, t->tls_static);
  wr8(t->kthread + 0x73, 1);                      // process_type = user
  wr32(t->kthread + 0x14C, t->id);
  wr32(t->kthread + 0x150, entry);
  wr32(t->kthread + 0x16C, flags);
  t->guest_ptr = t->kthread;
  {
    std::lock_guard lk(g_h_mu); g_threads_by_kthread[t->kthread] = t;
  }
  {
    std::lock_guard lk(g_threads_mu); g_all_threads.push_back(t);
  }
  t->suspend_count = (flags & 1) ? 1 : 0;   // CREATE_SUSPENDED
  return t;
}

static DWORD WINAPI ThreadProc(LPVOID p) {
  auto* raw = static_cast<GuestThread*>(p);
  auto keep = std::static_pointer_cast<GuestThread>(raw->shared_from_this());
  tl_cur = raw;
  raw->ctx = (PPCContext*)_aligned_malloc(sizeof(PPCContext), 64);
  new (raw->ctx) PPCContext();
  PPCContext& c = *raw->ctx;
  memset((void*)&c, 0, sizeof(PPCContext));
  c.msr = 0x200A000;
  c.fpscr.InitHost();
  c.r1.u64 = raw->stack_high - 0x100;
  c.r13.u64 = raw->pcr;
  // Wait while created suspended.
  {
    std::unique_lock lk(g_wait_mu);
    while (raw->suspend_count > 0 && !raw->terminate_requested) g_wait_cv.wait_for(lk, std::chrono::milliseconds(5));
  }
  raw->started = true;
  if (raw->host_main) { raw->host_main(c); }
  else if (raw->startup) {          // xapi thread startup: (start_address, start_context)
    c.r3.u64 = raw->entry; c.r4.u64 = raw->arg;
    CallGuest(c, raw->startup);
  } else {
    c.r3.u64 = raw->arg;
    CallGuest(c, raw->entry);
  }
  raw->exit_code = c.r3.u32;
  { std::lock_guard lk(g_wait_mu); raw->finished = true; g_wait_cv.notify_all(); }
  return 0;
}

bool StartGuestThread(const std::shared_ptr<GuestThread>& t) {
  HANDLE h = CreateThread(nullptr, 256u << 20, ThreadProc, t.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (!h) return false;
  t->host_thread = h;
  return true;
}

std::shared_ptr<GuestThread> StartHostGuestThread(std::function<void(PPCContext&)> fn, uint32_t stack_size) {
  auto t = CreateGuestThread(stack_size, 0, 0, 0, 0);
  if (!t) return nullptr;
  t->host_main = std::move(fn);
  AddHandle(t);
  StartGuestThread(t);
  return t;
}
void NoteImport(const char* n, uint32_t lr, uint32_t r1) { if (auto* t = CurrentThread()) { t->last_import = n; t->last_lr = lr; t->last_r1 = r1; t->import_calls++; } }
static void DumpWords(const char* tag, uint32_t a, int n) {
  std::string l; char b[16];
  for (int i = 0; i < n; i++) { snprintf(b, sizeof b, "%08X ", rd32(a + i * 4)); l += b; if (i % 8 == 7) { Log("nx:      %s+%03X: %s", tag, (i - 7) * 4, l.c_str()); l.clear(); } }
}
void LogCrashThread() {
  if (!tl_cur) { Log("nx: crash on a non-guest thread"); return; }
  Log("nx: crash thread %u '%s' stack=[%08X,%08X) last_r1=%08X last=%s", tl_cur->id, tl_cur->name.c_str(), tl_cur->stack_low, tl_cur->stack_high,
      tl_cur->last_r1.load(), tl_cur->last_import.load() ? tl_cur->last_import.load() : "-");
}
void SprofStartForThread(HANDLE th, const char* tag);   // gpu/sprof.cpp
void DumpThreads() {
  static int n = 0; bool deep = (++n == 2);
  std::lock_guard lk(g_threads_mu);
  static std::string sprof_tids = getenv("NX_SPROF_TID") ? std::string(",") + getenv("NX_SPROF_TID") + "," : "";  // e.g. "7,29"
  for (auto& t : g_all_threads) {
    if (t->finished) continue;
    if (!sprof_tids.empty() && t->host_thread) {
      std::string key = "," + std::to_string(t->id) + ",";
      if (auto at = sprof_tids.find(key); at != std::string::npos) {
        char tag[16]; snprintf(tag, sizeof tag, "_t%u", t->id); SprofStartForThread(t->host_thread, tag);
        sprof_tids.erase(at, key.size() - 1);
      }
    }
    Log("nx:   thread %u '%s' %s obj=%08X entry=%08X last=%s lr=%08X calls=%llu", t->id, t->name.c_str(),
        t->wait_kind == 1 ? "WAITING-object" : t->wait_kind == 2 ? "WAITING-critsec" : "running", t->wait_obj.load(), t->entry, t->last_import.load() ? t->last_import.load() : "-", t->last_lr.load(), (unsigned long long)t->import_calls.load());
    if (t->wait_kind == 0 && t->host_thread) {   // sample where a running thread is executing (RVA into fable3.exe)
      for (int smp = 0; smp < 3; smp++) {
        if (SuspendThread(t->host_thread) == DWORD(-1)) continue;
        CONTEXT cx{}; cx.ContextFlags = CONTEXT_CONTROL;
        const bool have_context = GetThreadContext(t->host_thread, &cx) != 0;
        uint32_t lr = 0, sp = 0, device = 0, wait = 0;
        if (t->ctx) {
          lr = (uint32_t)t->ctx->lr; sp = t->ctx->r1.u32;
          device = t->ctx->r29.u32; wait = t->ctx->r31.u32;
        }
        ResumeThread(t->host_thread);
        // Never log while suspended: the sampled thread may own the CRT log lock.
        if (have_context) Log("nx:      rip rva=%llX guest lr=%08X sp=%08X r29=%08X r31=%08X",
            (unsigned long long)(cx.Rip - (uintptr_t)GetModuleHandleW(nullptr)), lr, sp, device, wait);
        static int dump_tid = getenv("NX_STACKDUMP_TID") ? atoi(getenv("NX_STACKDUMP_TID")) : -1;
        if ((int)t->id == dump_tid && smp == 0 && sp >= t->stack_low && sp < t->stack_high) {   // guest frame words (saved regs)
          uint32_t chain = rd32(sp);
          for (uint32_t a = sp - 0x40; a < sp + 0x40 && a + 32 <= t->stack_high; a += 32)
            Log("nx:      [%08X] %08X %08X %08X %08X %08X %08X %08X %08X", a, rd32(a), rd32(a + 4), rd32(a + 8), rd32(a + 12),
                rd32(a + 16), rd32(a + 20), rd32(a + 24), rd32(a + 28));
          (void)chain;
        }
        if (lr >= 0x82D25898 && lr <= 0x82D25960 &&
            device >= 0x40000000 && device < 0x80000000 &&
            wait >= t->stack_low && wait < t->stack_high - 16) {
          auto peek = [](uint32_t a) {
            uint32_t v = 0; SIZE_T n = 0;
            ReadProcessMemory(GetCurrentProcess(), host(a), &v, sizeof v, &n);
            return __builtin_bswap32(v);
          };
          uint32_t wb = peek(device + 10896);
          Log("nx:      GPU wait device=%08X owner=%08X wb=%08X fence=%08X target=%08X active=%u clock=%u saved=%u",
              device, peek(device + 10888), wb, peek(wb), peek(device + 10908),
              peek(device + 11008), peek(t->kthread + 0x58), peek(wait + 12));
        }
        Sleep(7);
      }
    }
    if (t->wait_kind == 2) {
      uint32_t cs = t->wait_obj, ow = rd32(cs + 0x18); uint32_t oid = 0;
      for (auto& u : g_all_threads) if (u->kthread == ow) oid = u->id;
      Log("nx:      critsec %08X owner kthread=%08X (thread %u) rec=%u", cs, ow, oid, rd32(cs + 0x14));
    }
    if (t->wait_kind != 0 || t->last_r1) {
      // The thread may be running while this walks its stack: only follow aligned back-chain links inside its own
      // stack (a stale link once pointed at reserved, uncommitted memory and crashed the game here).
      std::string chain; uint32_t sp = t->last_r1; const uint32_t lo = t->stack_low, hi = t->stack_high;
      auto in_stack = [&](uint32_t a) { return hi > lo && a >= lo && a + 4 <= hi && (a & 3) == 0; };
      for (int i = 0; i < 8 && in_stack(sp); i++) {
        uint32_t prev = rd32(sp); if (prev <= sp || !in_stack(prev) || !in_stack(prev - 8)) break;
        char b[16]; snprintf(b, sizeof b, " %08X", rd32(prev - 8)); chain += b; sp = prev;
      }
      Log("nx:      stack:%s", chain.c_str());
    }
    if (deep && t->arg > 0x10000) { char tg[32]; snprintf(tg, sizeof tg, "arg%08X", t->arg); DumpWords(tg, t->arg, 64); }
  }
}
struct ExitThreadException {};
void ExitCurrentThread(uint32_t code) {
  GuestThread* t = tl_cur;
  if (t) {
    t->exit_code = code;
    { std::lock_guard lk(g_wait_mu); t->finished = true; g_wait_cv.notify_all(); }
  }
  ExitThread(code);
}

}  // namespace nx
