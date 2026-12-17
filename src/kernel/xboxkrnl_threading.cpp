// Native runtime: xboxkrnl threading/sync/time imports (Ke*, Nt*, Rtl critical sections, Ex threads).
#define NOMINMAX
#include "kernel.h"
#include <windows.h>
#include <emmintrin.h>

using namespace nx;

namespace nx {
void ReportStub(const char* n) {
  static std::mutex mu; static std::map<std::string, int> seen;
  std::lock_guard lk(mu);
  if (seen[n]++ == 0) Log("nx: UNIMPLEMENTED IMPORT %s (returning 0)", n);
}
}  // namespace nx

#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

// ------------------------------------------------------------------ critical sections
// X_RTL_CRITICAL_SECTION: +0x10 LockCount(s32, -1 free), +0x14 RecursionCount, +0x18 OwningThread(KTHREAD ptr)
static inline std::atomic<uint32_t>* CsOwner(uint32_t cs) { return reinterpret_cast<std::atomic<uint32_t>*>(host(cs + 0x18)); }
static void CsInit(uint32_t cs) {
  memset(host(cs), 0, 0x1C);
  wr8(cs, 1);                // header type
  wr32(cs + 0x10, 0xFFFFFFFF);
}
NX_IMPORT(RtlInitializeCriticalSection) { CsInit(A(3).u32); }
NX_IMPORT(RtlInitializeCriticalSectionAndSpinCount) { CsInit(A(3).u32); }

static bool CsTryAcquire(uint32_t cs, uint32_t me_be, uint32_t me) {
  auto* owner = CsOwner(cs);
  uint32_t cur = owner->load(std::memory_order_acquire);
  if (cur == 0) {
    uint32_t e = 0;
    if (owner->compare_exchange_strong(e, me_be)) { wr32(cs + 0x14, 1); wr32(cs + 0x10, 0); return true; }
    return false;
  }
  if (cur == me_be) { uint32_t rec = rd32(cs + 0x14) + 1; wr32(cs + 0x14, rec); wr32(cs + 0x10, rec - 1); return true; }
  return false;
}
NX_IMPORT(RtlEnterCriticalSection) {
  uint32_t cs = A(3).u32;
  uint32_t me = CurrentThread()->kthread, me_be = __builtin_bswap32(me);
  for (int spin = 0;; spin++) {
    if (CsTryAcquire(cs, me_be, me)) { CurrentThread()->wait_kind = 0; return; }
    if (spin < 400) { _mm_pause(); continue; }
    uint32_t cur = CsOwner(cs)->load();
    CurrentThread()->wait_kind = 2; CurrentThread()->wait_obj = cs;
    if (cur != 0) WaitOnAddress((volatile void*)CsOwner(cs), &cur, 4, 2);
  }
}
NX_IMPORT(RtlTryEnterCriticalSection) {
  uint32_t cs = A(3).u32; uint32_t me = CurrentThread()->kthread;
  ret(ctx, CsTryAcquire(cs, __builtin_bswap32(me), me) ? 1 : 0);
}
NX_IMPORT(RtlLeaveCriticalSection) {
  uint32_t cs = A(3).u32;
  uint32_t rec = rd32(cs + 0x14);
  if (rec > 1) { wr32(cs + 0x14, rec - 1); wr32(cs + 0x10, rec - 2); return; }
  wr32(cs + 0x14, 0); wr32(cs + 0x10, 0xFFFFFFFF);
  CsOwner(cs)->store(0, std::memory_order_release);
  WakeByAddressAll((PVOID)CsOwner(cs));
}

