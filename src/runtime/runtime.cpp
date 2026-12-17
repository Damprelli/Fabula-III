// Native runtime: process start-up, image loading, function table, MMIO, clock, entry point.
#define NOMINMAX
#include "../kernel/kernel.h"
#include "../kernel/vfs.h"
#include "runtime.h"
#include "window.h"
#include "../gpu/native_graphics.h"
#include "xex_loader.h"
#include <rex/chrono/clock.h>
#include <rex/image_info.h>
#include <rex/system/mmio_handler.h>
#include <rex/thread/mutex.h>
#include <windows.h>
#include <cstdio>
#include <fstream>
#include <vector>
#include <map>
#include <cstring>
#include <thread>

extern PPCFuncMapping PPCFuncMappings[];

// ------------------------------------------------------------------ rex:: symbols the generated code links against
namespace rex::thread {
std::recursive_mutex& global_critical_region::mutex() { static std::recursive_mutex m; return m; }
}
namespace rex::chrono {
uint64_t Clock::QueryGuestTickCount() {
  static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
  LARGE_INTEGER c; QueryPerformanceCounter(&c);
  uint64_t whole = (uint64_t)c.QuadPart / (uint64_t)f.QuadPart, rem = (uint64_t)c.QuadPart % (uint64_t)f.QuadPart;
  return whole * 50000000ull + rem * 50000000ull / (uint64_t)f.QuadPart;
}
}
namespace rex::runtime {
PPCFunc* ResolveIndirectFunction(uint32_t addr) {
  PPCFunc* f = nx::GuestFunction(addr);
  if (f) return f;
    nx::LogCrashThread();
    if (auto* t = nx::CurrentThread(); t && t->ctx) {
      auto& c = *t->ctx;
      nx::Log("nx: unresolved target=%08X lr=%08X sp=%08X r3=%08X r10=%08X r11=%08X r31=%08X",
          addr, (uint32_t)c.lr, c.r1.u32, c.r3.u32, c.r10.u32, c.r11.u32, c.r31.u32);
      for (uint32_t p : {c.r3.u32, c.r11.u32, c.r31.u32}) {
        uint32_t words[24]{}; SIZE_T bytes = 0;
        if (ReadProcessMemory(GetCurrentProcess(), nx::host(p), words, sizeof words, &bytes)) {
          std::string line;
          for (auto word : words) { char s[16]; snprintf(s, sizeof s, " %08X", __builtin_bswap32(word)); line += s; }
          nx::Log("nx: unresolved memory %08X:%s", p, line.c_str());
        }
      }
    }
  nx::Fatal("Indirect call to unresolved guest address %08X", addr);
}


namespace {
class NxMMIO : public MMIOHandler {
 public:
  bool CheckLoad(uint32_t addr, uint32_t* value) override {
    if (nx::AudioMmioRead(addr, value)) return true;   // 0x7FEA0000: APU/XMA
    *value = nx::GpuMmioRead(addr); return true;
  }
  bool CheckStore(uint32_t addr, uint32_t value) override {
    if (nx::AudioMmioWrite(addr, value)) return true;
    nx::GpuMmioWrite(addr, value); return true;
  }
};
}
MMIOHandler* MMIOHandler::global_handler() { static NxMMIO h; return &h; }
}  // namespace rex::runtime

