// Fable III native recomp: entry point.
#define NOMINMAX
#include "runtime/runtime.h"
#include "kernel/kernel.h"
#include <windows.h>
#include <io.h>
#include <share.h>
#include <cstdio>
#include <string>
#include <vector>

// nx_env.txt next to the exe: one NAME=VALUE per line, set as environment variables (diagnostic switches without
// touching the user's environment); '#' starts a comment. Loaded in the compiler init segment, before the static
// initializers of the other files read their getenv() switches.
#pragma init_seg(compiler)
static std::vector<std::string> g_nx_env_lines;
static const bool g_nx_env_loaded = [] {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring d = exe; d = d.substr(0, d.find_last_of(L'\\'));
  FILE* ef = _wfopen((d + L"\\nx_env.txt").c_str(), L"r");
  if (!ef) return false;
  char line[512];
  while (fgets(line, sizeof line, ef)) {
    std::string l = line; while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
    if (l.empty() || l[0] == '#' || l.find('=') == std::string::npos) continue;
    _putenv(l.c_str()); g_nx_env_lines.push_back(l);
  }
  fclose(ef);
  return true;
}();

int wmain(int argc, wchar_t** argv) {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring dir = exe;
  dir = dir.substr(0, dir.find_last_of(L'\\'));
  // Log next to the exe so nothing needs to be redirected.
  // Shared-read so the file can be inspected while the game is still running.
  FILE* lf = _wfsopen((dir + L"\\fable3.log").c_str(), L"w", _SH_DENYNO);
  if (lf) { _dup2(_fileno(lf), _fileno(stderr)); }
  setvbuf(stderr, nullptr, _IONBF, 0);
  for (auto& l : g_nx_env_lines) fprintf(stderr, "nx: nx_env.txt: %s\n", l.c_str());
  SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* e) -> LONG {
    fprintf(stderr, "nx: CRASH code %08lX at %p rva=%llX (access addr %p)\n", e->ExceptionRecord->ExceptionCode,
            e->ExceptionRecord->ExceptionAddress,
            (unsigned long long)((uintptr_t)e->ExceptionRecord->ExceptionAddress - (uintptr_t)GetModuleHandleW(nullptr)),
            e->ExceptionRecord->NumberParameters > 1 ? (void*)e->ExceptionRecord->ExceptionInformation[1] : nullptr);
    nx::LogCrashThread();
    if (e->ExceptionRecord->NumberParameters > 1) {
      MEMORY_BASIC_INFORMATION mbi{};
      VirtualQuery((void*)e->ExceptionRecord->ExceptionInformation[1], &mbi, sizeof mbi);
      fprintf(stderr, "nx: crash access type=%llu page state=%08lX protect=%08lX type=%08lX region_base=%p size=%llX\n",
              (unsigned long long)e->ExceptionRecord->ExceptionInformation[0], mbi.State, mbi.Protect, mbi.Type, mbi.BaseAddress,
              (unsigned long long)mbi.RegionSize);
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
  });
  nx::RuntimeOptions opt;
  // --game <dir> (the launcher passes it); otherwise game\ next to the exe, else the development folder.
  opt.game_dir = GetFileAttributesW((dir + L"\\game\\default.xex").c_str()) != INVALID_FILE_ATTRIBUTES
                     ? dir + L"\\game" : L"D:\\Games\\Xbox 360\\Fable 3\\Fable 3";
  opt.user_dir = dir + L"\\user";
  for (int i = 1; i + 1 < argc; i += 2) {
    std::wstring k = argv[i];
    if (k == L"--game") opt.game_dir = argv[i + 1];
    else if (k == L"--image") opt.image_path = argv[i + 1];
    else if (k == L"--user") opt.user_dir = argv[i + 1];
    else if (k == L"--language") nx::g_user_language = (uint32_t)_wtoi(argv[i + 1]);
  }
  if (!nx::RuntimeInit(opt)) return 1;
  return nx::RuntimeRun();
}
