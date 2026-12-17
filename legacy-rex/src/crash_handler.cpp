// fable_3 - crash reports
//
// The SDK has no crash handler on Windows: an unhandled exception just closes
// the game, and fable_3.log is overwritten on the next start. This writes, in
// <exe folder>\crashes\:
//   crash_<time>.dmp  minidump (threads, stacks, modules)
//   crash_<time>.txt  exception, faulting module+offset, stack (module+offset)
//   crash_<time>.log  copy of fable_3.log at the moment of the crash
// so players can send the files without reproducing the crash again.

#ifdef _WIN32

#include <windows.h>

#include <dbghelp.h>

#include <csignal>
#include <cstdio>
#include <cwchar>

#pragma comment(lib, "dbghelp.lib")

namespace {

wchar_t g_exe_dir[MAX_PATH];
volatile LONG g_in_crash = 0;

void ModuleOffset(DWORD64 address, wchar_t* out, size_t out_len) {
  HMODULE module = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(address), &module) &&
      module) {
    wchar_t path[MAX_PATH] = L"?";
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    swprintf(out, out_len, L"%ls+0x%llX", name,
             static_cast<unsigned long long>(address -
                                             reinterpret_cast<DWORD64>(module)));
  } else {
    swprintf(out, out_len, L"0x%016llX", static_cast<unsigned long long>(address));
  }
}

void WriteReport(EXCEPTION_POINTERS* info, const wchar_t* reason) {
  if (InterlockedExchange(&g_in_crash, 1)) return;  // one report per process

  wchar_t dir[MAX_PATH];
  swprintf(dir, MAX_PATH, L"%ls\\crashes", g_exe_dir);
  CreateDirectoryW(dir, nullptr);

  SYSTEMTIME t;
  GetLocalTime(&t);
  wchar_t base[MAX_PATH];
  swprintf(base, MAX_PATH, L"%ls\\crash_%04u%02u%02u_%02u%02u%02u", dir, t.wYear,
           t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);

  // Copy the log first: it is the most useful part and needs no dbghelp.
  wchar_t log_src[MAX_PATH], log_dst[MAX_PATH];
  swprintf(log_src, MAX_PATH, L"%ls\\fable_3.log", g_exe_dir);
  swprintf(log_dst, MAX_PATH, L"%ls.log", base);
  CopyFileW(log_src, log_dst, FALSE);

  wchar_t path[MAX_PATH];
  swprintf(path, MAX_PATH, L"%ls.txt", base);
  FILE* txt = _wfopen(path, L"w, ccs=UTF-8");
  if (txt) {
    fwprintf(txt, L"Fable III recomp crash (%ls)\n", reason);
    fwprintf(txt, L"Thread: %lu\n", GetCurrentThreadId());
    if (info && info->ExceptionRecord) {
      const EXCEPTION_RECORD* rec = info->ExceptionRecord;
      wchar_t where[MAX_PATH + 32];
      ModuleOffset(reinterpret_cast<DWORD64>(rec->ExceptionAddress), where,
                   _countof(where));
      fwprintf(txt, L"Exception: 0x%08lX at %ls\n", rec->ExceptionCode, where);
      if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
          rec->NumberParameters >= 2) {
        fwprintf(txt, L"Access: %ls 0x%016llX\n",
                 rec->ExceptionInformation[0] == 0   ? L"read"
                 : rec->ExceptionInformation[0] == 1 ? L"write"
                                                     : L"execute",
                 static_cast<unsigned long long>(rec->ExceptionInformation[1]));
      }
    }
    if (info && info->ContextRecord) {
      const CONTEXT& c = *info->ContextRecord;
      fwprintf(txt,
               L"RIP=%016llX RSP=%016llX RAX=%016llX RBX=%016llX\n"
               L"RCX=%016llX RDX=%016llX RSI=%016llX RDI=%016llX\n"
               L"R8 =%016llX R9 =%016llX R12=%016llX R13=%016llX\n"
               L"R14=%016llX R15=%016llX\n",
               c.Rip, c.Rsp, c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9,
               c.R12, c.R13, c.R14, c.R15);

      // Stack: module+offset per frame (map against the build's PDB/map).
      HANDLE process = GetCurrentProcess();
      SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
      SymInitializeW(process, g_exe_dir, TRUE);
      CONTEXT ctx = c;
      STACKFRAME64 frame = {};
      frame.AddrPC.Offset = ctx.Rip;
      frame.AddrPC.Mode = AddrModeFlat;
      frame.AddrFrame.Offset = ctx.Rbp;
      frame.AddrFrame.Mode = AddrModeFlat;
      frame.AddrStack.Offset = ctx.Rsp;
      frame.AddrStack.Mode = AddrModeFlat;
      fwprintf(txt, L"\nStack:\n");
      for (int i = 0; i < 64; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(),
                         &frame, &ctx, nullptr, SymFunctionTableAccess64,
                         SymGetModuleBase64, nullptr) ||
            frame.AddrPC.Offset == 0) {
          break;
        }
        wchar_t where[MAX_PATH + 32];
        ModuleOffset(frame.AddrPC.Offset, where, _countof(where));
        char sym_buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(sym_buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(process, frame.AddrPC.Offset, &disp, sym)) {
          fwprintf(txt, L"  %2d %ls  %hs+0x%llX\n", i, where, sym->Name,
                   static_cast<unsigned long long>(disp));
        } else {
          fwprintf(txt, L"  %2d %ls\n", i, where);
        }
      }
      SymCleanup(process);
    }
    fclose(txt);
  }

  swprintf(path, MAX_PATH, L"%ls.dmp", base);
  HANDLE dump = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (dump != INVALID_HANDLE_VALUE) {
    MINIDUMP_EXCEPTION_INFORMATION mei = {};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = info;
    mei.ClientPointers = FALSE;
    MiniDumpWriteDump(
        GetCurrentProcess(), GetCurrentProcessId(), dump,
        static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo |
                                   MiniDumpWithUnloadedModules |
                                   MiniDumpWithIndirectlyReferencedMemory),
        info ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(dump);
  }

  wchar_t msg[MAX_PATH * 2];
  swprintf(msg, _countof(msg),
           L"Fable III crashed.\n\nA crash report was saved in:\n%ls\n\n"
           L"Please send the crash_* files (.txt, .log, .dmp) with your bug report.",
           dir);
  if (!GetEnvironmentVariableW(L"FABLE3_CRASH_NO_DIALOG", nullptr, 0))
    MessageBoxW(nullptr, msg, L"Fable III Recompiled", MB_OK | MB_ICONERROR | MB_TOPMOST);
}

LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS* info) {
  WriteReport(info, L"unhandled exception");
  return EXCEPTION_EXECUTE_HANDLER;
}

void AbortHandler(int) {
  CONTEXT ctx = {};
  RtlCaptureContext(&ctx);
  EXCEPTION_RECORD rec = {};
  rec.ExceptionCode = 0xE0000001;  // marker: abort()/std::terminate
  rec.ExceptionAddress = reinterpret_cast<void*>(ctx.Rip);
  EXCEPTION_POINTERS info = {&rec, &ctx};
  WriteReport(&info, L"abort");
  TerminateProcess(GetCurrentProcess(), 3);
}

void PureCallHandler() { AbortHandler(0); }

void InvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*,
                             unsigned int, uintptr_t) {
  AbortHandler(0);
}

struct CrashHandlerInstaller {
  CrashHandlerInstaller() {
    GetModuleFileNameW(nullptr, g_exe_dir, MAX_PATH);
    if (wchar_t* slash = wcsrchr(g_exe_dir, L'\\')) *slash = 0;
    SetUnhandledExceptionFilter(UnhandledFilter);
    signal(SIGABRT, AbortHandler);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_purecall_handler(PureCallHandler);
    _set_invalid_parameter_handler(InvalidParameterHandler);
  }
} g_crash_handler_installer;

}  // namespace

#endif  // _WIN32