// ------------------------------------------------------------------ TLS
static std::mutex g_tls_mu;
static std::vector<bool> g_tls_used;
NX_IMPORT(KeTlsAlloc) {
  std::lock_guard lk(g_tls_mu);
  if (g_tls_used.empty()) g_tls_used.assign(g_kcfg.tls_slot_count, false);
  for (uint32_t i = 0; i < g_tls_used.size(); i++) if (!g_tls_used[i]) { g_tls_used[i] = true; ret(ctx, i); return; }
  ret(ctx, 0xFFFFFFFF);
}
NX_IMPORT(KeTlsFree) {
  std::lock_guard lk(g_tls_mu);
  uint32_t i = A(3).u32; if (i < g_tls_used.size()) g_tls_used[i] = false; ret(ctx, 1);
}
NX_IMPORT(KeTlsGetValue) {
  auto* t = CurrentThread(); uint32_t i = A(3).u32;
  ret(ctx, (t && i < g_kcfg.tls_slot_count) ? rd32(t->tls_slots + i * 4) : 0);
}
NX_IMPORT(KeTlsSetValue) {
  auto* t = CurrentThread(); uint32_t i = A(3).u32;
  if (t && i < g_kcfg.tls_slot_count) { wr32(t->tls_slots + i * 4, A(4).u32); ret(ctx, 1); } else ret(ctx, 0);
}
NX_IMPORT(KeGetCurrentProcessType) { ret(ctx, 1); }   // user process
NX_IMPORT(KeEnterCriticalRegion) {}
NX_IMPORT(KeLeaveCriticalRegion) {}
NX_IMPORT(KeLockL2) {}
NX_IMPORT(KeUnlockL2) {}
NX_IMPORT(KeInitializeDpc) {}

// ------------------------------------------------------------------ time
NX_IMPORT(KeQuerySystemTime) { wr64(A(3).u32, SystemTime100ns()); }
NX_IMPORT(KeQueryPerformanceFrequency) { ret(ctx, 50000000); }
NX_IMPORT(KeDelayExecutionThread) {
  // (wait_mode, alertable, interval_ptr)
  int64_t t = A(5).u32 ? (int64_t)rd64(A(5).u32) : 0;
  bool alertable = A(4).u32 != 0;
  uint32_t ms = 0;
  if (t < 0) { int64_t us = (-t) / 10; ms = us == 0 ? 0 : (uint32_t)std::max<int64_t>(1, us / 1000); }
  ret(ctx, AlertableSleep(ms, alertable));
}
NX_IMPORT(NtYieldExecution) { SwitchToThread(); ret(ctx, 0); }

// ------------------------------------------------------------------ spinlocks (guest word: 0 free, else owner kthread)
static void SpinAcquire(uint32_t p) {
  auto* w = reinterpret_cast<std::atomic<uint32_t>*>(host(p));
  uint32_t me = __builtin_bswap32(CurrentThread()->kthread);
  for (int i = 0;; i++) {
    uint32_t e = 0;
    if (w->compare_exchange_weak(e, me)) return;
    if (i < 200) _mm_pause(); else SwitchToThread();
  }
}
static void SpinRelease(uint32_t p) { reinterpret_cast<std::atomic<uint32_t>*>(host(p))->store(0); }
NX_IMPORT(KfAcquireSpinLock) { SpinAcquire(A(3).u32); ret(ctx, 0); }
NX_IMPORT(KfReleaseSpinLock) { SpinRelease(A(3).u32); }
NX_IMPORT(KeAcquireSpinLockAtRaisedIrql) { SpinAcquire(A(3).u32); }
NX_IMPORT(KeReleaseSpinLockFromRaisedIrql) { SpinRelease(A(3).u32); }

// ------------------------------------------------------------------ dispatcher objects via guest pointers
static std::atomic<int> g_trace_n{0};
#define TRACE(...) do { if (g_trace_n++ < 400) Log(__VA_ARGS__); } while (0)
NX_IMPORT(KeSetEvent) {
  TRACE("nx: [t%u] KeSetEvent %08X lr=%08X", CurrentThread()->id, A(3).u32, (uint32_t)ctx.lr);
  auto o = ObjectFromGuest(A(3).u32);
  if (!o || o->type != KType::Event) { ret(ctx, 0); return; }
  ret(ctx, SetEvent(static_cast<KEvent*>(o.get())));
}
NX_IMPORT(KeResetEvent) {
  auto o = ObjectFromGuest(A(3).u32);
  if (!o || o->type != KType::Event) { ret(ctx, 0); return; }
  ret(ctx, ResetEvent(static_cast<KEvent*>(o.get())));
}
NX_IMPORT(KeWaitForSingleObject) {
  auto o = ObjectFromGuest(A(3).u32);
  if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  ret(ctx, WaitSingle(o, A(7).u32, A(6).u32 != 0));
}
NX_IMPORT(KeWaitForMultipleObjects) {
  // (count, objects_ptr, wait_type, reason, mode, alertable, timeout_ptr, wait_blocks)
  uint32_t n = A(3).u32; std::vector<std::shared_ptr<KObject>> v;
  for (uint32_t i = 0; i < n; i++) { auto o = ObjectFromGuest(rd32(A(4).u32 + i * 4)); if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; } v.push_back(o); }
  ret(ctx, WaitMultiple(v, A(5).u32 == 0, A(9).u32, A(8).u32 != 0));
}
NX_IMPORT(KeSetAffinityThread) { ret(ctx, 1); }
NX_IMPORT(KeSetBasePriorityThread) { ret(ctx, 0); }
NX_IMPORT(KeQueryBasePriorityThread) { ret(ctx, 0); }
NX_IMPORT(KeBugCheck) { Fatal("KeBugCheck(%08X)", A(3).u32); }
NX_IMPORT(KeBugCheckEx) { Fatal("KeBugCheckEx(%08X, %08X, %08X, %08X, %08X)", A(3).u32, A(4).u32, A(5).u32, A(6).u32, A(7).u32); }
NX_IMPORT(DbgBreakPoint) {}
NX_IMPORT(DbgPrint) { Log("DbgPrint: %s", GuestString(A(3).u32).c_str()); }