// Midasm hook at 0x82CD1484 (fable_3_manifest.toml): the visibility consumer polled the fence and r7 points to its
// 15,000 flags, written by a memexport pass. Apply that pass's results before the CPU reads or clears them (ReX
// fable3_hook_consume_occlusion_readback). On timeout skip the consumer (jump), as ReX. NX_NOOCCLSYNC=1 disables.
bool fable3_hook_consume_occlusion_readback(PPCRegister& r7) {
  static const bool off = getenv("NX_NOOCCLSYNC") != nullptr;
  if (off) return false;
  static bool once = (nx::Log("nx: occlusion sync active"), true); (void)once;
  bool ok = nx::GraphicsMexSync(nx::GetMemory().PhysicalOf(r7.u32), 15000, 250);  // 15,000 one-byte flags (ReX kFable3OcclusionBytes)
  if (!ok) { static int w = 0; if (w++ < 5) nx::Log("nx: occlusion sync timed out"); }
  {  // diagnostic: visibility flag churn between consecutive reads of the same buffer (flicker = high churn)
    static std::map<uint32_t, std::vector<uint8_t>> prev; static unsigned calls = 0; static uint64_t changed = 0, nonzero = 0, total = 0;
    const uint8_t* f = nx::GetMemory().Translate(r7.u32); auto& pv = prev[r7.u32];
    if (pv.size() == 15000) for (int i = 0; i < 15000; ++i) { changed += pv[i] != f[i]; nonzero += f[i] != 0; }
    else pv.resize(15000);
    memcpy(pv.data(), f, 15000); total += 15000;
    if (++calls % 300 == 0) { nx::Log("nx: OCCL churn calls=%u buffers=%zu changed=%.3f%% nonzero=%.1f%%", calls, prev.size(), changed * 100.0 / total, nonzero * 100.0 / total); changed = nonzero = total = 0; }
  }
  return !ok;
}

