// Native runtime: the few rex:: services the XMA decoder (ported from Xenia/ReXGlue, BSD) needs,
// implemented on the native runtime (guest memory views, Win32 events, nx::Log).
#pragma once
#include <rex/types.h>
#include <rex/assert.h>
#include <rex/math.h>
#include <rex/bit.h>
#include <rex/memory/ring_buffer.h>
#include <rex/stream.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include "../core/memory.h"

namespace nx { void Log(const char* fmt, ...); }

#define REXAPU_ERROR(...) ((void)0)
#define REXAPU_WARN(...) ((void)0)
#define REXAPU_INFO(...) ((void)0)
#define REXAPU_DEBUG(...) ((void)0)
#define REXAPU_NOISY_DEBUG(...) ((void)0)
#define SCOPE_profile_cpu_f(...) ((void)0)
#define SCOPE_profile_cpu_i(...) ((void)0)

namespace rex {
using X_STATUS = uint32_t;
namespace memory {
// Guest memory as the XMA code sees it: virtual addresses via the 4 GB view, physical via the 512 MB view.
class Memory {
 public:
  template <typename T = uint8_t*>
  T TranslateVirtual(uint32_t guest) const {
    uint64_t off = guest >= 0xE0000000u ? 0x1000u : 0;   // Win32 host offset of the E0000000 view (as host())
    return reinterpret_cast<T>(nx::GetMemory().base() + guest + off);
  }
  template <typename T = uint8_t*>
  T TranslatePhysical(uint32_t phys) const {
    return reinterpret_cast<T>(nx::GetMemory().phys_base() + (phys & 0x1FFFFFFFu));
  }
  uint32_t GetPhysicalAddress(uint32_t guest) const { return nx::GetMemory().PhysicalOf(guest); }
};
template <typename T>
inline void copy_and_swap(T* dst, const T* src, size_t count) {
  for (size_t i = 0; i < count; ++i) dst[i] = rex::byte_swap(src[i]);
}
}  // namespace memory

namespace thread {
class Event {
 public:
  explicit Event(bool manual, bool initial) : h_(CreateEventW(nullptr, manual, initial, nullptr)) {}
  ~Event() { CloseHandle(h_); }
  static std::unique_ptr<Event> CreateAutoResetEvent(bool initial) { return std::make_unique<Event>(false, initial); }
  static std::unique_ptr<Event> CreateManualResetEvent(bool initial) { return std::make_unique<Event>(true, initial); }
  void Set() { SetEvent(h_); }
  void Reset() { ResetEvent(h_); }
  HANDLE handle() const { return h_; }
 private:
  HANDLE h_;
};
enum class WaitResult { kSuccess, kTimeout, kFailed };
inline WaitResult Wait(Event* e, bool, std::chrono::milliseconds timeout = std::chrono::milliseconds(INFINITE)) {
  DWORD r = WaitForSingleObject(e->handle(), timeout.count() >= INFINITE ? INFINITE : (DWORD)timeout.count());
  return r == WAIT_OBJECT_0 ? WaitResult::kSuccess : r == WAIT_TIMEOUT ? WaitResult::kTimeout : WaitResult::kFailed;
}
class Fence {
 public:
  void Signal() { std::lock_guard lk(m_); s_ = true; cv_.notify_all(); }
  void Wait() { std::unique_lock lk(m_); cv_.wait(lk, [&] { return s_; }); s_ = false; }
 private:
  std::mutex m_; std::condition_variable cv_; bool s_ = false;
};
}  // namespace thread
}  // namespace rex
