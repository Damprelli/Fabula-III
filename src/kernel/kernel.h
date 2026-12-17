// Native runtime: kernel object model (handles, dispatcher objects, threads, waits).
#pragma once
#include <deque>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include "../runtime/guest.h"

namespace nx {

enum class KType { Event, Semaphore, Mutant, Timer, Thread, File, Other };

struct GuestThread;

// Every wait/signal in the system goes through one mutex + condition variable.
// Simple and correct; contention is low for the object counts a game uses.
extern std::mutex g_wait_mu;
extern std::condition_variable g_wait_cv;

struct KObject : std::enable_shared_from_this<KObject> {
  explicit KObject(KType t) : type(t) {}
  virtual ~KObject() {}
  KType type;
  uint32_t handle = 0;     // 0 if none
  uint32_t guest_ptr = 0;  // dispatcher header in guest memory (0 if none)
  // Called with g_wait_mu held.
  virtual bool Signaled(GuestThread* waiter) { return false; }
  virtual void Acquire(GuestThread* waiter) {}
  virtual bool HasDeadline(std::chrono::steady_clock::time_point* /*when*/) { return false; }
};

struct KEvent : KObject {
  KEvent(bool manual, bool state) : KObject(KType::Event), manual_reset(manual), signaled(state) {}
  bool manual_reset, signaled;
  bool Signaled(GuestThread*) override { return signaled; }
  void Acquire(GuestThread*) override { if (!manual_reset) signaled = false; }
};
struct KSemaphore : KObject {
  KSemaphore(int32_t c, int32_t m) : KObject(KType::Semaphore), count(c), maximum(m) {}
  int32_t count, maximum;
  bool Signaled(GuestThread*) override { return count > 0; }
  void Acquire(GuestThread*) override { count--; }
};
struct KMutant : KObject {
  KMutant() : KObject(KType::Mutant) {}
  GuestThread* owner = nullptr;
  int32_t recursion = 0;
  bool Signaled(GuestThread* w) override { return owner == nullptr || owner == w; }
  void Acquire(GuestThread* w) override { owner = w; recursion++; }
};
struct KTimer : KObject {
  KTimer(bool manual) : KObject(KType::Timer), manual_reset(manual) {}
  bool manual_reset, signaled = false, armed = false;
  std::chrono::steady_clock::time_point due;
  int64_t period_ms = 0;
  bool Signaled(GuestThread*) override;
  void Acquire(GuestThread*) override { if (!manual_reset) signaled = false; }
  bool HasDeadline(std::chrono::steady_clock::time_point* when) override;
};
struct KFile;  // defined in io module
bool WatchOverlap(uint32_t phys, uint32_t len);  // write_watch.cpp (NX_WATCH debug)
void WatchDisarm();
void LmTraceFileRead(uint32_t phys, uint32_t len, const wchar_t* path, uint64_t off, uint32_t lr, uint32_t frame, bool begin);  // NX_LMTRACE debug
void LmTraceDraw(const uint32_t* regs, uint32_t frame);
void LmTrace2Read(uint32_t va, uint32_t len, const wchar_t* path, uint64_t off);
void LmTrace2Copy(uint32_t dst, uint32_t src, uint32_t len, uint32_t strm);
void LmTrace3Read(uint32_t va, uint32_t len, const wchar_t* path, uint64_t off, bool after);
uint32_t GraphicsFrameCount();
// gpu/page_tracker.cpp: physical page write tracking for the GPU buffer caches.
uint32_t PagesProtect(uint32_t phys, uint32_t len);                    // before reading; returns the epoch (0 = not tracked)
bool PagesCleanSince(uint32_t phys, uint32_t len, uint32_t epoch);   // no write to the range since PagesProtect gave epoch
void PagesInvalidate(uint32_t phys, uint32_t len);                   // host syscalls writing guest memory (ReadFile)
uint64_t PagesFaults();
uint64_t PagesProtectedPages();
uint64_t PagesProtectCalls();
bool PagesEnabled();

struct GuestThread : KObject {
  GuestThread() : KObject(KType::Thread) {}
  uint32_t id = 0;
  uint32_t stack_low = 0, stack_high = 0;
  uint32_t pcr = 0, tls_static = 0, tls_slots = 0, kthread = 0;
  uint32_t entry = 0, arg = 0, startup = 0, flags = 0;
  uint32_t exit_code = 0;
  std::atomic<bool> finished{false};
  std::atomic<int> suspend_count{0};
  std::atomic<bool> started{false};
  std::atomic<bool> terminate_requested{false};
  void* host_thread = nullptr;
  PPCContext* ctx = nullptr;
  std::function<void(PPCContext&)> host_main;   // if set, runs instead of a guest entry point
  int priority = 0;
  std::string name;
  std::atomic<uint32_t> wait_obj{0};      // diagnostics: what this thread is blocked on (0 = running)
  std::deque<std::array<uint32_t, 4>> apcs;   // pending user APCs (routine, ctx, arg1, arg2); guarded by g_wait_mu
  std::atomic<const char*> last_import{nullptr};
  std::atomic<uint64_t> import_calls{0};
  std::atomic<uint32_t> last_lr{0};
  std::atomic<uint32_t> last_r1{0};
  std::atomic<int> wait_kind{0};         // 0 none, 1 object wait, 2 critical section
  std::atomic<uint32_t> wait_time_ms{0};
  uint32_t affinity = 0;
  bool Signaled(GuestThread*) override { return finished; }
};

GuestThread* CurrentThread();
void DumpThreads();
void LogCrashThread();   // diagnostics: logs what every guest thread is waiting on
std::shared_ptr<GuestThread> CreateGuestThread(uint32_t stack_size, uint32_t entry, uint32_t arg,
                                               uint32_t startup, uint32_t flags);
bool StartGuestThread(const std::shared_ptr<GuestThread>& t);
// Runs fn on a new thread that owns a guest context (PCR/TLS/stack) so it may call guest code.
std::shared_ptr<GuestThread> StartHostGuestThread(std::function<void(PPCContext&)> fn, uint32_t stack_size = 0x40000);   // begins host execution
void ExitCurrentThread(uint32_t code);

// Handles & guest-pointer objects.
uint32_t AddHandle(const std::shared_ptr<KObject>& o);
std::shared_ptr<KObject> LookupHandle(uint32_t handle);   // supports pseudo-handles
bool CloseHandle(uint32_t handle);
std::shared_ptr<KObject> ObjectFromGuest(uint32_t guest_ptr);  // KEVENT/KSEMAPHORE/... pointers
uint32_t GuestPtrFor(const std::shared_ptr<KObject>& o);     // allocates a header if needed

// Signal helpers (take g_wait_mu internally).
int32_t SetEvent(KEvent* e);
int32_t ResetEvent(KEvent* e);
int32_t ReleaseSemaphore(KSemaphore* s, int32_t n);

// timeout_ptr: guest pointer to LARGE_INTEGER, 0 = infinite.
X_STATUS WaitMultiple(const std::vector<std::shared_ptr<KObject>>& objs, bool wait_all,
                      uint32_t timeout_ptr, bool alertable);
X_STATUS WaitSingle(const std::shared_ptr<KObject>& o, uint32_t timeout_ptr, bool alertable);

// System allocator for kernel-owned guest blocks (PCR/TLS/KTHREAD/etc.).
uint32_t SystemAlloc(uint32_t size, uint32_t align = 16);
void SystemFree(uint32_t addr);

// Time.
uint64_t SystemTime100ns();   // FILETIME-style, 1601 epoch
struct KernelConfig {
  uint32_t tls_slot_count = 0x40, tls_data_size = 0x20, tls_raw_addr = 0x835ca800, tls_raw_size = 0x20;
};
extern KernelConfig g_kcfg;

PPCFunc* GuestFunction(uint32_t guest_addr);
void CallGuest(PPCContext& ctx, uint32_t addr);
void QueueApc(GuestThread* t, uint32_t routine, uint32_t context, uint32_t a1, uint32_t a2);
std::vector<uint32_t> PendingApcArgs();  // current thread: arg1 of queued APCs
bool RunPendingApcs();   // current thread: runs queued APCs; true if any ran
X_STATUS AlertableSleep(uint32_t timeout_ms, bool alertable);   // returns 0xC0 (USER_APC) if interrupted by an APC

}  // namespace nx