namespace nx {

static bool LoadFile(const std::wstring& p, std::vector<uint8_t>& out) {
  std::ifstream f(p, std::ios::binary); if (!f) return false;
  f.seekg(0, std::ios::end); out.resize((size_t)f.tellg()); f.seekg(0);
  f.read((char*)out.data(), out.size()); return true;
}

extern std::wstring g_user_dir;
struct VarImport { uint32_t slot; const char* lib; uint32_t ordinal; const char* name; };
static const VarImport kVarImports[] = {
#include "../kernel/var_imports.inc"
};

static void SetupVariableImports() {
  for (const auto& v : kVarImports) {
    std::string n = v.name;
    uint32_t p = SystemAlloc(0x100);
    if (n == "XboxKrnlVersion") { wr16(p, 2); wr16(p + 2, 0); wr16(p + 4, 17559); wr16(p + 6, 0x0001); }
    else if (n == "VdGpuClockInMHz") wr32(p, 500);
    else if (n == "XboxHardwareInfo") { wr32(p, 0x20); wr8(p + 4, 6); wr8(p + 5, 1); wr8(p + 6, 0); wr8(p + 7, 0); wr16(p + 8, 0); }
    else if (n == "ExLoadedCommandLine") { memcpy(host(p), "default.xex", 12); }
    // others: zeroed storage is enough (object type pointers, device globals, monitor data)
    wr32(v.slot, p);
    if (n == "KeTimeStampBundle") g_timestamp_bundle = p;
  }
}

uint32_t g_timestamp_bundle = 0;

static void TimeStampThread() {
  // X_TIME_STAMP_BUNDLE: interrupt_time(8) system_time(8) tick_count(4)
  for (;;) {
    if (g_timestamp_bundle) {
      uint64_t t = SystemTime100ns();
      wr64(g_timestamp_bundle + 0, t); wr64(g_timestamp_bundle + 8, t);
      wr32(g_timestamp_bundle + 16, (uint32_t)GetTickCount64());
    }
    Sleep(1);
  }
}

bool RuntimeInit(const RuntimeOptions& opt) {
  auto& mem = GetMemory();
  if (!mem.Init()) return false;

  std::vector<uint8_t> img;
  if (!opt.image_path.empty()) {
    if (!LoadFile(opt.image_path, img)) { Log("nx: cannot read image %ls", opt.image_path.c_str()); return false; }
  } else {
    XexImage x; std::string err;
    if (!LoadXexImage(opt.game_dir + L"\\default.xex", x, err)) { Log("nx: cannot load default.xex: %s", err.c_str()); return false; }
    if (x.base != kImageBase) { Log("nx: unexpected XEX base %08X", x.base); return false; }
    img = std::move(x.image);
  }
  if (!mem.v80000000.AllocFixed((uint32_t)kImageBase, (uint32_t)kImageSize, true)) { Log("nx: image allocation failed"); return false; }
  memcpy(host((uint32_t)kImageBase), img.data(), std::min<size_t>(img.size(), kImageSize));

  // Host function table that recompiled indirect calls index into.
  uint32_t table_base = (uint32_t)(kImageBase + kImageSize), table_size = (uint32_t)((kCodeSize + kThunkReserve) * 2);
  if (!mem.v80000000.AllocFixed(table_base, table_size, true)) { Log("nx: function table allocation failed"); return false; }
  size_t count = 0;
  for (PPCFuncMapping* m = PPCFuncMappings; m->guest; m++, count++)
    *reinterpret_cast<PPCFunc**>(host(table_base) + (uint64_t)(m->guest - kCodeBase) * 2) = m->host;
  Log("nx: %zu guest functions registered", count);
  // Debug aid: NX_TRACEFN=<hex guest address> logs arguments of a function reached through indirect calls.
  if (const char* tf = getenv("NX_TRACEFN")) {
    static uint32_t s_addr; static PPCFunc* s_orig;
    s_addr = (uint32_t)strtoul(tf, nullptr, 16);
    PPCFunc** slot = reinterpret_cast<PPCFunc**>(host(table_base) + (uint64_t)(s_addr - kCodeBase) * 2);
    s_orig = *slot;
    *slot = [](PPCContext& c, uint8_t* b) {
      static std::atomic<int> n{0};
      static std::atomic<int> odd{0};
      bool unusual = c.r6.u32 > 0x1000 || (int32_t)c.r6.u32 < 0;
      if ((n++ < 10) || (unusual && odd++ < 30)) {
        uint32_t w[8]; for (int i = 0; i < 8; i++) w[i] = c.r4.u32 >= 0x10000 ? rd32(c.r4.u32 + i * 4) : 0;
        Log("nx: TRACE %08X r3=%08X r4=%08X r5=%08X r6=%08X f1=%g lr=%08X [r4]: %08X %08X %08X %08X %08X %08X %08X %08X",
            s_addr, c.r3.u32, c.r4.u32, c.r5.u32, c.r6.u32, c.f1.f64, (uint32_t)c.lr, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
      }
      s_orig(c, b);
    };
    Log("nx: tracing %08X", s_addr);
  }

  g_user_dir = opt.user_dir;
  VfsMount("game:", opt.game_dir);
  VfsMount("hdd:", opt.user_dir + L"\\hdd");
  VfsMount("cache0:", opt.user_dir + L"\\cache0");
  VfsMount("cache1:", opt.user_dir + L"\\cache1");
  CreateDirectoryW(opt.user_dir.c_str(), nullptr);

  SetupVariableImports();
  std::thread(TimeStampThread).detach();
  std::thread([] { for (;;) { Sleep(10000); GpuLogState(); Log("nx: -- thread state --"); DumpThreads(); } }).detach();
  return true;
}

int RuntimeRun() {
  if (!WindowInit()) { Log("nx: window initialization failed"); return 1; }
  GraphicsPrecompileShaders(WindowPump, WindowSetStatus);
  auto t = CreateGuestThread(0x100000, 0x82DABC78, 0, 0, 0);
  if (!t) { Log("nx: could not create the main thread"); return 1; }
  AddHandle(t);
  if (!StartGuestThread(t)) return 1;
  for (;;) {
    if (!WindowPump()) ExitProcess(0);
    { std::unique_lock lk(g_wait_mu); g_wait_cv.wait_for(lk, std::chrono::milliseconds(5), [&] { return t->finished.load(); }); }
    if (t->finished) break;
  }
  Log("nx: main thread returned %08X", t->exit_code);
  return (int)t->exit_code;
}

}  // namespace nx
