#pragma once
// Cheap timestamps for per-packet / per-draw profiling and polling throttles. QueryPerformanceCounter costs ~10-20x
// more here (the 16:29 CP profile spent ~12% in ntdll under the profiling QPC calls); the invariant TSC is read with
// one instruction. TscPerSec() is calibrated once against QPC (~20 ms, first call).
#include <cstdint>
#include <intrin.h>
#include <windows.h>

namespace nx {
inline uint64_t Tsc() { return __rdtsc(); }
inline double TscPerSec() {
  static const double f = [] {
    LARGE_INTEGER q0, q1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0); uint64_t t0 = __rdtsc();
    do { QueryPerformanceCounter(&q1); } while ((q1.QuadPart - q0.QuadPart) * 50 < qf.QuadPart);  // 20 ms
    uint64_t t1 = __rdtsc();
    return (double)(t1 - t0) * (double)qf.QuadPart / (double)(q1.QuadPart - q0.QuadPart);
  }();
  return f;
}
inline uint64_t TscToUs(uint64_t ticks) { return (uint64_t)((double)ticks * 1e6 / TscPerSec()); }
}  // namespace nx
