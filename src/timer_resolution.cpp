// Raise the Windows timer resolution to 0.5 ms for the whole session, as
// Xenia does (win32_high_freq). Without it every short guest wait or sleep
// (KeDelayExecutionThread, timed KeWaitFor*) can round up to the 15.6 ms
// default tick, which shows up as frame drops in CPU-heavy scenes.
#include <windows.h>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(fable3_high_timer_resolution, true, "Fable3",
                    "Request 0.5 ms Windows timer resolution (like Xenia win32_high_freq)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

void Fable3RaiseTimerResolution() {
  if (!REXCVAR_GET(fable3_high_timer_resolution)) {
    return;
  }
  using NtSetTimerResolutionFn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
  using NtQueryTimerResolutionFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) {
    return;
  }
  auto set_res = reinterpret_cast<NtSetTimerResolutionFn>(
      GetProcAddress(ntdll, "NtSetTimerResolution"));
  auto query_res = reinterpret_cast<NtQueryTimerResolutionFn>(
      GetProcAddress(ntdll, "NtQueryTimerResolution"));
  if (!set_res || !query_res) {
    return;
  }
  ULONG min_res = 0, max_res = 0, cur_res = 0;
  query_res(&min_res, &max_res, &cur_res);
  // max_res is the finest supported interval (100 ns units), usually 5000.
  ULONG actual = 0;
  set_res(max_res, TRUE, &actual);
  // Windows 11 ignores the request for processes without a visible window
  // unless they opt out of timer-resolution power throttling.
  PROCESS_POWER_THROTTLING_STATE state{};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
  state.StateMask = 0;
  SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
  REXLOG_INFO("Fable III: timer resolution {:.2f} ms -> {:.2f} ms", cur_res / 10000.0,
              actual / 10000.0);
}