// ------------------------------------------------------------------ Nt* events/semaphores/mutants/timers
NX_IMPORT(NtCreateEvent) {   // (handle_ptr, obj_attr, event_type, initial_state)
  auto e = std::make_shared<KEvent>(A(5).u32 == 0, A(6).u32 != 0);
  uint32_t h = AddHandle(e); wr32_opt(A(3).u32, h);
  TRACE("nx: [t%u] NtCreateEvent -> %08X type=%u init=%u lr=%08X", CurrentThread()->id, h, A(5).u32, A(6).u32, (uint32_t)ctx.lr);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtSetEvent) {
  TRACE("nx: [t%u] NtSetEvent %08X lr=%08X", CurrentThread()->id, A(3).u32, (uint32_t)ctx.lr);
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Event) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  int32_t prev = SetEvent(static_cast<KEvent*>(o.get())); wr32_opt(A(4).u32, prev); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtClearEvent) {
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Event) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  ResetEvent(static_cast<KEvent*>(o.get())); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtCreateSemaphore) {   // (handle_ptr, obj_attr, count, max)
  auto s = std::make_shared<KSemaphore>((int32_t)A(5).u32, (int32_t)A(6).u32);
  uint32_t h = AddHandle(s); wr32_opt(A(3).u32, h);
  TRACE("nx: [t%u] NtCreateSemaphore -> %08X cnt=%u max=%u", CurrentThread()->id, h, A(5).u32, A(6).u32);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtReleaseSemaphore) {  // (handle, release_count, prev_ptr)
  TRACE("nx: [t%u] NtReleaseSemaphore %08X n=%u lr=%08X", CurrentThread()->id, A(3).u32, A(4).u32, (uint32_t)ctx.lr);
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Semaphore) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  int32_t prev = ReleaseSemaphore(static_cast<KSemaphore*>(o.get()), (int32_t)A(4).u32);
  wr32_opt(A(5).u32, prev); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtCreateMutant) {      // (handle_ptr, obj_attr, initial_owner)
  auto m = std::make_shared<KMutant>();
  if (A(5).u32) { m->owner = CurrentThread(); m->recursion = 1; }
  wr32_opt(A(3).u32, AddHandle(m)); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtReleaseMutant) {
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Mutant) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  auto* m = static_cast<KMutant*>(o.get());
  std::lock_guard lk(g_wait_mu);
  if (m->owner == CurrentThread() && --m->recursion <= 0) { m->owner = nullptr; m->recursion = 0; g_wait_cv.notify_all(); }
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtCreateTimer) {       // (handle_ptr, obj_attr, timer_type: 0 notification, 1 sync)
  auto t = std::make_shared<KTimer>(A(5).u32 == 0);
  wr32_opt(A(3).u32, AddHandle(t)); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtSetTimerEx) {        // (handle, due_ptr, apc_routine, mode, apc_arg, resume, period_ms, ...)
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Timer) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  auto* t = static_cast<KTimer*>(o.get());
  int64_t due = (int64_t)rd64(A(4).u32);
  std::lock_guard lk(g_wait_mu);
  int64_t us = due < 0 ? (-due) / 10 : std::max<int64_t>(0, (due - (int64_t)SystemTime100ns()) / 10);
  t->due = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
  t->period_ms = (int32_t)A(9).u32; t->armed = true; t->signaled = false;
  g_wait_cv.notify_all(); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtCancelTimer) {
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Timer) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  std::lock_guard lk(g_wait_mu);
  static_cast<KTimer*>(o.get())->armed = false; wr32_opt(A(4).u32, 0); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtClose) { ret(ctx, CloseHandle(A(3).u32) ? X_STATUS_SUCCESS : X_STATUS_INVALID_HANDLE); }
NX_IMPORT(NtDuplicateObject) {   // (handle, new_handle_ptr, options)
  auto o = LookupHandle(A(3).u32);
  if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t h = AddHandle(o);
  wr32_opt(A(4).u32, h);
  if (A(5).u32 & 1) CloseHandle(A(3).u32);   // DUPLICATE_CLOSE_SOURCE
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtWaitForSingleObjectEx) {   // (handle, wait_mode, alertable, timeout_ptr)
  TRACE("nx: [t%u] NtWait %08X timeout_ptr=%08X lr=%08X", CurrentThread()->id, A(3).u32, A(6).u32, (uint32_t)ctx.lr);
  auto o = LookupHandle(A(3).u32);
  if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  ret(ctx, WaitSingle(o, A(6).u32, A(5).u32 != 0));
}
NX_IMPORT(NtWaitForMultipleObjectsEx) {   // (count, handles_ptr, wait_type, wait_mode, alertable, timeout_ptr)
  uint32_t n = A(3).u32; std::vector<std::shared_ptr<KObject>> v;
  for (uint32_t i = 0; i < n; i++) { auto o = LookupHandle(rd32(A(4).u32 + i * 4)); if (!o) { ret(ctx, X_STATUS_INVALID_HANDLE); return; } v.push_back(o); }
  ret(ctx, WaitMultiple(v, A(5).u32 == 0, A(8).u32, A(7).u32 != 0));
}

// ------------------------------------------------------------------ threads
NX_IMPORT(ExCreateThread) {
  // (handle_ptr, stack_size, thread_id_ptr, xapi_thread_startup, start_address, start_context, creation_flags)
  auto t = CreateGuestThread(A(4).u32 ? A(4).u32 : 0x40000, A(7).u32, A(8).u32, A(6).u32, A(9).u32);
  if (!t) { ret(ctx, X_STATUS_NO_MEMORY); return; }
  uint32_t h = AddHandle(t);
  wr32_opt(A(3).u32, h); wr32_opt(A(5).u32, t->id);
  StartGuestThread(t);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(ExTerminateThread) { ExitCurrentThread(A(3).u32); }
NX_IMPORT(NtResumeThread) {
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Thread) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  auto* t = static_cast<GuestThread*>(o.get());
  int prev = t->suspend_count.load();
  if (prev > 0) t->suspend_count--;
  { std::lock_guard lk(g_wait_mu); g_wait_cv.notify_all(); }
  wr32_opt(A(4).u32, prev); ret(ctx, X_STATUS_SUCCESS);
}

// ------------------------------------------------------------------ SList (Xenia xeInterlockedPopEntrySList)
// Header (8 bytes, big-endian): next u32, depth u16, sequence u16; swapped atomically as one 64-bit word, as the guest's
// inline push (ldarx/stdcx.) does. Was a weak stub returning 0: every pop saw an empty list.
NX_IMPORT(InterlockedPopEntrySList) {
  uint32_t p = A(3).u32;
  auto* w = reinterpret_cast<std::atomic<uint64_t>*>(host(p));
  uint64_t old = w->load(std::memory_order_acquire);
  for (;;) {
    uint64_t o = __builtin_bswap64(old);  // o: next << 32 | depth << 16 | sequence
    uint32_t next = (uint32_t)(o >> 32);
    if (!next) { ret(ctx, 0); return; }
    uint16_t depth = (uint16_t)(o >> 16), seq = (uint16_t)o;
    uint64_t n = ((uint64_t)rd32(next) << 32) | ((uint64_t)(uint16_t)(depth - 1) << 16) | seq;
    if (w->compare_exchange_weak(old, __builtin_bswap64(n), std::memory_order_acq_rel)) { ret(ctx, next); return; }
  }
}
