// Native D3D11 backend. All D3D11 work happens on the PM4 consumer thread.
// Render targets are host textures keyed by EDRAM base (no EDRAM emulation); resolves are host copies
// keyed by guest destination address; swap presents the resolved texture of the frontbuffer address.
#define NOMINMAX
#include "native_graphics.h"
#include "xenos_hlsl.h"
#include "upscaler.h"
#include <rex/graphics/xenos.h>
#include "../runtime/window.h"
#include "../kernel/kernel.h"
#include "../runtime/runtime.h"
#include "../core/memory.h"
#include <windows.h>
#include <d3d11_1.h>
#include <d3d11sdklayers.h>
#include <d3dcompiler.h>
#include <nmmintrin.h>
#include "shader_cpu.h"
#include "tsc.h"
namespace nx::cpu { using CpuVs = void (*)(VsState&); CpuVs FindCpuVertexShader(uint64_t hash); }
#include <atomic>
namespace nx { extern std::atomic<const char*> g_cp_where; }
// Hang diagnostics: names the blocking call the CP thread is in (printed by GpuLogState every 10 s).
struct CpWhere { const char* prev; explicit CpWhere(const char* w) : prev(nx::g_cp_where.exchange(w, std::memory_order_relaxed)) {} ~CpWhere() { nx::g_cp_where.store(prev, std::memory_order_relaxed); } };
#include <unordered_set>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <tuple>
#include <deque>
#include <unordered_map>
#include <thread>
#include <future>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <array>
#include <map>
#include <vector>
#include <cstring>
namespace nx {
// F2 video menu + FPS counter: ImGui port of the REX menu (src/gpu/video_menu.cpp).
void VideoMenuRender(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11RenderTargetView* target, uint32_t width,
                     uint32_t height, uint32_t present_count);
}
using Microsoft::WRL::ComPtr;
namespace nx {
namespace {
std::array<uint32_t, 0x5000> registers{};
uint64_t shaders[2]{};
std::set<uint64_t> saved_shaders;
std::set<std::pair<uint64_t, uint64_t>> saved_draws;
ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;
ComPtr<IDXGISwapChain> swapchain;
ComPtr<ID3D11RenderTargetView> target;
ComPtr<ID3D11Texture2D> backbuffer;

struct HostTexture {
  ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11ShaderResourceView> srv; uint32_t w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
  float rs = 1;  // resolution scale of the contents (resolved textures rendered from scaled EDRAM targets)
};
constexpr uint32_t kRtW = 1920, kRtH = 1088;
// Internal resolution scale (NX_RESSCALE=2/3, as Xenia's draw_resolution_scale): EDRAM proxies, viewports and scissors
// are S x guest pixels. The fp32 k_16_16_16_16 proxies (texture bakes resolved to memory) stay 1x, as do depth and small
// resolves (CPU write-backs, HZB pyramid); large colour resolves keep the scaled image and shaders see guest texel sizes.
// Settings snapshot, refreshed at frame boundaries (GraphicsPresent) from the video menu; NX_RESSCALE / NX_UPSCALER /
// NX_UPQUALITY override it. Scales are fractional (upscaler quality modes: 1.0 / 1.5 / 1.7 / 2.0 / 3.0).
struct ScaleCfg { float out = 1; int up = 0, quality = 1; bool operator!=(const ScaleCfg& o) const { return out != o.out || up != o.up || quality != o.quality; } };
static ScaleCfg g_cfg;
static float QualityRatio(int q) { static const float r[5] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f}; return r[std::clamp(q, 0, 4)]; }
static float ResScale() { return g_cfg.out; }
static uint32_t Sz(uint32_t v, float s) { return std::max(1u, (uint32_t)std::ceil((float)v * s - 0.01f)); }  // scaled size in host pixels
static uint32_t QS(float s) { return (uint32_t)(s * 16.f + 0.5f) & 63u; }  // scale in map keys
// Upscaler (NX_UPSCALER / menu: 0 off, 1 FSR 3.1, 2 XeSS, 9 bilinear test): the scene phase of a frame (up to the HDR
// scene resolve) renders at RenderScale(); the upscaler writes the scene at ResScale() and the post phase (post-processing,
// composite, HUD) renders at ResScale().
static int Upscaler() { return g_cfg.up; }
static float RenderScale() { return Upscaler() ? ResScale() / QualityRatio(g_cfg.quality) : ResScale(); }
static bool g_post_phase = false;  // set at the scene resolve, cleared at present
static float CurScale() { return g_post_phase ? ResScale() : RenderScale(); }
static float TargetScale(DXGI_FORMAT f) { return f == DXGI_FORMAT_R32G32B32A32_FLOAT ? 1.f : CurScale(); }
// Host sample taken per guest pixel when a scaled target is resolved at 1x: ceil((x + 0.5) * S - 1), the nearest host pixel
// centre at or left of the guest centre (sample 0 at 2x, the centre at 3x). Sample S/2 at 2x sits half a guest texel
// right/down, and the HZB reducer (point fetches at +-0.5 texel offsets) then reads the neighbouring 2x2 block: wrong
// occlusion depths and visible scenery culled.
static float g_tex_scale = 1;  // set by GetGuestTexture: resolution scale of the returned view
static std::atomic<uint32_t> g_frame_draws_v{0};  // draws of the last presented frame (GraphicsLastFrameDraws)
std::map<uint32_t, HostTexture> edram_targets;   // keyed by EdramKey(base, host format) (EDRAM tiles)
std::map<uint32_t, HostTexture> resolved;        // keyed by guest physical destination address
struct DepthTexture { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11DepthStencilView> dsv; ComPtr<ID3D11ShaderResourceView> srv; uint32_t w = 0, h = 0; };
std::map<uint32_t, DepthTexture> depth_targets;

constexpr uint32_t kRB_SURFACE_INFO = 0x2000, kRB_COLOR_INFO = 0x2001, kRB_DEPTH_INFO = 0x2002, kRB_MODECONTROL = 0x2208,
    kRB_COPY_CONTROL = 0x2318, kRB_COPY_DEST_BASE = 0x2319, kRB_COPY_DEST_PITCH = 0x231A, kRB_COLOR_CLEAR = 0x231E,
    kPA_SC_WINDOW_SCISSOR_TL = 0x2081, kPA_SC_WINDOW_SCISSOR_BR = 0x2082, kPA_CL_VTE_CNTL = 0x2206,
    kPA_CL_VPORT_XSCALE = 0x210F, kRB_DEPTHCONTROL = 0x2200, kRB_BLENDCONTROL0 = 0x2201, kRB_COLOR_MASK = 0x2104,
    kPA_SU_SC_MODE_CNTL = 0x2205, kSQ_VS_CONST = 0x2307, kSQ_PS_CONST = 0x2308, kRB_BLEND_RGBA = 0x2105;

uint32_t Reg(uint32_t i) { return registers[i]; }
float RegF(uint32_t i) { float f; memcpy(&f, &registers[i], 4); return f; }

std::filesystem::path CaptureDirectory() {
  wchar_t path[MAX_PATH]; GetModuleFileNameW(nullptr, path, MAX_PATH);
  auto dir = std::filesystem::path(path).parent_path() / "gpu-capture";
  std::filesystem::create_directories(dir); return dir;
}

bool InitDevice() {
  if (device) return true;
  if (!WindowHandle()) return false;
  DXGI_SWAP_CHAIN_DESC desc{}; desc.BufferDesc.Width = 1280; desc.BufferDesc.Height = 720;
  desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2;
  desc.OutputWindow = (HWND)WindowHandle(); desc.Windowed = TRUE;
  desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  D3D_FEATURE_LEVEL level;
  UINT dev_flags = getenv("NX_D3DDEBUG") ? D3D11_CREATE_DEVICE_DEBUG : 0;
  HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, dev_flags,
      nullptr, 0, D3D11_SDK_VERSION, &desc, &swapchain, &device, &level, &context);
  if (FAILED(hr) && dev_flags) { Log("nx: D3D debug layer unavailable (%08X)", (uint32_t)hr); hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      nullptr, 0, D3D11_SDK_VERSION, &desc, &swapchain, &device, &level, &context); }
  if (FAILED(hr)) { Log("nx: D3D11 initialization failed %08X", (uint32_t)hr); return false; }
  ComPtr<ID3D11Texture2D> buffer;
  if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
      FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target))) return false;
  backbuffer = buffer;
  float black[4] = {0, 0, 0, 1}; context->ClearRenderTargetView(target.Get(), black);
  if (dev_flags) { ID3D11InfoQueue* iq = nullptr; if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq)))) { iq->Release(); Log("nx: D3D debug layer active"); } }
  Log("nx: native D3D11 device initialized feature_level=%X", level);
  return true;
}

HostTexture& GetTexture(std::map<uint32_t, HostTexture>& m, uint32_t key, uint32_t w, uint32_t h, DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
  HostTexture& t = m[key];
  if (t.tex && t.w == w && t.h == h && t.fmt == fmt) return t;
  t = {}; t.w = w; t.h = h; t.fmt = fmt;
  D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
  d.Format = fmt; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device->CreateTexture2D(&d, nullptr, &t.tex)) || FAILED(device->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv)) ||
      FAILED(device->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv))) t = {};
  else { float z[4] = {0, 0, 0, 0}; context->ClearRenderTargetView(t.rtv.Get(), z); }
  return t;
}
static bool GetColorTargetNoRwb() { static const bool v = getenv("NX_NORESOLVEWB") != nullptr; return v; }
static DXGI_FORMAT GetColorTargetFormat(uint32_t color_info) {
  // k_16_16_16_16 (-32..32 fixed point): fp32 so its resolve to memory reproduces the exact 16-bit values (GPU texture
  // bakes write DXT blocks this way). Everything else: fp16.
  static const bool norwb = getenv("NX_NORESOLVEWB") != nullptr;  // (was a getenv per draw on these targets)
  if (((color_info >> 16) & 0xF) == 5 && !norwb) return DXGI_FORMAT_R32G32B32A32_FLOAT;
  return DXGI_FORMAT_R16G16B16A16_FLOAT;
}
// EDRAM proxy key: base plus host format. The scene colour target and the k_16_16_16_16 texture bakes share EDRAM base 0
// (fp16 vs fp32 proxies); keyed by base alone, every switch destroyed and recreated (and zeroed) a 1920x1088 target -
// 33 MB fp32 + 17 MB fp16 allocations twice per streaming frame, and the other format's contents lost.
static uint32_t EdramKey(uint32_t base, DXGI_FORMAT f) {
  static const bool old = getenv("NX_EDRAMKEYFMT") == nullptr;  // opt-in; keep the reported menu regression disabled by default
  return base | (!old && f == DXGI_FORMAT_R32G32B32A32_FLOAT ? 0x10000u : 0u) | (QS(TargetScale(f)) << 18);
}
DepthTexture& GetDepth(uint32_t key, uint32_t w, uint32_t h) {
  DepthTexture& t = depth_targets[key];
  if (t.tex && t.w == w && t.h == h) return t;
  t = {}; t.w = w; t.h = h;
  D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
  d.Format = DXGI_FORMAT_R24G8_TYPELESS; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
  D3D11_DEPTH_STENCIL_VIEW_DESC dv{}; dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
  if (FAILED(device->CreateTexture2D(&d, nullptr, &t.tex)) || FAILED(device->CreateDepthStencilView(t.tex.Get(), &dv, &t.dsv)) ||
      FAILED(device->CreateShaderResourceView(t.tex.Get(), &sv, &t.srv))) t = {};
  else context->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.f, 0);
  return t;
}
// Depth proxy at scale s (the 1x twin for draws into unscaled fp32 targets has its own key).
static DepthTexture& ScaledDepth(uint32_t key, float s) { return GetDepth(key | (QS(s) << 20), Sz(kRtW, s), Sz(kRtH, s)); }

// ---------------- shaders ----------------
struct ShaderJob;
struct ShaderEntry {
  std::vector<uint32_t> code;
  bool tried = false, ok = false;
  TranslatedShader t;
  ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11VertexShader> mex_vs; ComPtr<ID3D11GeometryShader> mex_gs;  // memexport stream-out variant (VS only)
  std::shared_ptr<ShaderJob> job;  // ahead-of-time translation/compile started when the game loaded it
};
std::map<uint64_t, ShaderEntry> shader_cache;
ComPtr<ID3D11GeometryShader> rect_gs;
bool shader_stage_is_pixel[2] = {false, true};

struct CompileJob { const std::string* src; const char* profile; const char* tag; const char* entry = "main"; ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr; HRESULT hr = E_FAIL; };
DWORD WINAPI CompileThread(void* p) {
  auto* j = (CompileJob*)p;
  j->hr = D3DCompile(j->src->data(), j->src->size(), j->tag, nullptr, nullptr, j->entry, j->profile, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &j->blob, &j->err);
  return 0;
}
// Compiled bytecode is cached on disk (next to the executable, shader_cache\), keyed by the exact HLSL text, profile and
// entry: FXC takes up to seconds per shader, and a scene change brings dozens of new ones, which stalled the GPU thread
// long enough for the game's D3D to report "GPU is hung". NX_NOSHADERCACHE=1 disables it.
static const std::filesystem::path& ShaderCacheDir() {
  static const std::filesystem::path d = [] {
    wchar_t b[MAX_PATH]; DWORD n = GetModuleFileNameW(nullptr, b, MAX_PATH);
    std::filesystem::path p = (n ? std::filesystem::path(b).parent_path() : std::filesystem::current_path()) / "shader_cache";
    std::error_code ec; std::filesystem::create_directories(p, ec); return p;
  }();
  return d;
}
static const std::filesystem::path& GuestShaderDir() {
  static const std::filesystem::path d = [] { auto p = ShaderCacheDir() / "guest"; std::error_code ec; std::filesystem::create_directories(p, ec); return p; }();
  return d;
}
static uint64_t ShaderCacheKey(const std::string& src, const char* profile, const char* entry) {
  uint64_t h = 0xCBF29CE484222325ull;
  auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; ++i) { h ^= ((const uint8_t*)p)[i]; h *= 0x100000001B3ull; } };
  const char salt[] = "nxsc1|O1|"; mix(salt, sizeof salt); mix(profile, strlen(profile) + 1); mix(entry, strlen(entry) + 1); mix(src.data(), src.size());
  return h;
}
bool Compile(const std::string& src, const char* target_profile, const char* tag, ComPtr<ID3DBlob>& blob, const char* entry = "main") {
  static const bool use_cache = getenv("NX_NOSHADERCACHE") == nullptr;
  std::filesystem::path cpath;
  if (use_cache) {
    char name[64]; snprintf(name, sizeof name, "%016llx_%zx.dxbc", (unsigned long long)ShaderCacheKey(src, target_profile, entry), src.size());
    cpath = ShaderCacheDir() / name;
    std::ifstream f(cpath, std::ios::binary | std::ios::ate);
    if (f) {
      std::streamoff sz = f.tellg();
      ComPtr<ID3DBlob> b;
      if (sz > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)sz, &b))) { f.seekg(0); if (f.read((char*)b->GetBufferPointer(), sz)) { blob = b; return true; } }
    }
  }
  // The guest thread stack is small; the HLSL compiler needs a big one.
  CompileJob job{&src, target_profile, tag, entry};
  ULONGLONG t0 = GetTickCount64();
  HANDLE th = CreateThread(nullptr, 16 << 20, CompileThread, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (!th) return false;
  ::WaitForSingleObject(th, INFINITE); ::CloseHandle(th);
  ULONGLONG ms = GetTickCount64() - t0;
  ComPtr<ID3DBlob> err; err.Attach(job.err); blob.Attach(job.blob); HRESULT hr = job.hr;
  if (FAILED(hr)) {
    Log("nx: HLSL compile failed for %s: %.400s", tag, err ? (const char*)err->GetBufferPointer() : "?");
    if (std::filesystem::exists(CaptureDirectory())) std::ofstream(CaptureDirectory() / (std::string(tag) + ".hlsl")) << src;
    return false;
  }
  if (ms >= 200) Log("nx: slow shader compile %s %s: %llu ms", tag, entry, (unsigned long long)ms);
  if (use_cache && blob) {
    std::filesystem::path tmp = cpath; tmp += "." + std::to_string(GetCurrentThreadId()) + ".tmp";
    { std::ofstream o(tmp, std::ios::binary); o.write((const char*)blob->GetBufferPointer(), (std::streamsize)blob->GetBufferSize()); }
    std::error_code ec; std::filesystem::rename(tmp, cpath, ec); if (ec) std::filesystem::remove(tmp, ec);
  }
  return true;
}
// Translation + FXC compile of one shader, without touching the device: run ahead of time on worker threads when the
// game loads the shader (GraphicsShader), so a scene that brings dozens of new shaders compiles them in parallel instead
// of one by one inside the draws (FXC takes up to ~12 s for the biggest ones; serial, that stalled the GPU for ~45 s).
struct ShaderPrep {
  bool translated = false;
  TranslatedShader t;
  ComPtr<ID3DBlob> blob, mex_blob;
  // D3D11 objects, created on the worker thread too: the driver compiles DXBC to GPU code inside Create*, which on the
  // GPU thread cost 50-250 ms on the first draw of each shader (hitches right after "shader stage=" lines).
  bool created = false, create_ok = false;
  ComPtr<ID3D11VertexShader> vs, mex_vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11GeometryShader> mex_gs;
};
// ID3D11Device is free-threaded (no SINGLETHREADED flag): safe from the prep workers.
static void CreateShaderObjects(uint64_t hash, bool pixel, ShaderPrep& p) {
  if (p.created || !p.translated || !p.blob || !device) return;
  uint64_t t0 = GetTickCount64();
  HRESULT hr = pixel ? device->CreatePixelShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.ps)
                     : device->CreateVertexShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.vs);
  p.create_ok = SUCCEEDED(hr);
  if (p.create_ok && !pixel && p.t.memexport && !getenv("NX_NOMEMEXPORT") && p.mex_blob) {
    // Memory export: stream the raw eA/eM registers out of a rasterizer-less pass (see RunMemexport).
    D3D11_SO_DECLARATION_ENTRY so[7] = {{0, "MEXA", 0, 0, 4, 0}, {0, "MEXD", 0, 0, 4, 0}, {0, "MEXD", 1, 0, 4, 0}, {0, "MEXD", 2, 0, 4, 0},
                                        {0, "MEXD", 3, 0, 4, 0}, {0, "MEXD", 4, 0, 4, 0}, {0, "MEXW", 0, 0, 1, 0}};
    UINT stride = 100;
    if (FAILED(device->CreateVertexShader(p.mex_blob->GetBufferPointer(), p.mex_blob->GetBufferSize(), nullptr, &p.mex_vs)) ||
        FAILED(device->CreateGeometryShaderWithStreamOutput(p.mex_blob->GetBufferPointer(), p.mex_blob->GetBufferSize(), so, 7, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &p.mex_gs))) {
      p.mex_vs.Reset(); p.mex_gs.Reset();
    }
  }
  p.created = true;
  uint64_t ms = GetTickCount64() - t0;
  if (ms >= 30) Log("nx: slow shader create %s_%016llx: %llu ms", pixel ? "ps" : "vs", (unsigned long long)hash, (unsigned long long)ms);
}
static void PrepareShader(uint64_t hash, bool pixel, const std::vector<uint32_t>& code, ShaderPrep& out) {
  char tag[64]; snprintf(tag, sizeof tag, "%s_%016llx", pixel ? "ps" : "vs", (unsigned long long)hash);
  if (!TranslateXenosShader(pixel, code.data(), (uint32_t)code.size(), out.t)) { Log("nx: shader %s translate failed: %s", tag, out.t.error.c_str()); return; }
  out.translated = true;
  if (pixel && out.t.memexport) Log("nx: PS memexport shader %s (not executed: pixel-shader memexport unsupported)", tag);
  if (getenv("NX_DUMPHLSL") && std::filesystem::exists(CaptureDirectory())) std::ofstream(CaptureDirectory() / (std::string(tag) + ".hlsl")) << out.t.hlsl;
  if (pixel) if (const char* pr = getenv("NX_PSPROBE")) {  // "HASH8:N:expr|N:expr..." (offline replay): value of expr on entry to
    char h[16]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(hash >> 32));  // state-machine block pc==N, one vertical band each
    if (strncmp(pr, h, 8) == 0 && pr[8] == ':') {
      std::vector<std::pair<int, std::string>> ex; std::string cur;
      for (const char* q = pr + 9;; ++q) { if (!*q || *q == '|') { size_t c = cur.find(':'); if (c != std::string::npos) ex.push_back({atoi(cur.c_str()), cur.substr(c + 1)}); cur.clear(); if (!*q) break; } else cur += *q; }
      std::string& t = out.t.hlsl; std::string decl;
      for (size_t i = 0; i < ex.size(); ++i) {
        decl += "static float4 xe_probe" + std::to_string(i) + " = float4(1,0,1,1);\n";
        std::string at = "if (pc == " + std::to_string(ex[i].first) + ") { int npc = " + std::to_string(ex[i].first + 1) + ";";
        size_t k = t.find(at); if (k != std::string::npos) t.insert(k + at.size(), " xe_probe" + std::to_string(i) + " = " + ex[i].second + ";");
        else if (ex[i].first < 0) { size_t e = t.find("o.c0 = oc[0];"); if (e != std::string::npos) t.insert(e, "xe_probe" + std::to_string(i) + " = " + ex[i].second + "; "); }
      }
      size_t m = t.find("void xe_main()"); if (m != std::string::npos) t.insert(m, decl);
      std::string rep = "{ uint band = min((uint)(pin.pos.x * " + std::to_string(ex.size()) + ".0 / 1280.0), " + std::to_string(ex.size() - 1) + "u); o.c0 = oc[0];\n";
      for (size_t i = 0; i < ex.size(); ++i) rep += "if (band == " + std::to_string(i) + "u) o.c0 = xe_probe" + std::to_string(i) + ";\n";
      size_t k = t.find("o.c0 = oc[0]; o.c1"); if (k != std::string::npos) t.replace(k, 13, rep + "}");
    }
  }
  if (pixel) for (const char* envn : {"NX_PSDBG", "NX_PSDBG2"}) if (const char* dbg = getenv(envn)) {  // "HASH8:mode" debug: replace the final colour by an intermediate register
    char h[16]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(hash >> 32));
    if (strncmp(dbg, h, 8) == 0) {
      const char* exprs[] = {"oc[0]", "float4(r[4].xyz,1)", "float4(r[1].zyx,1)", "float4(r[2].xyz,1)", "float4(r[0].xy,0,1)", "float4(r[1].w,r[4].w,0,1)", "float4(r[0].xyz,1)", "float4(oc[0].xyz,1)", "float4(oc[0].w,0,0,1)", "float4(r[1].zyxw)", "float4(pin.i0.xy,0,1)"};
      std::string& t = out.t.hlsl; size_t k = t.find("o.c0 = oc[0];");
      if (dbg[9] == 'e') {  // "HASH8:e:expr1|expr2|..." -> screen split in vertical bands, one HLSL float4 expression each
        std::vector<std::string> ex; std::string cur; for (const char* q = dbg + 11; *q; ++q) { if (*q == '|') { ex.push_back(cur); cur.clear(); } else cur += *q; } ex.push_back(cur);
        std::string rep = "{ uint band = min((uint)(pin.pos.x * " + std::to_string(ex.size()) + ".0 / 1280.0), " + std::to_string(ex.size() - 1) + "u); o.c0 = oc[0];\n";
        for (size_t i = 0; i < ex.size(); ++i) rep += "if (band == " + std::to_string(i) + "u) o.c0 = " + ex[i] + ";\n";
        rep += "}";
        if (k != std::string::npos) t.replace(k, 13, rep);
      } else {
        int m = atoi(dbg + 9); if (m < 0 || m > 10) m = 0;
        if (k != std::string::npos) t.replace(k, 13, std::string("o.c0 = ") + exprs[m] + ";");
      }
    }
  }
  // NX_PSINJ="HASH8|needle|code" (debug, f9_replay): insert `code` before the first `needle` in the translated HLSL;
  // globals xs[0..7] (float4) are declared for capturing intermediate values, read back via NX_PSDBG "HASH8:e:xs[0]".
  if (pixel) if (const char* inj = getenv("NX_PSINJ")) {
    char h[16]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(hash >> 32));
    if (strncmp(inj, h, 8) == 0) {
      std::string all = inj + 9, & t = out.t.hlsl; size_t pos = 0;
      size_t m = t.find("void xe_main()"); if (m != std::string::npos) t.insert(m, "static float4 xs[8];\n");
      while (pos < all.size()) {
        size_t e = all.find("@@", pos); std::string item = all.substr(pos, e == std::string::npos ? std::string::npos : e - pos); pos = e == std::string::npos ? all.size() : e + 2;
        size_t bar = item.find('|'); if (bar == std::string::npos) continue;
        std::string needle = item.substr(0, bar), code = item.substr(bar + 1);
        size_t k = t.find(needle); if (k != std::string::npos) t.insert(k, code + "\n"); else Log("nx: PSINJ needle not found: %s", needle.c_str());
      }
    }
  }
  if (getenv("NX_PSPROBE") || getenv("NX_PSDBG") || getenv("NX_PSDBG2") || getenv("NX_PSINJ")) out.t.fc_count = 256;  // debug expressions may read any constant
  if (!Compile(out.t.hlsl, pixel ? "ps_5_0" : "vs_5_0", tag, out.blob)) { out.blob.Reset(); return; }
  if (!pixel && out.t.memexport && !getenv("NX_NOMEMEXPORT")) {
    std::string mtag = std::string(tag) + "_mex";
    if (!Compile(out.t.hlsl, "vs_5_0", mtag.c_str(), out.mex_blob, "mexmain")) out.mex_blob.Reset();
  }
}

std::atomic<int> shaders_in_flight{0};
// Per-5-second performance counters, logged from GraphicsPresent ("nx: PERF").
struct PerfCounters { uint64_t draws = 0, mex = 0, mex_cpu = 0, mex_cpu_us = 0, mex_block = 0, mex_block_us = 0, tex_up = 0, tex_up_us = 0, shader_wait_us = 0, present_us = 0, frames = 0; std::atomic<uint64_t> cp_idle_us{0}, cp_waitreg_us{0}; } perf;
void PerfAddCpImpl(uint64_t idle_us, uint64_t waitreg_us) { perf.cp_idle_us += idle_us; perf.cp_waitreg_us += waitreg_us; }
// Section timers for DrawGeometry (QPC ticks), read by tools/prefetch_test --drawperf.
uint64_t draw_prof[16]; uint64_t draw_prof_t = 0;  // PERF2 sections (9-12: parts of setup and ps)
static const bool g_prof = getenv("NX_PERFPROF") != nullptr;  // PERF2/3 section timers (NX_PERFPROF=1; TSC: QPC cost ~12% of the CP)
inline void DrawProf(int k) { if (!g_prof) return; uint64_t t = Tsc(); if (k > 0) draw_prof[k] += t - draw_prof_t; draw_prof_t = t; }
inline uint64_t PerfNowUs() { return TscToUs(Tsc()); }  // in-game background compiles not finished yet (shown bottom-left)
struct ShaderJob {
  uint64_t hash = 0; bool pixel = false; std::vector<uint32_t> code;
  std::atomic<int> state{0};  // 0 queued, 1 running, 2 done
  bool counted = false;       // part of shaders_in_flight
  std::mutex mu; std::condition_variable cv;
  ShaderPrep prep;
  void Run() {
    PrepareShader(hash, pixel, code, prep);
    CreateShaderObjects(hash, pixel, prep);
    { std::lock_guard lk(mu); state = 2; }
    if (counted) --shaders_in_flight;
    cv.notify_all();
  }
};
// "Compiling shaders" notice, bottom-left. Text rendered once per count with GDI into a texture (RGBA, copied into the
// backbuffer before Present), and drawn straight onto the window while the GPU thread is blocked waiting for a compile.
void ShaderNoticeText(wchar_t* t, size_t n, int count) { swprintf(t, n, L"Compilando shaders... (%d)", count); }
void ShaderNoticeGdi(int count) {
  HWND hwnd = (HWND)WindowHandle(); if (!hwnd) return;
  static HFONT font = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  if (HDC dc = GetDC(hwnd)) {
    RECT rc; GetClientRect(hwnd, &rc);
    RECT box{16, rc.bottom - 16 - 30, 16 + 260, rc.bottom - 16};
    HBRUSH br = CreateSolidBrush(RGB(20, 20, 24)); FillRect(dc, &box, br); DeleteObject(br);
    wchar_t text[64]; ShaderNoticeText(text, 64, count);
    HGDIOBJ old = SelectObject(dc, font); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(230, 180, 60));
    RECT tr = box; tr.left += 10; DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, old); ReleaseDC(hwnd, dc);
  }
}
void ShaderNoticeOverlay() {  // GPU thread, before Present
  static ComPtr<ID3D11Texture2D> tex; static int tex_count = -1; const UINT W = 260, H = 30;
  int count = shaders_in_flight.load();
  if (count <= 0 || !backbuffer) return;
  if (count != tex_count || !tex) {
    tex_count = count; tex.Reset();
    HDC mem = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -(LONG)H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr; HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) {
      static HFONT font = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
      HGDIOBJ ob = SelectObject(mem, bmp), of = SelectObject(mem, font);
      RECT box{0, 0, (LONG)W, (LONG)H}; HBRUSH br = CreateSolidBrush(RGB(20, 20, 24)); FillRect(mem, &box, br); DeleteObject(br);
      SetBkMode(mem, TRANSPARENT); SetTextColor(mem, RGB(230, 180, 60));
      wchar_t text[64]; ShaderNoticeText(text, 64, count); RECT tr = box; tr.left += 10;
      DrawTextW(mem, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE); GdiFlush();
      std::vector<uint32_t> px(W * H); const uint32_t* src = (const uint32_t*)bits;
      for (UINT i = 0; i < W * H; ++i) { uint32_t c = src[i]; px[i] = 0xFF000000u | ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF); }  // BGRX -> RGBA
      D3D11_TEXTURE2D_DESC d{}; d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA sd{px.data(), W * 4, 0}; device->CreateTexture2D(&d, &sd, &tex);
      SelectObject(mem, of); SelectObject(mem, ob); DeleteObject(bmp);
    }
    DeleteDC(mem);
  }
  if (!tex) return;
  D3D11_TEXTURE2D_DESC bd; backbuffer->GetDesc(&bd);
  if (bd.Format != DXGI_FORMAT_R8G8B8A8_UNORM || bd.Width < W + 16 || bd.Height < H + 16) return;
  D3D11_BOX b{0, 0, 0, W, H, 1}; context->CopySubresourceRegion(backbuffer.Get(), 0, 16, bd.Height - 16 - H, 0, tex.Get(), 0, &b);
}
namespace {
std::mutex prep_mu; std::condition_variable prep_cv; std::deque<std::shared_ptr<ShaderJob>> prep_queue; bool prep_started = false;
void PrepWorker() {
  for (;;) {
    std::shared_ptr<ShaderJob> j;
    { std::unique_lock lk(prep_mu); prep_cv.wait(lk, [] { return !prep_queue.empty(); }); j = prep_queue.front(); prep_queue.pop_front(); }
    int expect = 0;
    if (j->state.compare_exchange_strong(expect, 1)) j->Run();  // else the GPU thread took it first
  }
}
bool PrefetchEnabled() {
  static const bool on = !getenv("NX_NOSHADERPREFETCH") && !getenv("NX_PSDBG") && !getenv("NX_PSDBG2");
  return on;
}
std::shared_ptr<ShaderJob> QueueShaderPrep(uint64_t hash, bool pixel, const std::vector<uint32_t>& code) {
  auto j = std::make_shared<ShaderJob>(); j->hash = hash; j->pixel = pixel; j->code = code;
  j->counted = true; ++shaders_in_flight;
  std::lock_guard lk(prep_mu);
  if (!prep_started) {
    prep_started = true;
    unsigned n = std::max(2u, std::thread::hardware_concurrency() / 2);
    for (unsigned i = 0; i < n; ++i) std::thread(PrepWorker).detach();
  }
  prep_queue.push_back(j); prep_cv.notify_one();
  return j;
}
}  // namespace

ShaderEntry* GetShader(uint64_t hash, bool pixel) {
  // Resolved entries memoized (std::map lookup x2-3 per draw; map nodes are never erased, so pointers stay valid).
  static struct { uint64_t h; ShaderEntry* e; } memo[2][64] = {};
  auto& mm = memo[pixel ? 1 : 0][(hash ^ (hash >> 29) ^ (hash >> 47)) & 63];
  if (mm.e && mm.h == hash) return mm.e->ok ? mm.e : nullptr;
  auto it = shader_cache.find(hash);
  if (it == shader_cache.end()) return nullptr;
  ShaderEntry& s = it->second;
  if (s.tried) { mm = {hash, &s}; return s.ok ? &s : nullptr; }
  s.tried = true;
  char tag[64]; snprintf(tag, sizeof tag, "%s_%016llx", pixel ? "ps" : "vs", (unsigned long long)hash);
  ShaderPrep local; ShaderPrep* prep = &local;
  std::shared_ptr<ShaderJob> job = std::move(s.job);
  if (job && job->pixel == pixel) {
    int expect = 0;
    // Still queued: start it now on its own thread rather than wait behind others (not inline, so the notice below shows).
    if (job->state.compare_exchange_strong(expect, 1)) std::thread([job] { job->Run(); }).detach();
    {  // blocked on a compile: no frame can be presented meanwhile, so the notice goes straight onto the window
      CpWhere cw("shader compile wait"); uint64_t w0 = PerfNowUs(); std::unique_lock lk(job->mu); int waits = 0;
      while (!job->cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return job->state == 2; }))
        if (++waits >= 2) { lk.unlock(); ShaderNoticeGdi(std::max(1, shaders_in_flight.load())); lk.lock(); }
      perf.shader_wait_us += PerfNowUs() - w0;
    }
    prep = &job->prep;
  } else {
    CpWhere cw("shader compile (inline)");
    PrepareShader(hash, pixel, s.code, local);
  }
  s.t = prep->t;
  ComPtr<ID3DBlob> blob = prep->blob;
  if (!prep->translated || !blob) return nullptr;
  CreateShaderObjects(hash, pixel, *prep);  // no-op when the worker already did it
  s.ok = prep->create_ok; s.vs = prep->vs; s.ps = prep->ps; s.mex_vs = prep->mex_vs; s.mex_gs = prep->mex_gs;
  if (s.ok && !pixel && s.t.memexport && !getenv("NX_NOMEMEXPORT"))
    Log("nx: memexport VS %s: stream-out variant %s", tag, s.mex_gs ? "ready" : "FAILED");
  return s.ok ? &s : nullptr;
}
bool EnsureRectGS() {
  if (rect_gs) return true;
  std::string src = "struct V { float4 pos : SV_Position;\n";
  for (int i = 0; i < 18; ++i) { char b[64]; snprintf(b, sizeof b, "  float4 i%d : TEXCOORD%d;\n", i, i); src += b; }
  src += "};\n[maxvertexcount(4)] void main(triangle V v[3], inout TriangleStream<V> s) {\n  V a = v[0], b = v[1], c = v[2], d;\n  d.pos = a.pos - b.pos + c.pos;\n";
  for (int i = 0; i < 18; ++i) { char b[96]; snprintf(b, sizeof b, "  d.i%d = a.i%d - b.i%d + c.i%d;\n", i, i, i, i); src += b; }
  src += "  s.Append(b); s.Append(a); s.Append(c); s.Append(d);\n}\n";
  ComPtr<ID3DBlob> blob;
  if (!Compile(src, "gs_5_0", "rect_gs", blob)) return false;
  return SUCCEEDED(device->CreateGeometryShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &rect_gs));
}

// ---------------- pipeline state ----------------
ComPtr<ID3D11Buffer> cb_vs, cb_ps, cb_misc;
// Shadow of the SRVs / samplers / render targets DrawGeometry bound last: only changed slots are re-set (two 32-slot
// SRV arrays + two 16-slot sampler arrays per draw were a large part of the per-draw cost). Any other code that binds
// these, binds a UAV or changes render targets calls BindShadowInvalidate(). NX_NOBINDSHADOW=1 = always set everything.
struct BindShadow { ID3D11ShaderResourceView* vs[32]; ID3D11ShaderResourceView* ps[32]; ID3D11SamplerState* vss[16]; ID3D11SamplerState* pss[16];
                    ID3D11RenderTargetView* rtv; ID3D11DepthStencilView* dsv; ID3D11RenderTargetView* mv; bool valid = false, rt_valid = false; } bsh;
// Same for the pipeline state DrawGeometry sets on every draw (blend/depth/raster, viewport, IA, shaders, constant
// buffers): most consecutive draws repeat it. Invalidated together with the SRV shadow (every other path that sets
// graphics state calls BindShadowInvalidate). Bound objects are referenced by the context, so a pointer cannot be
// reused by a new object while it is still the shadowed one.
struct PipeShadow { bool valid = false; ID3D11BlendState* bs; float bf[4]; ID3D11DepthStencilState* ds; UINT sref; ID3D11RasterizerState* rs;
                    D3D11_VIEWPORT vp; D3D11_PRIMITIVE_TOPOLOGY topo; ID3D11Buffer* ib; ID3D11VertexShader* vs; ID3D11GeometryShader* gs;
                    ID3D11PixelShader* ps; ID3D11Buffer* vcb[6]; ID3D11Buffer* pcb[3]; } psh;
inline void BindShadowInvalidate() { bsh.valid = false; bsh.rt_valid = false; psh.valid = false; }
// 64-byte texture swizzle constant buffers (cb_tex_vs / cb_tex): rewritten only when the contents change.
// Texture cbuffer (XeTex, 128 bytes): 16 swizzle words, then 16 per-slot resolution scales (float bits).
static void WriteCb64(ID3D11Buffer* cb, const uint32_t* v, uint32_t (&last)[32], bool& have) {
  if (have && !memcmp(last, v, 128)) return;
  D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  memcpy(m.pData, v, 128); context->Unmap(cb, 0); memcpy(last, v, 128); have = true;
}
static void TexScalesOne(uint32_t* v) { const float one = 1.f; uint32_t u; memcpy(&u, &one, 4); for (int i = 16; i < 32; ++i) v[i] = u; }
uint32_t g_last_tsw_vs[32], g_last_tsw_ps[32]; bool g_have_tsw_vs = false, g_have_tsw_ps = false;
template <class T, size_t N, class F> void ShadowSet(T* (&sh)[N], T* const* a, F&& set) {
  static const bool off = getenv("NX_NOBINDSHADOW") != nullptr;
  if (!bsh.valid || off) { set(0, (UINT)N, a); memcpy(sh, a, sizeof sh); return; }
  size_t f = 0; while (f < N && sh[f] == a[f]) ++f;
  if (f == N) return;
  size_t l = N - 1; while (sh[l] == a[l]) --l;
  set((UINT)f, (UINT)(l - f + 1), a + f); memcpy(sh + f, a + f, (l - f + 1) * sizeof(T*));
}
ComPtr<ID3D11SamplerState> sampler_linear;
ComPtr<ID3D11ShaderResourceView> white_srv;
std::map<uint64_t, ComPtr<ID3D11BlendState>> blend_cache;
std::map<uint64_t, ComPtr<ID3D11DepthStencilState>> depth_cache;
std::map<uint64_t, ComPtr<ID3D11RasterizerState>> raster_cache;
ComPtr<ID3D11Buffer> index_buffer; uint32_t index_buffer_size = 0;

constexpr uint32_t kConstBytes = 256 * 16 + 2 * 16 + 8 * 16;
void EnsureCommon() {
  if (cb_vs) return;
  auto mk = [&](UINT size, ComPtr<ID3D11Buffer>& b) {
    D3D11_BUFFER_DESC d{}; d.ByteWidth = size; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device->CreateBuffer(&d, nullptr, &b);
  };
  mk(kConstBytes, cb_vs); mk(kConstBytes, cb_ps); mk(64, cb_misc);
  D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
  sd.MaxLOD = D3D11_FLOAT32_MAX; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
  device->CreateSamplerState(&sd, &sampler_linear);
  uint32_t px = 0xFFFFFFFF;
  D3D11_TEXTURE2D_DESC td{}; td.Width = td.Height = 1; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sr{&px, 4, 4}; ComPtr<ID3D11Texture2D> t;
  if (SUCCEEDED(device->CreateTexture2D(&td, &sr, &t))) device->CreateShaderResourceView(t.Get(), nullptr, &white_srv);
}

D3D11_BLEND MapBlend(uint32_t f, bool alpha) {
  switch (f) {
    case 0: return D3D11_BLEND_ZERO; case 1: return D3D11_BLEND_ONE;
    case 4: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR; case 5: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 6: return D3D11_BLEND_SRC_ALPHA; case 7: return D3D11_BLEND_INV_SRC_ALPHA;
    case 8: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR; case 9: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case 10: return D3D11_BLEND_DEST_ALPHA; case 11: return D3D11_BLEND_INV_DEST_ALPHA;
    case 12: return alpha ? D3D11_BLEND_BLEND_FACTOR : D3D11_BLEND_BLEND_FACTOR; case 13: return D3D11_BLEND_INV_BLEND_FACTOR;
    case 14: return D3D11_BLEND_BLEND_FACTOR; case 15: return D3D11_BLEND_INV_BLEND_FACTOR;
    case 16: return alpha ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ONE;
  }
}
D3D11_BLEND_OP MapBlendOp(uint32_t o) {
  switch (o) { case 1: return D3D11_BLEND_OP_SUBTRACT; case 2: return D3D11_BLEND_OP_MIN; case 3: return D3D11_BLEND_OP_MAX; case 4: return D3D11_BLEND_OP_REV_SUBTRACT; default: return D3D11_BLEND_OP_ADD; }
}
D3D11_COMPARISON_FUNC MapCmp(uint32_t f) {
  static const D3D11_COMPARISON_FUNC m[8] = {D3D11_COMPARISON_NEVER, D3D11_COMPARISON_LESS, D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_LESS_EQUAL,
      D3D11_COMPARISON_GREATER, D3D11_COMPARISON_NOT_EQUAL, D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_ALWAYS};
  return m[f & 7];
}
D3D11_STENCIL_OP MapStencil(uint32_t o) {
  static const D3D11_STENCIL_OP m[8] = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INCR_SAT,
      D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_INVERT, D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR};
  return m[o & 7];
}

// Constant write generations (GraphicsRegister): float constants 0..255 / 256..511, bool+loop constants. A stage's
// constant buffer is re-uploaded only when its base or a range it reads changed (was a 4 KB Map per stage per draw).
uint64_t const_gen[3] = {1, 1, 1};
float g_last_misc[16]; bool g_have_misc = false;  // cb_misc contents (DrawGeometry skips unchanged uploads)
// n = float constants the bound shader reads (TranslatedShader::fc_count: fc[0..n), 256 with relative addressing). Only
// those are copied; the rest of the discarded buffer is never read. NX_CONSTALWAYS=1: every draw, all 256.
void UploadConstants(ID3D11Buffer* cb, uint32_t const_reg, uint32_t n) {
  uint32_t base = Reg(const_reg) & 0x1FF;
  struct Last { ID3D11Buffer* cb; uint32_t base, n; uint64_t g0, g1, g2; };
  static Last last[2] = {}; static const bool always = getenv("NX_CONSTALWAYS") != nullptr;
  n = always ? 256u : std::min(n, 256u);
  Last& l = last[cb == last[0].cb || !last[0].cb ? 0 : 1];
  bool lo = n && base < 256, hi = n && base + n - 1 >= 256;
  if (!always && l.cb == cb && l.base == base && l.n >= n && (!lo || l.g0 == const_gen[0]) && (!hi || l.g1 == const_gen[1]) && l.g2 == const_gen[2]) return;
  l = {cb, base, n, const_gen[0], const_gen[1], const_gen[2]};
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  uint32_t* d = (uint32_t*)m.pData;
  if (base + n <= 512) memcpy(d, &registers[0x4000 + base * 4], n * 16);  // same bytes as the loop below, one copy
  else for (uint32_t i = 0; i < n; ++i) {
    uint32_t src = base + i;
    for (uint32_t c = 0; c < 4; ++c) d[i * 4 + c] = src < 512 ? registers[0x4000 + src * 4 + c] : 0;
  }
  d += 256 * 4;
  for (uint32_t i = 0; i < 8; ++i) d[i] = registers[0x4900 + i];
  d += 8;
  for (uint32_t i = 0; i < 32; ++i) d[i] = registers[0x4908 + i];
  context->Unmap(cb, 0);
}

uint32_t Swap32(uint32_t v, uint32_t endian) {
  switch (endian & 3) {
    case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
    case 2: return __builtin_bswap32(v);
    case 3: return (v << 16) | (v >> 16);
    default: return v;
  }
}
const uint8_t* Phys(uint32_t a) { return GetMemory().phys_base() + (a & 0x1FFFFFFF); }

static int mex_site = 0; static uint64_t mex_site_n[8], mex_site_us[8]; static std::unordered_map<uint64_t, uint32_t> mex_vs_n;  // PERF4
static void ResolveWbGuard(uint32_t addr, uint32_t size);  // deferred resolve write-backs into [addr, addr+size): finish them
static bool rwb_skip_bake = false;  // texture lookups: pending bake write-backs are already in the host copies (gpu_seq)
static void MexGuard(uint32_t addr, uint32_t size);  // memexport: make pending GPU writes to [addr, addr+size) visible
// Vertex fetch buffers are cached per (address, size, endian): creating a buffer + SRV for every fetch of every draw cost
// ~25 us each (~80 us per draw, ~200 ms per frame at 2500 draws). The whole range is hashed on every use, so the data
// can never be stale; a change (CPU or memexport) re-uploads into the same buffer. Unused entries are dropped.
// Vertex fetch buffers: one D3D buffer per (address, size, endian), validated and uploaded in 16 KB blocks, and only the
// blocks a draw reads (vertex index range x fetch stride, see TranslatedShader::vfetch_use): the game's dynamic vertex
// rings (512 KB, fetched from a different start offset by every draw, up to the ring end) re-uploaded ~30 MB/frame whole.
constexpr uint32_t kVbBlockDw = 4096;
struct RawBuf { ComPtr<ID3D11Buffer> buf; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11UnorderedAccessView> uav; uint32_t used = 0; uint64_t patch_seq = 0;  // memexport passes <= patch_seq already patched in
                std::vector<uint64_t> bh, bs; std::vector<uint32_t> bchk; std::vector<uint8_t> bup, bst; };  // bst: consecutive clean full checks
std::unordered_map<uint64_t, RawBuf> raw_cache;
// Buffers of dropped entries, by power-of-two capacity (dwords): the dynamic vertex rings give new (address, size) keys
// every frame and CreateBuffer cost ~25 us each (PERF3 look= 3.5-6.8 ms/f in the cave). An entry takes a pooled buffer
// of its class and gets its own SRV with its exact size (out-of-range loads still return 0). NX_NORAWPOOL=1 = old path.
static std::vector<ComPtr<ID3D11Buffer>> raw_free[32]; static uint64_t raw_free_bytes = 0;
static uint32_t RawClass(uint32_t dw) { uint32_t c = 10; while (c < 31 && (1u << c) < dw) ++c; return c; }  // >= 4 KB
static void RawRelease(RawBuf& e) {
  if (!e.buf) return;
  D3D11_BUFFER_DESC d; e.buf->GetDesc(&d); uint32_t dw = d.ByteWidth / 4, c = RawClass(dw);
  if ((1u << c) == dw && raw_free_bytes + d.ByteWidth <= (256ull << 20)) { raw_free[c].push_back(std::move(e.buf)); raw_free_bytes += d.ByteWidth; }
}
static int MexOverlap(uint32_t addr, uint32_t size);  // 0 no pending memexport writes there, 1 all GPU-patchable, 2 must wait
static void MexPatchGpu(RawBuf* e, uint32_t addr, uint32_t size_dwords, uint32_t endian, uint32_t lo, uint32_t hi);
struct { uint64_t calls = 0, uniq = 0, bytes = 0, uniq_bytes = 0, hash_t = 0, up = 0, up_bytes = 0, up_t = 0, all_t = 0, guard_t = 0, patch_t = 0, look_t = 0,
         pt_hit = 0, pt_new = 0, pt_idx_hit = 0, pt_idx_new = 0, pt_tex_hit = 0, pt_tex_new = 0,
         tex_full_n = 0, tex_full_t = 0, tex_miss = 0; } vb_stats;  // pt_*: page tracker (PERF7)
// GPU progress markers: event queries polled with DONOTFLUSH (a DO_NOT_WAIT Map of a busy staging resource submits
// the command buffer - a kernel call - every time it is tried).
std::vector<ComPtr<ID3D11Query>> gpu_event_pool;
static ComPtr<ID3D11Query> GpuEventMark() {
  ComPtr<ID3D11Query> q;
  if (!gpu_event_pool.empty()) { q = std::move(gpu_event_pool.back()); gpu_event_pool.pop_back(); }
  else { D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0}; if (FAILED(device->CreateQuery(&d, &q))) return nullptr; }
  context->End(q.Get());
  return q;
}
static bool GpuEventDone(ID3D11Query* q) { BOOL v = FALSE; return !q || context->GetData(q, &v, sizeof v, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK; }
static void GpuEventPut(ComPtr<ID3D11Query>& q) { if (q) gpu_event_pool.push_back(std::move(q)); }
static uint64_t gpu_lat_us = 0, gpu_lat_n = 0;  // PERF6
inline uint64_t Qpc() { if (!g_prof) return 0; return Tsc(); }  // TSC ticks (TscPerSec)
std::vector<uint32_t> raw_scratch;
extern uint32_t g_frame;
// Page tracker protects per frame (shm runs, index entries, textures): after a load every stable range would otherwise be
// protected in one frame (each protect = a VirtualProtect per aliased view, with a TLB flush). Over budget: next frame.
static bool PtBudget() { static uint32_t fr = ~0u, n = 0; if (fr != g_frame) { fr = g_frame; n = 0; } return n < 48 && ++n; }
// Change detection hash: CRC32C over 4 interleaved streams (hardware crc32, ~25 GB/s) -> 64 bits. Was a 4-lane FNV
// (~4.5 GB/s), ~20 ms/frame on 90 MB of vertex data in heavy scenes.
__attribute__((target("sse4.2"))) static uint64_t HashBytes(const uint8_t* p, size_t n) {
  uint64_t c0 = 0x12345678, c1 = 0x9ABCDEF0, c2 = 0x0F1E2D3C, c3 = 0x4B5A6978;
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    uint64_t w0, w1, w2, w3; memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
    c0 = _mm_crc32_u64(c0, w0); c1 = _mm_crc32_u64(c1, w1); c2 = _mm_crc32_u64(c2, w2); c3 = _mm_crc32_u64(c3, w3);
  }
  for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); c0 = _mm_crc32_u64(c0, w); }
  for (; i < n; ++i) c1 = _mm_crc32_u8((uint32_t)c1, p[i]);
  return ((c0 ^ (c2 << 7)) << 32) ^ (c1 ^ (c3 << 13)) ^ ((uint64_t)n * 0x9E3779B97F4A7C15ull);
}
static uint64_t HashGuestDwords(const uint32_t* p, uint32_t n) { return HashBytes((const uint8_t*)p, (size_t)n * 4); }
// Cheap re-check for a range already fully hashed this frame: 64 spread dwords + the first/last 8.
static uint64_t SampleBytes(const uint8_t* p, size_t n) {
  uint64_t h = 0xCBF29CE484222325ull; size_t nd = n / 4; const uint32_t* d = (const uint32_t*)p;
  auto mix = [&](uint32_t v) { h = (h ^ v) * 0x100000001B3ull; };
  if (nd <= 80) { for (size_t i = 0; i < nd; ++i) mix(d[i]); }
  else { for (size_t i = 0; i < 8; ++i) { mix(d[i]); mix(d[nd - 1 - i]); } size_t st = (nd - 16) / 64; for (size_t k = 0; k < 64; ++k) mix(d[8 + st * k + (k * ((nd - 16) & 63)) / 64]); }
  for (size_t i = nd * 4; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}
// ---------------- shared memory (Xenia SharedMemory) ----------------
// One 512 MB raw buffer mirrors guest physical memory as stored (big-endian); every vertex fetch views it through the
// same SRV and the VS gets the fetch base and endian in XeVf (b3). Pages (4 KB) are validated by hash when a draw reads
// them and uploaded in place, so a range is never uploaded twice for two (address, size) keys and no buffer is created
// per range (the dynamic vertex rings made a new key, i.e. CreateBuffer + full upload, for most draws). Pending GPU
// memexport results are patched into it in submission order (ShmPatch). NX_NOSHAREDMEM=1 = per-range buffers.
constexpr uint32_t kShmPage = 4096, kShmPages = 0x20000000u / kShmPage;
ComPtr<ID3D11Buffer> shm_buf; ComPtr<ID3D11ShaderResourceView> shm_srv; ComPtr<ID3D11UnorderedAccessView> shm_uav;
static std::vector<uint64_t> shm_ph, shm_ps; static std::vector<uint32_t> shm_pchk; static std::vector<uint8_t> shm_pup, shm_pst;
static std::vector<uint32_t> shm_pep; static std::vector<uint8_t> shm_pflt;  // page tracker epoch of the host copy (0 = none), write faults seen
static int shm_state = 0;  // 0 not tried, 1 on, -1 off
static bool ShmOn() {
  if (shm_state) return shm_state > 0;
  shm_state = -1;
  if (getenv("NX_NOSHAREDMEM") || getenv("NX_NOVBCACHE")) { Log("nx: shared memory off: per-range vertex buffers"); return false; }
  D3D11_BUFFER_DESC d{}; d.ByteWidth = 0x20000000u; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS; d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  HRESULT hr = device->CreateBuffer(&d, nullptr, &shm_buf);
  if (SUCCEEDED(hr)) {
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    v.BufferEx.FirstElement = 0; v.BufferEx.NumElements = 1u << 27; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    hr = device->CreateShaderResourceView(shm_buf.Get(), &v, &shm_srv);
  }
  if (SUCCEEDED(hr)) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_R32_TYPELESS; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.FirstElement = 0; u.Buffer.NumElements = 1u << 27; u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    hr = device->CreateUnorderedAccessView(shm_buf.Get(), &u, &shm_uav);
  }
  if (FAILED(hr)) { shm_uav.Reset(); shm_srv.Reset(); shm_buf.Reset(); Log("nx: shared memory buffer failed (hr=%08X): per-range vertex buffers", (unsigned)hr); return false; }
  shm_ph.assign(kShmPages, 0); shm_ps.assign(kShmPages, 0); shm_pchk.assign(kShmPages, ~0u); shm_pup.assign(kShmPages, 0); shm_pst.assign(kShmPages, 0);
  shm_pep.assign(kShmPages, 0); shm_pflt.assign(kShmPages, 0);
  shm_state = 1; Log("nx: shared memory buffer on (512 MB, 4 KB pages validated by hash)");
  return true;
}
// XeVf (VS b3): uint4 xe_vfb[8] = fetch base bytes per vfetch slot, uint4 xe_vfe[8] = endian. Zeros = per-range buffers.
static ComPtr<ID3D11Buffer> cb_vf; static uint32_t cb_vf_last[64]; static bool cb_vf_set = false;
static ID3D11Buffer* VfConsts(const uint32_t* v) {
  if (!cb_vf) { D3D11_BUFFER_DESC d{}; d.ByteWidth = 256; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; if (FAILED(device->CreateBuffer(&d, nullptr, &cb_vf))) return nullptr; }
  if (!cb_vf_set || memcmp(v, cb_vf_last, 256)) {
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb_vf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return cb_vf.Get();
    memcpy(m.pData, v, 256); context->Unmap(cb_vf.Get(), 0); memcpy(cb_vf_last, v, 256); cb_vf_set = true;
  }
  return cb_vf.Get();
}
static void ShmValidate(uint32_t lo, uint32_t hi);  // after the memexport code (uses mex_pending)
static void ShmPatch(uint32_t lo, uint32_t hi);
// A draw's fetch ranges are first all guarded (MexGuard / ResolveWbGuard, which may change guest memory), then all
// validated, then patched (ShmFinishDraw): validating slot 0 before slot 1's guard applied a pass, or uploading for
// slot 1 over slot 0's patched results, would leave slot 0 stale.
static std::vector<std::pair<uint32_t, uint32_t>> shm_draw_ranges;
static void ShmFinishDraw() {
  if (shm_draw_ranges.empty()) return;
  for (auto& r : shm_draw_ranges) ShmValidate(r.first, r.second);
  { uint64_t tp = Qpc(); for (auto& r : shm_draw_ranges) ShmPatch(r.first, r.second); vb_stats.patch_t += Qpc() - tp; }  // no-op without pending passes
  shm_draw_ranges.clear();
}
ID3D11ShaderResourceView* MakeRawSRV2(uint32_t addr_bytes, uint32_t size_dwords, uint32_t endian, uint32_t lo_dw, uint32_t hi_dw);
// Returned views are owned by the shared-memory buffer / raw_cache (kept >= 60 frames) or raw_keep (NX_NOVBCACHE, cleared
// per draw after binding): a ComPtr per vertex fetch cost an AddRef + Release in d3d11 (4.8% of the CP thread, sprof2).
static std::vector<ComPtr<ID3D11ShaderResourceView>> raw_keep;
// [lo_dw, hi_dw): the dwords the draw reads (default: all). Dwords outside it may be stale in the host buffer.
ID3D11ShaderResourceView* MakeRawSRV(uint32_t addr_bytes, uint32_t size_dwords, uint32_t endian, uint32_t lo_dw = 0, uint32_t hi_dw = ~0u) {
  uint64_t t0 = Qpc(); auto r = MakeRawSRV2(addr_bytes, size_dwords, endian, lo_dw, hi_dw); vb_stats.all_t += Qpc() - t0; return r;
}
ID3D11ShaderResourceView* MakeRawSRV2(uint32_t addr_bytes, uint32_t size_dwords, uint32_t endian, uint32_t lo_dw, uint32_t hi_dw) {
  ID3D11ShaderResourceView* srv = nullptr;
  if (!size_dwords) size_dwords = 1;
  size_dwords = std::min(size_dwords, 16u * 1024 * 1024);
  hi_dw = std::min(hi_dw, size_dwords); if (lo_dw >= hi_dw) { lo_dw = 0; hi_dw = std::min(size_dwords, 1u); }
  static const bool nocache = getenv("NX_NOVBCACHE") != nullptr;
  // Pending memexport results in the range: patched into the host buffer on the GPU (no CPU round trip) when every
  // overlapping pass is GPU-patchable, else wait for them (MexGuard).
  uint64_t tg = Qpc();
  ResolveWbGuard(addr_bytes + lo_dw * 4, (hi_dw - lo_dw) * 4);
  int mex_ov = MexOverlap(addr_bytes + lo_dw * 4, (hi_dw - lo_dw) * 4);
  if (mex_ov == 2 || (mex_ov && nocache)) { mex_site = 0; MexGuard(addr_bytes + lo_dw * 4, (hi_dw - lo_dw) * 4); mex_ov = 0; }
  vb_stats.guard_t += Qpc() - tg;
  const uint32_t* src = (const uint32_t*)Phys(addr_bytes);
  uint64_t key = ((uint64_t)(addr_bytes & 0x1FFFFFFF) << 32) ^ ((uint64_t)size_dwords << 2) ^ (endian & 3);
  ++vb_stats.calls; vb_stats.bytes += (hi_dw - lo_dw) * 4ull;  // PERF3
  if (nocache) {
    raw_scratch.resize(size_dwords);
    for (uint32_t i = 0; i < size_dwords; ++i) raw_scratch[i] = Swap32(src[i], endian);
    D3D11_BUFFER_DESC d{}; d.ByteWidth = size_dwords * 4; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA sd{raw_scratch.data(), 0, 0}; ComPtr<ID3D11Buffer> b;
    if (FAILED(device->CreateBuffer(&d, &sd, &b))) return srv;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    v.BufferEx.NumElements = size_dwords; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    ComPtr<ID3D11ShaderResourceView> made; device->CreateShaderResourceView(b.Get(), &v, &made);
    raw_keep.push_back(made); return made.Get();
  }
  if (ShmOn()) {
    uint32_t rlo = (addr_bytes + lo_dw * 4) & 0x1FFFFFFF;
    uint32_t rhi = (uint32_t)std::min<uint64_t>((uint64_t)rlo + (uint64_t)(hi_dw - lo_dw) * 4, 0x20000000ull);
    if (rhi > rlo) shm_draw_ranges.push_back({rlo, rhi});  // validated + patched in ShmFinishDraw
    return shm_srv.Get();
  }
  uint64_t tl = Qpc();
  RawBuf* e = &raw_cache[key]; e->used = g_frame;
  if (!e->srv) {
    static const bool nopool = getenv("NX_NORAWPOOL") != nullptr;
    uint32_t cls = RawClass(size_dwords), cap = nopool ? size_dwords : (1u << cls);
    ComPtr<ID3D11Buffer> b;
    ++vb_stats.uniq;
    if (!nopool && !raw_free[cls].empty()) { b = std::move(raw_free[cls].back()); raw_free[cls].pop_back(); raw_free_bytes -= (uint64_t)cap * 4; }
    else {
      D3D11_BUFFER_DESC d{}; d.ByteWidth = cap * 4; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS; d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
      if (FAILED(device->CreateBuffer(&d, nullptr, &b))) { raw_cache.erase(key); return srv; }
      vb_stats.uniq_bytes += d.ByteWidth;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    v.BufferEx.NumElements = size_dwords; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (FAILED(device->CreateShaderResourceView(b.Get(), &v, &e->srv))) { raw_cache.erase(key); return srv; }
    e->buf = b; e->patch_seq = 0; uint32_t nb = (size_dwords + kVbBlockDw - 1) / kVbBlockDw;
    e->bh.assign(nb, 0); e->bs.assign(nb, 0); e->bchk.assign(nb, ~0u); e->bup.assign(nb, 0); e->bst.assign(nb, 0);
  }
  vb_stats.look_t += Qpc() - tl;
  // Blocks hashed earlier this frame get a sampled re-check (rewrites of ring data); NX_VBFULLHASH=1 = always full hash.
  static const bool fullhash = getenv("NX_VBFULLHASH") != nullptr;
  uint32_t run_b = ~0u, run_e = 0;  // pending run of dirty blocks [run_b, run_e) -> one UpdateSubresource
  auto flush = [&] {
    if (run_b == ~0u) return;
    uint64_t tu = Qpc();
    uint32_t d0 = run_b * kVbBlockDw, d1 = std::min(size_dwords, run_e * kVbBlockDw);
    raw_scratch.resize(d1 - d0);
    for (uint32_t i = d0; i < d1; ++i) raw_scratch[i - d0] = Swap32(src[i], endian);
    D3D11_BOX box{d0 * 4, 0, 0, d1 * 4, 1, 1};
    context->UpdateSubresource(e->buf.Get(), 0, &box, raw_scratch.data(), 0, 0);
    ++vb_stats.up; vb_stats.up_bytes += (d1 - d0) * 4ull; vb_stats.up_t += Qpc() - tu;
    e->patch_seq = 0;  // guest data (without pending memexport results) uploaded over the patches
    run_b = ~0u;
  };
  uint64_t th = Qpc(), th_up = vb_stats.up_t;
  for (uint32_t b = lo_dw / kVbBlockDw; b <= (hi_dw - 1) / kVbBlockDw; ++b) {
    const uint8_t* bp = (const uint8_t*)(src + b * kVbBlockDw);
    size_t bn = (size_t)(std::min(size_dwords, (b + 1) * kVbBlockDw) - b * kVbBlockDw) * 4;
    bool dirty;
    // Blocks clean for 30+ full checks (static meshes) get the full hash only every 4th frame (staggered), the sampled
    // check otherwise: a change the samples miss shows up at most 3 frames late.
    if (!fullhash && e->bup[b] && e->bchk[b] == g_frame && SampleBytes(bp, bn) == e->bs[b]) dirty = false;
    else if (!fullhash && e->bup[b] && e->bst[b] >= 30 && ((g_frame + b) & 3) && SampleBytes(bp, bn) == e->bs[b]) { dirty = false; e->bchk[b] = g_frame; }
    else {
      uint64_t h = HashBytes(bp, bn);
      dirty = !e->bup[b] || h != e->bh[b];
      e->bst[b] = dirty ? 0 : (uint8_t)std::min(255, e->bst[b] + 1);
      e->bh[b] = h; e->bs[b] = SampleBytes(bp, bn); e->bchk[b] = g_frame; e->bup[b] = 1;
    }
    if (dirty) { if (run_b == ~0u) run_b = b; run_e = b + 1; }
    else flush();
  }
  flush();
  vb_stats.hash_t += (Qpc() - th) - (vb_stats.up_t - th_up);
  if (mex_ov) { uint64_t tp = Qpc(); MexPatchGpu(e, addr_bytes & 0x1FFFFFFF, size_dwords, endian, lo_dw, hi_dw); vb_stats.patch_t += Qpc() - tp; }
  srv = e->srv.Get();
  // Drop entries unused for ~10 s (keeps GPU memory bounded as the world streams).
  static uint32_t last_sweep = 0;
  // Entries unused for 60 frames go back to the pool (was 600: ring keys piled up for 10 s).
  if (!nocache && g_frame - last_sweep > 30) {
    last_sweep = g_frame;
    for (auto it = raw_cache.begin(); it != raw_cache.end();) { if (g_frame - it->second.used > 60) { RawRelease(it->second); it = raw_cache.erase(it); } else ++it; }
  }
  return srv;
}

// ---------------- guest textures ----------------
namespace xe = rex::graphics::xenos;
static std::set<uint32_t> resolved_to_memory;
static std::unordered_map<uint32_t, uint64_t> resolve_seq; static uint64_t resolve_counter = 0;  // order of resolves per dest  // resolve destinations written to guest memory (read back as guest textures)
struct GuestTex { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11ShaderResourceView> views[16]; uint64_t hash = 0, hash_c = 0; uint32_t checked = 0xFFFFFFFF, used = 0, defer = 0;
                  uint8_t cpuw = 0;      // re-check forced in this CP frame by a reported CPU write (GpuTexNoteCpuWrite)
                  uint32_t lm_seq = 0; uint64_t lm_h = 0;  // lightmap scratch snapshot this host copy was made from (LmSnapFor)
                  // layout of the stored levels, for GPU-side patches of resolves into the texture (TexPatchResolve)
                  struct Lv { uint32_t addr, pitch, avail, ox, oy, bw, bh, size, wl, hl; } lay[16] = {}; uint32_t nlev = 0, endian = 0, bpb_log2 = 0, block = 1; bool patchable = false;
                  uint32_t hb_addr = 0, hm_addr = 0; uint64_t hb_bytes = 0, hm_bytes = 0;
                  uint64_t gpu_seq = 0, up_seq = 0;  // last GPU-side bake patch / last upload, in g_bake_seq units
                  uint32_t pep = 0; uint16_t stable = 0; uint8_t pflt = 0; uint64_t pep_h = 0, pep_hc = 0, pep_hf = 0;  // page tracker (GetGuestTexture2)
                  uint64_t hash_f = 0;  // full hash of every byte (textures up to kTexExactBytes, TexExact)
                  uint8_t vmode = 0;     // F9 verification (EvVerifyGt): 1 tiled / 2 linear raw blocks (no conversion), 0 not comparable
                  uint32_t base = 0, extent = 0, mbase = 0, mextent = 0;
                  std::vector<uint8_t> cpu0; uint32_t cpu_w = 0, cpu_h = 0, cpu_bpb = 0, cpu_rel = 0; bool cpu_snorm = false; DXGI_FORMAT cpu_fmt{}; };  // first level as uploaded (small 1-byte textures, for CPU shaders)
GuestTex* g_last_guest_tex = nullptr;  // GetGuestTexture's entry for the texture it returned (nullptr: resolved/none)
uint32_t g_last_tex_rel = 0;            // ... and the mip it was viewed from (mip_min_level - first stored level)
std::map<uint64_t, GuestTex> tex_cache;
static bool ev_bake_seen = false;  // NX_F9BAKE=1: a bake resolve happened this frame -> capture the next frame automatically
std::vector<GuestTex*> g_ev_texs; bool g_ev_tex_rec = false;  // F9 capture: guest textures the current draw fetched (EvVerifyGt)
uint64_t g_bake_seq = 0;  // bake resolves issued (BakeResolveGpu)
// As Xenia (texture_cache.h): mip_min_level is not part of the texture, only of how it is sampled. The host texture
// holds every stored level; a raised minimum level is a view starting at that mip (the same texel/LOD mapping as an
// upload starting there), so the streamer moving the LOD no longer re-uploads the whole texture under a new key.
ID3D11ShaderResourceView* GtView(GuestTex& gt, uint32_t rel) {
  if (!rel || !gt.tex || !gt.srv) return gt.srv.Get();
  D3D11_TEXTURE2D_DESC td; gt.tex->GetDesc(&td);
  rel = std::min(rel, std::min(td.MipLevels - 1, 15u)); if (!rel) return gt.srv.Get();
  if (!gt.views[rel]) {
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = td.Format;
    if (td.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) { v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE; v.TextureCube.MostDetailedMip = rel; v.TextureCube.MipLevels = td.MipLevels - rel; }
    else { v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MostDetailedMip = rel; v.Texture2D.MipLevels = td.MipLevels - rel; }
    if (FAILED(device->CreateShaderResourceView(gt.tex.Get(), &v, &gt.views[rel]))) return gt.srv.Get();
  }
  return gt.views[rel].Get();
}
std::map<uint64_t, ComPtr<ID3D11SamplerState>> sampler_cache;
ComPtr<ID3D11Buffer> cb_tex; ComPtr<ID3D11Buffer> cb_tex_vs;
uint32_t g_frame = 0;

int32_t TiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bpb_log2) {
  pitch = (pitch + 31) & ~31u;
  int32_t macro = ((x >> 5) + (y >> 5) * int32_t(pitch >> 5)) << (bpb_log2 + 7);
  int32_t micro = ((x & 7) + ((y & 0xE) << 2)) << bpb_log2;
  int32_t offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

struct FmtInfo { DXGI_FORMAT dxgi; uint32_t bpb_log2; uint32_t block; int convert; bool replicate; };
// convert: 0 direct, 1 = 1_5_5_5 -> RGBA8, 2 = 4_4_4_4 -> RGBA8, 3 = 5_6_5 -> RGBA8, 4 = DXT3A (block copy, then CPU decode)

// CPU block decoders, used when D3D11 can't take the compressed data (BC sizes must be multiples of 4; DXT3A has no
// D3D format). Input blocks are already 32-bit endian-swapped, i.e. in PC BC layout.
void DecodeBC4(const uint8_t* b, uint8_t* o, uint32_t stride) {  // 16 texels, o[(y*4+x)*stride]
  uint32_t a0 = b[0], a1 = b[1], pal[8] = {a0, a1};
  if (a0 > a1) for (int i = 1; i < 7; ++i) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
  else { for (int i = 1; i < 5; ++i) pal[i + 1] = ((5 - i) * a0 + i * a1) / 5; pal[6] = 0; pal[7] = 255; }
  uint64_t bits = 0; for (int i = 0; i < 6; ++i) bits |= (uint64_t)b[2 + i] << (8 * i);
  for (int t = 0; t < 16; ++t) o[t * stride] = (uint8_t)pal[(bits >> (3 * t)) & 7];
}
void DecodeDXT3A(const uint8_t* b, uint8_t* o, uint32_t stride) {  // 4 bits per texel, low nibble first (Xenia XeDXT3FourBlocksRowToA8)
  for (int t = 0; t < 16; ++t) { uint32_t n = (b[t >> 1] >> ((t & 1) * 4)) & 15; o[t * stride] = (uint8_t)(n * 17); }
}
void DecodeBC1Color(const uint8_t* b, uint8_t* o, bool bc1) {  // RGBA8 x16
  uint16_t c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8); uint32_t c[4][4];
  auto ex = [](uint16_t v, uint32_t* d) { d[0] = ((v >> 11) & 31) * 255 / 31; d[1] = ((v >> 5) & 63) * 255 / 63; d[2] = (v & 31) * 255 / 31; d[3] = 255; };
  ex(c0, c[0]); ex(c1, c[1]);
  for (int k = 0; k < 4; ++k) {
    if (!bc1 || c0 > c1) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3; }
    else { c[2][k] = (c[0][k] + c[1][k]) / 2; c[3][k] = 0; }
  }
  if (!bc1 || c0 > c1) c[3][3] = 255; else c[2][3] = 255;
  uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
  for (int t = 0; t < 16; ++t) { uint32_t i = (idx >> (2 * t)) & 3; for (int k = 0; k < 4; ++k) o[t * 4 + k] = (uint8_t)c[i][k]; }
}
// Decodes bw x bh blocks (block bytes `bb`) into w x h texels of `cpp` bytes. Returns the host format.
DXGI_FORMAT DecodeBlocks(xe::TextureFormat f, const uint8_t* src, uint32_t bw, uint32_t bh, uint32_t w, uint32_t h, std::vector<uint8_t>& dst, uint32_t& cpp) {
  using F = xe::TextureFormat;
  DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM; cpp = 4; uint32_t bb = 16;
  if (f == F::k_DXT5A || f == F::k_DXT3A) { fmt = DXGI_FORMAT_R8_UNORM; cpp = 1; bb = 8; }
  else if (f == F::k_DXN) { fmt = DXGI_FORMAT_R8G8_UNORM; cpp = 2; }
  else if (f == F::k_DXT1) bb = 8;
  dst.assign((size_t)w * h * cpp, 0);
  uint8_t tmp[64];
  for (uint32_t by = 0; by < bh; ++by)
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const uint8_t* b = src + ((size_t)by * bw + bx) * bb;
      switch (f) {
        case F::k_DXT5A: DecodeBC4(b, tmp, 1); break;
        case F::k_DXT3A: DecodeDXT3A(b, tmp, 1); break;
        case F::k_DXN: DecodeBC4(b, tmp, 2); DecodeBC4(b + 8, tmp + 1, 2); break;
        case F::k_DXT1: DecodeBC1Color(b, tmp, true); break;
        case F::k_DXT2_3: DecodeBC1Color(b + 8, tmp, false); for (int t = 0; t < 16; ++t) tmp[t * 4 + 3] = (uint8_t)(((b[t >> 1] >> ((t & 1) * 4)) & 15) * 17); break;
        default: { uint8_t a[16]; DecodeBC4(b, a, 1); DecodeBC1Color(b + 8, tmp, false); for (int t = 0; t < 16; ++t) tmp[t * 4 + 3] = a[t]; } break;  // DXT4_5
      }
      for (uint32_t y = 0; y < 4; ++y) {
        uint32_t py = by * 4 + y; if (py >= h) break;
        for (uint32_t x = 0; x < 4; ++x) { uint32_t px = bx * 4 + x; if (px >= w) break; memcpy(&dst[((size_t)py * w + px) * cpp], &tmp[(y * 4 + x) * cpp], cpp); }
      }
    }
  return fmt;
}
bool GetFmt(xe::TextureFormat f, FmtInfo& o) {
  using F = xe::TextureFormat;
  switch (f) {
    case F::k_8: case F::k_8_A: case F::k_8_B: o = {DXGI_FORMAT_R8_UNORM, 0, 1, 0, true}; return true;
    case F::k_8_8: o = {DXGI_FORMAT_R8G8_UNORM, 1, 1, 0, false}; return true;
    case F::k_8_8_8_8: case F::k_8_8_8_8_A: o = {DXGI_FORMAT_R8G8B8A8_UNORM, 2, 1, 0, false}; return true;
    case F::k_2_10_10_10: o = {DXGI_FORMAT_R10G10B10A2_UNORM, 2, 1, 0, false}; return true;
    case F::k_1_5_5_5: o = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, false}; return true;
    case F::k_4_4_4_4: o = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 2, false}; return true;
    case F::k_5_6_5: o = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 3, false}; return true;
    case F::k_DXT1: o = {DXGI_FORMAT_BC1_UNORM, 3, 4, 0, false}; return true;
    case F::k_DXT2_3: o = {DXGI_FORMAT_BC2_UNORM, 4, 4, 0, false}; return true;
    case F::k_DXT4_5: o = {DXGI_FORMAT_BC3_UNORM, 4, 4, 0, false}; return true;
    case F::k_DXT5A: o = {DXGI_FORMAT_BC4_UNORM, 3, 4, 0, true}; return true;
    case F::k_DXT3A: o = {DXGI_FORMAT_R8_UNORM, 3, 4, 4, true}; return true;  // always CPU-decoded (no D3D equivalent)
    case F::k_DXN: o = {DXGI_FORMAT_BC5_UNORM, 4, 4, 0, false}; return true;
    case F::k_16: o = {DXGI_FORMAT_R16_UNORM, 1, 1, 0, true}; return true;
    case F::k_16_16: o = {DXGI_FORMAT_R16G16_UNORM, 2, 1, 0, false}; return true;
    case F::k_16_16_16_16: o = {DXGI_FORMAT_R16G16B16A16_UNORM, 3, 1, 0, false}; return true;
    case F::k_16_FLOAT: o = {DXGI_FORMAT_R16_FLOAT, 1, 1, 0, true}; return true;
    case F::k_16_16_FLOAT: o = {DXGI_FORMAT_R16G16_FLOAT, 2, 1, 0, false}; return true;
    case F::k_16_16_16_16_FLOAT: o = {DXGI_FORMAT_R16G16B16A16_FLOAT, 3, 1, 0, false}; return true;
    case F::k_32_FLOAT: o = {DXGI_FORMAT_R32_FLOAT, 2, 1, 5, true}; return true;
    case F::k_32_32_FLOAT: o = {DXGI_FORMAT_R32G32_FLOAT, 3, 1, 0, false}; return true;
    case F::k_32_32_32_32_FLOAT: o = {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 1, 0, false}; return true;
    default: return false;
  }
}

ID3D11SamplerState* GetSampler(const uint32_t* f) {
  uint32_t d0 = f[0], d3 = f[3], d4 = f[4];
  uint32_t cx = (d0 >> 10) & 7, cy = (d0 >> 13) & 7, mag = (d3 >> 19) & 3, mn = (d3 >> 21) & 3, mip = (d3 >> 23) & 3;
  int32_t bias = (int32_t)(d4 << 10) >> 22;  // lod_bias: signed 10 bits at 12..21, 5 fractional bits
  uint64_t key = cx | (cy << 3) | (mag << 6) | (mn << 8) | (mip << 10) | ((uint64_t)(uint32_t)bias << 12);
  auto& s = sampler_cache[key];
  if (!s) {
    auto am = [](uint32_t c) {
      switch (c) { case 0: return D3D11_TEXTURE_ADDRESS_WRAP; case 1: return D3D11_TEXTURE_ADDRESS_MIRROR;
        case 2: case 4: return D3D11_TEXTURE_ADDRESS_CLAMP; case 6: return D3D11_TEXTURE_ADDRESS_BORDER; default: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE; }
    };
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = (D3D11_FILTER)(((mn == 1) ? 0x10 : 0) | ((mag == 1) ? 0x4 : 0) | ((mip == 1) ? 0x1 : 0));
    sd.AddressU = am(cx); sd.AddressV = am(cy); sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = mip == 2 ? 0.0f : D3D11_FLOAT32_MAX; sd.MipLODBias = bias / 32.0f; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    device->CreateSamplerState(&sd, &s);
  }
  return s.Get();
}

// Runs fn(begin, end) over [0, n) rows, split across 8 threads when the work (items) is large (texture uploads).
template <class F> static void ParallelRows(uint32_t n, size_t items, F&& fn) {
  if (items < 65536 || n < 16) { fn(0u, n); return; }
  constexpr uint32_t kParts = 8; std::future<void> f[kParts - 1]; uint32_t step = (n + kParts - 1) / kParts;
  for (uint32_t k = 1; k < kParts; ++k) { uint32_t a = std::min(n, k * step), b = std::min(n, (k + 1) * step); f[k - 1] = std::async(std::launch::async, [&fn, a, b] { if (a < b) fn(a, b); }); }
  fn(0u, std::min(n, step));
  for (auto& x : f) x.wait();
}
// Per-frame memo of GetGuestTexture for guest-memory textures: fetch constant (6 dwords) -> entry + swizzle word. Valid
// while the entry was checked this frame and no resolve happened since (tex_memo_epoch); pending GPU writes into the
// texture are still waited for (MexGuard). ~10k lookups per frame in heavy scenes.
struct TexMemo { uint32_t f[6]; uint32_t frame, epoch, swz, rel; GuestTex* gt; };
static std::unordered_map<uint64_t, TexMemo> tex_memo;
static TexMemo tex_slot_memo[32] = {};
static uint32_t tex_memo_epoch = 0;
uint64_t tex_gen = 0;  // bumped when tex_cache gains an entry
// CPU writes reported by guest-thread hooks (lightmap_stream_sync.cpp: the streaming worker inflating into its scratch
// half). The cache checks a texture once per CP frame (GuestTex::checked); Xenia's write-watched cache would see such a
// write at the next draw. TexApplyCpuWrites (CP thread, every draw) makes the overlapping entries already checked this
// frame check memory again. PERF7 line: notes / entries re-checked / re-checks that found new content (= stale avoided).
static std::mutex g_cpuw_mu; static std::vector<std::pair<uint32_t, uint32_t>> g_cpuw_ranges; static std::atomic<uint32_t> g_cpuw_seq{0};
static uint64_t g_cpuw_notes = 0, g_cpuw_rechecks = 0, g_cpuw_changed = 0;
void TexNoteCpuWriteImpl(uint32_t phys, uint32_t len) {
  std::lock_guard lk(g_cpuw_mu); if (g_cpuw_ranges.size() < 64) g_cpuw_ranges.push_back({phys, len}); g_cpuw_seq.fetch_add(1, std::memory_order_release);
}
// Lightmap streaming scratch snapshots (lightmap_stream_sync.cpp hooks sub_82CC9C18). The game issues the tile copies
// that read one scratch half, then lets the worker inflate the next jobs; it assumes each copy reads the scratch as it
// was when the copy was issued (the real GPU runs them within the frame). Our CP can run a copy after the worker has
// already rewritten that half. When sub_82CC9C18 is about to issue copies the worker is idle, so both halves hold exactly
// what every copy issued up to then must read: the main thread copies them here, and textures inside the scratch are
// uploaded from the latest snapshot instead of live memory. PERF7 line: snapshot uploads and how many of them found
// live memory already different (= copies that would have baked newer, wrong tiles). NX_NOLMSNAP=1 disables.
struct LmSnap { uint32_t lo = 0, len = 0, seq = 0; std::vector<uint8_t> bytes; };
static std::mutex g_lmsnap_mu; static std::shared_ptr<const LmSnap> g_lmsnap; static std::atomic<uint32_t> g_lmsnap_seq{0};
static std::atomic<uint64_t> g_lmsnap_range{0};  // lo << 32 | len of the latest snapshot (lock-free pre-check)
static uint64_t g_lmsnap_n = 0, g_lmsnap_up = 0, g_lmsnap_memdiff = 0, g_lmsnap_reuse = 0;
static bool LmSnapOn() { static const bool on = getenv("NX_NOLMSNAP") == nullptr; return on; }
void LmSnapshotImpl(uint32_t lo, uint32_t len) {  // main thread
  if (!LmSnapOn() || !len || len > (8u << 20)) return;
  auto sn = std::make_shared<LmSnap>(); sn->lo = lo & 0x1FFFFFFF; sn->len = len; sn->bytes.resize(len); memcpy(sn->bytes.data(), Phys(sn->lo), len);
  std::lock_guard lk(g_lmsnap_mu); sn->seq = g_lmsnap_seq.load(std::memory_order_relaxed) + 1; g_lmsnap = sn; g_lmsnap_range.store((uint64_t)sn->lo << 32 | sn->len, std::memory_order_relaxed); g_lmsnap_seq.store(sn->seq, std::memory_order_release); ++g_lmsnap_n;
}
static std::shared_ptr<const LmSnap> LmSnapFor(uint32_t a0, uint64_t n0, uint32_t a1, uint64_t n1) {
  if (!LmSnapOn() || !g_lmsnap_seq.load(std::memory_order_acquire) || (!n0 && !n1)) return nullptr;
  { uint64_t r = g_lmsnap_range.load(std::memory_order_relaxed); uint32_t lo = (uint32_t)(r >> 32), len = (uint32_t)r;
    auto ovl = [&](uint32_t a, uint64_t n) { a &= 0x1FFFFFFF; return n && a + n > lo && a < (uint64_t)lo + len; };
    if (!ovl(a0, n0) && !ovl(a1, n1)) return nullptr; }
  std::shared_ptr<const LmSnap> sn; { std::lock_guard lk(g_lmsnap_mu); sn = g_lmsnap; }
  auto in = [&](uint32_t a, uint64_t n) { a &= 0x1FFFFFFF; return !n || (a >= sn->lo && (uint64_t)a + n <= (uint64_t)sn->lo + sn->len); };
  return (sn && in(a0, n0) && in(a1, n1)) ? sn : nullptr;
}
static void TexApplyCpuWrites() {
  static uint32_t seen = 0; uint32_t seq = g_cpuw_seq.load(std::memory_order_acquire); if (seq == seen) return;
  std::vector<std::pair<uint32_t, uint32_t>> rs; { std::lock_guard lk(g_cpuw_mu); rs.swap(g_cpuw_ranges); seen = g_cpuw_seq.load(std::memory_order_relaxed); }
  for (auto [lo, len] : rs) {
    ++g_cpuw_notes; uint32_t hi = lo + len;
    for (auto& [key, gt] : tex_cache)
      if (gt.checked == g_frame && ((gt.extent && gt.base < hi && lo < gt.base + gt.extent) || (gt.mextent && gt.mbase < hi && lo < gt.mbase + gt.mextent))) {
        gt.checked = 0xFFFFFFFE; gt.cpuw = 1; ++g_cpuw_rechecks; }
  }
}
static bool GpuWritesPending();
// SRV for the guest texture described by fetch constant `idx`, or nullptr if unsupported. swz_out = swizzle word for the shader.
ID3D11ShaderResourceView* GetGuestTexture2(uint32_t idx, uint32_t& swz_out);
ID3D11ShaderResourceView* GetGuestTexture(uint32_t idx, uint32_t& swz_out) {
  g_tex_scale = 1;
  static const bool nomemo = getenv("NX_NOTEXMEMO") != nullptr;
  const uint32_t* fr = &registers[0x4800 + idx * 6];
  // Most draws revisit the same small set of texture slots. Avoid hashing and querying the global map
  // when this slot's exact fetch constant was already validated in the current frame.
  if (!nomemo && idx < 32) {
    TexMemo& slot = tex_slot_memo[idx];
    if (slot.gt && slot.frame == g_frame && slot.epoch == tex_memo_epoch && !memcmp(slot.f, fr, 24)) {
      GuestTex* gt = slot.gt;
      if (GpuWritesPending()) { mex_site = 1; rwb_skip_bake = true; if (gt->extent) MexGuard(gt->base, gt->extent); if (gt->mextent) MexGuard(gt->mbase, gt->mextent); rwb_skip_bake = false; }
      if (gt->srv && gt->checked == g_frame && (!gt->lm_seq || gt->lm_seq == g_lmsnap_seq.load(std::memory_order_acquire))) {
        g_last_guest_tex = gt; g_last_tex_rel = slot.rel; gt->used = g_frame; swz_out = slot.swz;
        if (g_ev_tex_rec) g_ev_texs.push_back(gt);
        return GtView(*gt, slot.rel);
      }
    }
  }
  uint64_t mk = HashBytes((const uint8_t*)fr, 24);
  if (!nomemo) {
    auto it = tex_memo.find(mk);
    if (it != tex_memo.end() && it->second.frame == g_frame && it->second.epoch == tex_memo_epoch && !memcmp(it->second.f, fr, 24)) {
      GuestTex* gt = it->second.gt;
      if (GpuWritesPending()) { mex_site = 1; rwb_skip_bake = true; if (gt->extent) MexGuard(gt->base, gt->extent); if (gt->mextent) MexGuard(gt->mbase, gt->mextent); rwb_skip_bake = false; }
      if (gt->srv && gt->checked == g_frame && (!gt->lm_seq || gt->lm_seq == g_lmsnap_seq.load(std::memory_order_acquire))) {
        g_last_guest_tex = gt; g_last_tex_rel = it->second.rel; gt->used = g_frame; swz_out = it->second.swz;
        if (idx < 32) tex_slot_memo[idx] = it->second;
        if (g_ev_tex_rec) g_ev_texs.push_back(gt); return GtView(*gt, it->second.rel);
      }
    }
  }
  ID3D11ShaderResourceView* v = GetGuestTexture2(idx, swz_out);
  if (!nomemo && v && g_last_guest_tex && g_last_guest_tex->srv && GtView(*g_last_guest_tex, g_last_tex_rel) == v && g_last_guest_tex->checked == g_frame) {
    if (tex_memo.size() > 8192) tex_memo.clear();
    TexMemo& m = tex_memo[mk]; memcpy(m.f, fr, 24); m.frame = g_frame; m.epoch = tex_memo_epoch; m.swz = swz_out; m.rel = g_last_tex_rel; m.gt = g_last_guest_tex;
    if (idx < 32) tex_slot_memo[idx] = m;
  }
  return v;
}
// Texture upload budget: once this frame's uploads took 3 ms, re-uploads of textures that changed (streaming in,
// rewritten) of 256 KB+ keep their current host copy for up to 8 frames instead of stalling the frame; they are
// retried every frame (hashes kept). New textures always upload. NX_NOTEXDEFER=1 disables.
static uint32_t tex_budget_frame = ~0u; static uint64_t tex_budget_us = 0; static uint64_t tex_deferred = 0;
static bool TexDeferReupload(GuestTex& gt, uint64_t bytes) {
  // Off by default since 2026-12-11 23:xx: a deferred CPU-side change can be the lightmap streaming scratch, whose stale
  // tiles the game's GPU copies then bake into the atlas for good. NX_TEXDEFER=1 enables (Xenia never defers).
  static const bool off = getenv("NX_TEXDEFER") == nullptr;
  if (off || bytes < 256 * 1024) return false;
  if (tex_budget_frame != g_frame) { tex_budget_frame = g_frame; tex_budget_us = 0; }
  if (tex_budget_us < 3000 || gt.defer >= 8) return false;
  ++gt.defer; ++tex_deferred; return true;
}
uint64_t TexSampleHash(const GuestTex& gt, uint32_t samples) {  // strided sample hash of the texture's guest memory
  uint64_t hash = 1469598103934665603ull;
  for (int r = 0; r < 2; ++r) {
    uint64_t bytes = r ? gt.hm_bytes : gt.hb_bytes; if (!bytes) continue;
    const uint32_t* src = (const uint32_t*)Phys(r ? gt.hm_addr : gt.hb_addr); uint32_t n = (uint32_t)(bytes / 4), step = std::max(1u, n / samples);
    for (uint32_t i = 0; i < n; i += step) { hash ^= src[i]; hash *= 1099511628211ull; }
    hash ^= n;
  }
  return hash;
}
// Exact change detection (as Xenia's write-watched texture cache) for textures up to 1 MB: a hash of every byte, not
// samples. The sampled hashes can miss a small rewrite (one lightmap tile in the ~700 KB streaming scratch the game's
// tile copies read: the copy then bakes the previous tile into the atlas -> green/black lightmap blocks). Larger
// textures keep the sampled check. NX_TEXSAMPLED=1 = sampled only (old behaviour).
constexpr uint64_t kTexExactBytes = 1u << 20;
static bool TexExact(const GuestTex& gt) { static const bool off = getenv("NX_TEXSAMPLED") != nullptr; return !off && gt.hb_bytes + gt.hm_bytes <= kTexExactBytes; }
static uint64_t TexFullHash(const GuestTex& gt) {
  uint64_t t0 = Qpc(), h = 0x51ED270B27C3A1F5ull;
  if (gt.hb_bytes) h ^= HashBytes(Phys(gt.hb_addr), (size_t)gt.hb_bytes);
  if (gt.hm_bytes) h ^= HashBytes(Phys(gt.hm_addr), (size_t)gt.hm_bytes) * 0x9E3779B97F4A7C15ull;
  ++vb_stats.tex_full_n; vb_stats.tex_full_t += Qpc() - t0; return h;
}
struct TexUpRec { uint32_t addr, w, h, fmt, levels, kb, us; char why; };
static std::vector<TexUpRec> tex_up_recs;  // slowest uploads since the last present (HITCH log)
ID3D11ShaderResourceView* GetGuestTexture2(uint32_t idx, uint32_t& swz_out) {
  g_last_guest_tex = nullptr; g_last_tex_rel = 0;
  xe::xe_gpu_texture_fetch_t f; memcpy(&f, &registers[0x4800 + idx * 6], 24);
  swz_out = f.swizzle | ((((uint32_t)f.exp_adjust) & 63u) << 20)  // exp_adjust applied by xswz in the shader
          | (((uint32_t)f.clamp_x & 7u) << 26) | (((uint32_t)f.clamp_y & 7u) << 29);  // address modes for point fetches (xpoint)
  uint32_t base = f.base_address << 12;
  static std::set<uint64_t> why;
  auto note = [&](const char* r) { if (why.insert(((uint64_t)idx << 32) ^ registers[0x4800 + idx * 6 + 1] ^ (uint64_t)(uintptr_t)r).second && why.size() < 60)
    Log("nx: tex idx=%u unusable (%s): d0=%08X d1=%08X d2=%08X d3=%08X d5=%08X", idx, r, registers[0x4800 + idx * 6], registers[0x4800 + idx * 6 + 1], registers[0x4800 + idx * 6 + 2], registers[0x4800 + idx * 6 + 3], registers[0x4800 + idx * 6 + 5]); };
  if (!base) { note("no base"); return nullptr; }
  bool is1d = f.dimension == xe::DataDimension::k1D;
  bool cube = f.dimension == xe::DataDimension::kCube;
  if ((f.dimension != xe::DataDimension::k2DOrStacked && !is1d && !cube) || f.stacked) { note("dimension/stacked"); return nullptr; }
  auto rt = resolved.find(base & 0x1FFFFFFF);
  if (!cube && rt != resolved.end() && rt->second.srv && !resolved_to_memory.count(base & 0x1FFFFFFF)) {
    // Resolves are rounded up to 8-row tiles (320x184) while the fetch describes the real size (320x180): normalized UVs
    // must span only the fetched texels, or the image is stretched and the padding rows show at the bottom.
    uint32_t fw = is1d ? f.size_1d.width + 1 : f.size_2d.width + 1, fh = is1d ? 1 : f.size_2d.height + 1;
    HostTexture& src = rt->second;
    // Resolved base with a mip chain (the HZB depth pyramid: 512x256 k_32_FLOAT, each mip resolved by the GPU to its
    // Xenia-layout address). Compose one host texture with every resolved level, so register-LOD fetches (setTexLOD in
    // the occlusion test VS and the pyramid reducer) read the right mip instead of level 0. Copied on each use because
    // the reducer resolves level n and reads it for n+1 within the frame. NX_NORESOLVEMIPS=1 disables.
    static const bool no_rmips = getenv("NX_NORESOLVEMIPS") != nullptr;
    if (!no_rmips && src.rs == 1.f && !is1d && f.mip_address && f.mip_max_level > 0 && f.mip_min_level == 0 && !f.packed_mips) {
      FmtInfo mfi;
      bool depth_fmt = f.format == xe::TextureFormat::k_24_8 || f.format == xe::TextureFormat::k_24_8_FLOAT;  // depth resolves (host R32_FLOAT)
      if (depth_fmt) mfi = {DXGI_FORMAT_R32_FLOAT, 2, 1, 0, false};
      // Only the depth pyramid (as the ReX fix): other resolved textures keep level 0, so stale resolves that happen to
      // sit at mip addresses never leak in.
      if (depth_fmt || f.format == xe::TextureFormat::k_32_FLOAT) { if (!depth_fmt) GetFmt(f.format, mfi);
        auto np2 = [](uint32_t v) { uint32_t q = 1; while (q < v) q <<= 1; return q; };
        auto al = [](uint64_t v, uint64_t a) { return (v + a - 1) / a * a; };
        uint32_t bpb = 1u << mfi.bpb_log2, lin_align = f.tiled ? 32u : std::max(256u / bpb, 32u);
        uint32_t ma = (f.mip_address << 12) & 0x1FFFFFFF, maxl = std::min<uint32_t>(f.mip_max_level, 15);
        uint32_t lw0 = std::min(fw, src.w), lh0 = std::min(fh, src.h);
        HostTexture* lv[16] = {&src}; uint32_t n = 1; uint64_t off = 0;
        uint64_t prev_seq = resolve_seq.count(base & 0x1FFFFFFF) ? resolve_seq[base & 0x1FFFFFFF] : ~0ull;
        for (uint32_t L = 1; L <= maxl; ++L) {
          uint32_t pt = std::max(np2(fw) >> L, 1u), rows = std::max(np2(fh) >> L, 1u);
          auto r = resolved.find(ma + (uint32_t)off);
          off += al(al(pt, lin_align) * bpb * al(rows, 32), 4096);
          if (r == resolved.end() || !r->second.tex || r->second.fmt != src.fmt || resolved_to_memory.count(r->first)) break;
          // Levels must have been resolved after the previous level (the pyramid is built base -> 1 -> 2 ...).
          auto sq = resolve_seq.find(r->first);
          if (sq == resolve_seq.end() || sq->second <= prev_seq) break;
          prev_seq = sq->second;
          lv[n++] = &r->second;
          if (std::max(fw >> L, 1u) == 1 && std::max(fh >> L, 1u) == 1) break;
        }
        if (n > 1) {
          struct Chain { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11ShaderResourceView> srv[16]; uint32_t w = 0, h = 0, levels = 0; DXGI_FORMAT fmt{}; };
          static std::map<uint64_t, Chain> chains;
          Chain& c = chains[((uint64_t)(base & 0x1FFFFFFF) << 32) ^ ma];
          uint32_t full = 1; while ((std::max(lw0, lh0) >> full) >= 1 && full < 16) ++full;  // complete chain down to 1x1
          if (!c.tex || c.w != lw0 || c.h != lh0 || c.fmt != src.fmt) {
            c = {}; D3D11_TEXTURE2D_DESC d{}; d.Width = lw0; d.Height = lh0; d.MipLevels = full; d.ArraySize = 1; d.Format = src.fmt; d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            device->CreateTexture2D(&d, nullptr, &c.tex);
            c.w = lw0; c.h = lh0; c.levels = full; c.fmt = src.fmt;
            static int logged = 0; if (logged++ < 8) Log("nx: resolved mip chain base=%08X %ux%u levels=%u fmt=%u", base & 0x1FFFFFFF, lw0, lh0, full, (uint32_t)f.format);
          }
          n = std::min(n, c.levels);
          if (c.tex && !c.srv[n - 1]) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = src.fmt; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = n;
            device->CreateShaderResourceView(c.tex.Get(), &sd, &c.srv[n - 1]);
          }
          if (c.srv[n - 1]) {
            for (uint32_t L = 0; L < n; ++L) {
              uint32_t w = std::min(std::max(lw0 >> L, 1u), lv[L]->w), h = std::min(std::max(lh0 >> L, 1u), lv[L]->h);
              D3D11_BOX box{0, 0, 0, w, h, 1}; context->CopySubresourceRegion(c.tex.Get(), L, 0, 0, 0, lv[L]->tex.Get(), 0, &box);
            }
            return c.srv[n - 1].Get();
          }
        }
      }
    }
    static const bool nocrop = getenv("NX_NORESOLVECROP") != nullptr;
    g_tex_scale = src.rs; fw = Sz(fw, src.rs); fh = Sz(fh, src.rs);
    if (is1d || (fw >= src.w && fh >= src.h) || nocrop) return src.srv.Get();
    fw = std::min(fw, src.w); fh = std::min(fh, src.h);
    static std::map<uint32_t, HostTexture> crops;
    HostTexture& c = GetTexture(crops, base & 0x1FFFFFFF, fw, fh, src.fmt);
    if (!c.srv) return src.srv.Get();
    D3D11_BOX box{0, 0, 0, fw, fh, 1}; context->CopySubresourceRegion(c.tex.Get(), 0, 0, 0, 0, src.tex.Get(), 0, &box);
    return c.srv.Get();
  }
  FmtInfo fi;
  if (!GetFmt(f.format, fi)) {
    static std::set<uint32_t> warned;
    if (warned.insert((uint32_t)f.format).second) Log("nx: unsupported texture format %u", (uint32_t)f.format);
    return nullptr;
  }
  if (fi.replicate) swz_out |= 0x10000;
  // Signedness and integer num_format, as Xenia (xenia-canary d119505, the fix of the black floors/lightmaps):
  // signed components read through an SNORM view, unsigned-biased ones as 2v-1 (bits 12..15), and num_format=integer
  // scales the normalized value back to the raw integer (bits 17..19 select the factor; applied by xswz).
  const uint32_t sgn[4] = {(uint32_t)f.sign_x, (uint32_t)f.sign_y, (uint32_t)f.sign_z, (uint32_t)f.sign_w};
  bool snorm_view = false;
  if (!fi.convert && (sgn[0] == 1 || sgn[1] == 1 || sgn[2] == 1 || sgn[3] == 1)) {
    switch (fi.dxgi) {
      case DXGI_FORMAT_R8_UNORM: fi.dxgi = DXGI_FORMAT_R8_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_R8G8_UNORM: fi.dxgi = DXGI_FORMAT_R8G8_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_R8G8B8A8_UNORM: fi.dxgi = DXGI_FORMAT_R8G8B8A8_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_R16_UNORM: fi.dxgi = DXGI_FORMAT_R16_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_R16G16_UNORM: fi.dxgi = DXGI_FORMAT_R16G16_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_R16G16B16A16_UNORM: fi.dxgi = DXGI_FORMAT_R16G16B16A16_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_BC4_UNORM: fi.dxgi = DXGI_FORMAT_BC4_SNORM; snorm_view = true; break;
      case DXGI_FORMAT_BC5_UNORM: fi.dxgi = DXGI_FORMAT_BC5_SNORM; snorm_view = true; break;
      default: break;
    }
  }
  for (int i = 0; i < 4; ++i) if (sgn[i] == 2) swz_out |= 1u << (12 + i);
  if (f.num_format && !fi.convert) {
    uint32_t bits = 0;
    switch (fi.dxgi) {
      case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8B8A8_SNORM: bits = 8; break;
      case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16B16A16_SNORM: bits = 16; break;
      case DXGI_FORMAT_R10G10B10A2_UNORM: bits = 10; break;
      default: break;
    }
    uint32_t code = bits == 8 ? (snorm_view ? 1 : 2) : bits == 16 ? (snorm_view ? 3 : 4) : bits == 10 ? 6 : 0;  // 127/255/32767/65535/-/1023
    swz_out |= code << 17;
  }
  uint32_t w = is1d ? f.size_1d.width + 1 : f.size_2d.width + 1, h = is1d ? 1 : f.size_2d.height + 1;
  if (w > 16384 || h > 8192) return nullptr;
  const uint32_t B = fi.block, bpb = 1u << fi.bpb_log2, faces = cube ? 6 : 1;
  uint32_t endian = (uint32_t)f.endianness;
  bool tiled = f.tiled && !is1d;
  // Mip range and layout, as Xenia (texture_util.cc GetSubresourcesFromFetchConstant / GetGuestTextureLayout /
  // GetPackedMipOffset): level 0 at base_address with the fetch pitch, levels 1+ at mip_address with power-of-two
  // pitches, each level aligned to 32x32 blocks and 4 KB, and levels whose short side is <= 16 packed into one tail.
  auto np2 = [](uint32_t v) { uint32_t q = 1; while (q < v) q <<= 1; return q; };
  auto lg2c = [](uint32_t v) { uint32_t l = 0; while ((1u << l) < v) ++l; return l; };
  auto al = [](uint64_t v, uint64_t a) { return (v + a - 1) / a * a; };
  uint32_t size_max_level = 0; while ((2u << size_max_level) <= std::max(w, h)) ++size_max_level;
  uint32_t base_page = (uint32_t)f.base_address & 0x1FFFF, mip_page = (uint32_t)f.mip_address & 0x1FFFF;
  bool packed = f.packed_mips && !is1d;
  uint32_t packed_level = packed ? (lg2c(std::min(w, h)) > 4 ? lg2c(std::min(w, h)) - 4 : 0) : 99;
  if (base_page && packed && packed_level == 0) mip_page = base_page;
  uint32_t min_l = 0, max_l = 0;
  if (mip_page) { min_l = std::min<uint32_t>(f.mip_min_level, size_max_level); max_l = std::max(std::min<uint32_t>(f.mip_max_level, size_max_level), min_l); }
  if (max_l) { if (min_l && base_page == mip_page) base_page = 0; if (!base_page) min_l = std::max(min_l, 1u); } else mip_page = 0;
  static const bool nomips = getenv("NX_NOMIPS") != nullptr;
  if (nomips && base_page) min_l = max_l = 0;
  if (!base_page && min_l == 0) { note("no base"); return nullptr; }
  static const bool old_minkey = getenv("NX_TEXMINKEY") != nullptr;  // previous behaviour: upload from min_l, min_l in the key
  const uint32_t first_l = old_minkey ? min_l : base_page ? 0 : 1;  // first stored level; min_l only selects the view
  auto packed_off = [&](uint32_t L, uint32_t& xb, uint32_t& yb) {
    xb = yb = 0;
    if (!packed) return;
    uint32_t lw = lg2c(w), lh = lg2c(h), ls = std::min(lw, lh);
    if (ls > 4 + L) return;
    uint32_t pb = ls > 4 ? ls - 4 : 0, pm = L - pb;
    bool wide = lw > std::max(lh, 1u);
    if (pm < 3) { if (wide) yb = 16u >> pm; else xb = 16u >> pm; }
    else if (wide) xb = (1u << (lw - pb)) >> (pm - 2); else yb = (1u << (lh - pb)) >> (pm - 2);
    xb /= B; yb /= B;
  };
  uint32_t lin_align = tiled ? 32u : std::max(256u / bpb, 32u);
  // Base level.
  uint32_t base_pitch = (uint32_t)al(((uint32_t(f.pitch) << 5) + B - 1) / B, 32);
  uint32_t base_zrows = is1d ? 1 : (uint32_t)al(((packed_level == 0 ? np2(h) : h) + B - 1) / B, 32);
  uint64_t base_slice = al((uint64_t)base_pitch * bpb * base_zrows, 4096);
  uint64_t base_bytes = base_page ? base_slice * faces : 0;
  // Stored mip levels (the packed tail is stored as level packed_level, or as "mip 0" when packed_level == 0).
  uint32_t mpitch[16] = {}, mzrows[16] = {}; uint64_t moff[16] = {}, mslice[16] = {}, mip_bytes = 0;
  if (mip_page) {
    uint32_t first = packed_level == 0 ? 0 : 1, last = std::min(max_l, packed_level);
    for (uint32_t L = first; L <= last && L < 16; ++L) {
      uint32_t pt = std::max(np2(w) >> L, 1u), rows = std::max(np2(h) >> L, 1u);
      mpitch[L] = (uint32_t)al((pt + B - 1) / B, lin_align); mzrows[L] = is1d ? 1 : (uint32_t)al((rows + B - 1) / B, 32);
      mslice[L] = al((uint64_t)mpitch[L] * bpb * mzrows[L], 4096); moff[L] = mip_bytes; mip_bytes += mslice[L] * faces;
    }
  }
  if (base_bytes > 64u * 1024 * 1024 || mip_bytes > 64u * 1024 * 1024) return nullptr;
  uint32_t mip_addr = mip_page << 12, base_addr = base_page << 12;
  uint64_t key = ((uint64_t)base << 24) ^ ((uint64_t)w << 40) ^ ((uint64_t)h << 52) ^ ((uint64_t)f.format << 8) ^ (tiled ? 0x80 : 0) ^ ((uint64_t)f.pitch << 1) ^ endian ^ (cube ? (1ull << 23) : 0)
               ^ ((uint64_t)mip_page << 29) ^ ((uint64_t)(first_l | (max_l << 4)) << 56) ^ (snorm_view ? (1ull << 22) : 0);
  size_t tc_n = tex_cache.size(); GuestTex& gt = tex_cache[key]; g_last_guest_tex = &gt; g_last_tex_rel = min_l - first_l; gt.used = g_frame; if (tex_cache.size() != tc_n) ++tex_gen;
  if (g_ev_tex_rec) g_ev_texs.push_back(&gt);
  gt.base = base_page ? base_addr & 0x1FFFFFFF : mip_addr & 0x1FFFFFFF; gt.extent = (uint32_t)(base_page ? base_bytes : mip_bytes);
  gt.mbase = mip_addr & 0x1FFFFFFF; gt.mextent = base_page ? (uint32_t)mip_bytes : 0;
  mex_site = 1; rwb_skip_bake = true; if (base_bytes) MexGuard(base_addr, (uint32_t)base_bytes);
  if (mip_bytes) MexGuard(mip_addr, (uint32_t)mip_bytes);
  rwb_skip_bake = false;
  // Cheap change detection, once per frame: strided sample hash, 256 samples every frame and 2048 every 8th frame (per
  // texture, staggered). The 2048-sample hash of every texture every frame was ~9% of the CP (a cache miss per sample).
  // NX_TEXFULLCHECK=1 = 2048 every frame.
  // Lightmap scratch: content = latest snapshot (see LmSnapFor), not live memory.
  std::shared_ptr<const LmSnap> lms = LmSnapFor(base_addr, base_bytes, mip_addr, mip_bytes); bool lms_up = false;
  if (lms) {
    if (gt.srv && gt.lm_seq == lms->seq) { gt.checked = g_frame; return GtView(gt, min_l - first_l); }
    const uint8_t* sb0 = base_bytes ? lms->bytes.data() + ((base_addr & 0x1FFFFFFF) - lms->lo) : nullptr;
    const uint8_t* sm0 = mip_bytes ? lms->bytes.data() + ((mip_addr & 0x1FFFFFFF) - lms->lo) : nullptr;
    uint64_t hs = (sb0 ? HashBytes(sb0, (size_t)base_bytes) : 0) * 31 ^ (sm0 ? HashBytes(sm0, (size_t)mip_bytes) : 0);
    gt.lm_seq = lms->seq; gt.checked = g_frame; gt.cpuw = 0;
    if (gt.srv && gt.lm_h == hs) { ++g_lmsnap_reuse; return GtView(gt, min_l - first_l); }
    gt.lm_h = hs; lms_up = true; ++g_lmsnap_up;
    bool memdiff = (sb0 && memcmp(sb0, Phys(base_addr), (size_t)base_bytes)) || (sm0 && memcmp(sm0, Phys(mip_addr), (size_t)mip_bytes));
    if (memdiff) { ++g_lmsnap_memdiff; static unsigned ln = 0; if (ln++ < 20) Log("nx: LMSNAP live scratch already rewritten, uploading the snapshot: %08X %ux%u fmt=%u snap=%u frame=%u", base_addr ? base_addr : mip_addr, w, h, (uint32_t)f.format, lms->seq, (unsigned)g_frame); }
  }
  if (!lms_up && gt.srv && gt.checked == g_frame) return GtView(gt, min_l - first_l);
  const bool cpuw_recheck = gt.cpuw; gt.cpuw = 0;
  gt.hb_addr = base_addr; gt.hb_bytes = base_bytes; gt.hm_addr = mip_addr; gt.hm_bytes = mip_bytes;
  auto sample_hash = [&](uint32_t samples) { return TexSampleHash(gt, samples); };
  static const bool full_check = getenv("NX_TEXFULLCHECK") != nullptr;
  gt.checked = g_frame;
  // Page tracker: memory unchanged since the protect that confirmed both hashes, and the hashes not changed since: the
  // checks below would find them equal and return the view, so return it without sampling. Textures whose checks passed
  // for 30 frames get protected (a write fault backs one off: 60/120/240 frames before the next protect).
  auto pages_clean = [&](uint32_t ep) { return (!base_bytes || PagesCleanSince(base_addr, (uint32_t)base_bytes, ep)) && (!mip_bytes || PagesCleanSince(mip_addr, (uint32_t)mip_bytes, ep)); };
  if (gt.pep) {
    if (!lms_up && gt.srv && gt.hash == gt.pep_h && gt.hash_c == gt.pep_hc && gt.hash_f == gt.pep_hf && pages_clean(gt.pep)) { ++vb_stats.pt_tex_hit; return GtView(gt, min_l - first_l); }
    gt.pep = 0; gt.stable = 0; if (gt.pflt < 3) ++gt.pflt;
  }
  const bool exact = TexExact(gt);  // hb/hm ranges set above
  auto stable_frame = [&] {
    if (!PagesEnabled() || full_check || ++gt.stable < (30u << gt.pflt) || !PtBudget()) return;
    gt.stable = 0;
    uint32_t e1 = base_bytes ? PagesProtect(base_addr, (uint32_t)base_bytes) : ~0u, e2 = mip_bytes ? PagesProtect(mip_addr, (uint32_t)mip_bytes) : ~0u;
    uint32_t ep = std::min(e1, e2);  // the earlier epoch: a write after either protect stamps a later one
    if (ep && ep != ~0u && sample_hash(256) == gt.hash_c && sample_hash(2048) == gt.hash && (!exact || TexFullHash(gt) == gt.hash_f)) {
      gt.pep = ep; gt.pep_h = gt.hash; gt.pep_hc = gt.hash_c; gt.pep_hf = gt.hash_f; ++vb_stats.pt_tex_new; }
  };
  // Sampled hashes unchanged: for exact textures confirm with the full hash (a miss is logged: TEXMISS).
  auto same_full = [&] {
    if (!exact) return true;
    uint64_t hf = TexFullHash(gt); if (hf == gt.hash_f) return true;
    ++vb_stats.tex_miss; static unsigned ln = 0;
    if (ln++ < 40) Log("nx: TEXMISS %08X %ux%u fmt=%u %llu+%llu bytes: sampled hash unchanged, content changed (mip %08X)", base_addr ? base_addr : mip_addr, w, h, (uint32_t)f.format,
                       (unsigned long long)base_bytes, (unsigned long long)mip_bytes, mip_addr);
    return false;
  };
  uint64_t hash_c = sample_hash(256);
  if (!lms_up && gt.srv && gt.hash_c == hash_c && !full_check && ((g_frame + (uint32_t)(key >> 12) * 5) & 7) && same_full()) { stable_frame(); return GtView(gt, min_l - first_l); }
  uint64_t hash = sample_hash(2048);
  bool coarse_changed = gt.hash_c != hash_c;
  if (!lms_up && gt.srv && !coarse_changed && gt.hash == hash && same_full()) { gt.hash_c = hash_c; stable_frame(); return GtView(gt, min_l - first_l); }
  gt.stable = 0;
  // Only CPU-side changes are deferred; textures invalidated by GPU writes (resolves, memexport) feed later GPU passes.
  if (!lms_up && gt.srv && (gt.hash || gt.hash_c) && TexDeferReupload(gt, base_bytes + mip_bytes)) return GtView(gt, min_l - first_l);
  const char up_why = !gt.srv ? 'N' : (gt.hash == 0 && gt.hash_c == 0) ? 'I' : 'C';  // new / invalidated by a GPU write / content changed
  if (cpuw_recheck && !lms_up) { ++g_cpuw_changed; static unsigned ln = 0; if (ln++ < 20) Log("nx: LMCPUW stale texture avoided %08X %ux%u fmt=%u (%c) frame=%u", base_addr ? base_addr : mip_addr, w, h, (uint32_t)f.format, up_why, (unsigned)g_frame); }
  gt.hash_c = hash_c; gt.hash = hash; gt.defer = 0;
  // About to read guest memory: pending bake write-backs into it must land first (then hash what is uploaded).
  if (GpuWritesPending()) { if (base_bytes) ResolveWbGuard(base_addr, (uint32_t)base_bytes); if (mip_bytes) ResolveWbGuard(mip_addr, (uint32_t)mip_bytes); gt.hash_c = sample_hash(256); gt.hash = sample_hash(2048); }
  gt.hash_f = exact ? TexFullHash(gt) : 0;
  struct UpTimer { uint64_t t0 = PerfNowUs(); ~UpTimer() { uint64_t dt = PerfNowUs() - t0; ++perf.tex_up; perf.tex_up_us += dt; tex_budget_us += dt; } } up_timer;
  if (tex_budget_frame != g_frame) { tex_budget_frame = g_frame; tex_budget_us = 0; }
  // Swap.
  auto swapped = [&](uint32_t addr, uint64_t bytes) { std::vector<uint32_t> v((size_t)(bytes / 4)); const uint32_t* src = (const uint32_t*)Phys(addr);
    ParallelRows((uint32_t)((v.size() + 4095) / 4096), v.size() / 16, [&](uint32_t b0, uint32_t b1) { size_t e = std::min(v.size(), (size_t)b1 * 4096); for (size_t i = (size_t)b0 * 4096; i < e; ++i) v[i] = Swap32(src[i], endian); });
    return v; };
  (void)swapped;  // blocks are endian-swapped while untiling (no full swapped copy of the texture memory)
  const uint8_t* raw_base = base_bytes ? Phys(base_addr) : nullptr; const uint8_t* raw_mip = mip_bytes ? Phys(mip_addr) : nullptr;
  if (lms_up) {  // lightmap scratch: untile from the snapshot
    if (base_bytes) raw_base = lms->bytes.data() + ((base_addr & 0x1FFFFFFF) - lms->lo);
    if (mip_bytes) raw_mip = lms->bytes.data() + ((mip_addr & 0x1FFFFFFF) - lms->lo); }
  uint32_t tw = std::max(w >> first_l, 1u), th = std::max(h >> first_l, 1u), levels = max_l - first_l + 1;
  bool decode = B == 4 && (fi.convert == 4 || (tw & 3) || (th & 3));
  if (fi.convert == 4 || fi.convert == 5) fi.convert = 0;  // 4: copy blocks as-is, decode below; 5: scalar float, copied
  uint32_t out_bpb = fi.convert ? 4 : bpb;
  std::vector<std::vector<uint8_t>> lvl(levels * faces);
  std::vector<D3D11_SUBRESOURCE_DATA> sd(levels * faces);
  D3D11_TEXTURE2D_DESC td{}; td.Width = tw; td.Height = th; td.MipLevels = levels; td.ArraySize = faces; td.Format = fi.dxgi; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (cube) td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
  gt.patchable = tiled && (B == 1 || B == 4) && !fi.convert && !decode && faces == 1 && fi.bpb_log2 >= 2 && levels <= 16;
  gt.vmode = ((B == 1 || B == 4) && !fi.convert && !decode && faces == 1 && levels <= 16) ? (tiled ? 1 : 2) : 0;
  gt.block = B; gt.nlev = levels; gt.endian = endian; gt.bpb_log2 = fi.bpb_log2;
  for (uint32_t L = first_l; L <= max_l; ++L) {
    uint32_t wl = std::max(w >> L, 1u), hl = std::max(h >> L, 1u), bw = (wl + B - 1) / B, bh = (hl + B - 1) / B, ox = 0, oy = 0;
    const uint8_t* sb; uint32_t pitch_blocks; uint64_t slice, avail;
    if (L == 0) { sb = raw_base; pitch_blocks = base_pitch; slice = base_slice; avail = base_bytes; if (packed_level == 0) packed_off(0, ox, oy); }
    else {
      uint32_t st = std::min(L, packed_level); if (packed_level == 0) st = 0; if (st >= 16) st = 15;
      sb = raw_mip + moff[st]; pitch_blocks = mpitch[st]; slice = mslice[st]; avail = mip_bytes - moff[st];
      if (L >= packed_level) packed_off(L, ox, oy);
    }
    if (L - first_l < 16) gt.lay[L - first_l] = {(uint32_t)(((L == 0 ? base_addr : mip_addr) + (uint32_t)(sb - (L == 0 ? raw_base : raw_mip))) & 0x1FFFFFFF), pitch_blocks,
                                                 (uint32_t)std::min<uint64_t>(avail, 0xFFFFFFFFu), ox, oy, bw, bh, (uint32_t)std::min<uint64_t>(std::min<uint64_t>(slice * faces, avail), 0xFFFFFFFFu), wl, hl};
    for (uint32_t face = 0; face < faces; ++face) {
      std::vector<uint8_t> out((size_t)bw * bh * out_bpb);
      auto rows = [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) for (uint32_t x = 0; x < bw; ++x) {
        uint64_t off = (uint64_t)face * slice + (tiled ? (uint64_t)TiledOffset2D(x + ox, y + oy, pitch_blocks, fi.bpb_log2) : ((uint64_t)(y + oy) * pitch_blocks + x + ox) << fi.bpb_log2);
        uint8_t* d = &out[((size_t)y * bw + x) * out_bpb];
        if (off + bpb > avail) { memset(d, 0, out_bpb); continue; }
        uint8_t blk[16]; const uint8_t* s = sb + off;
        if (endian & 3) {  // as the 32-bit word swap of the whole texture memory
          if (bpb >= 4) { for (uint32_t i = 0; i < bpb; i += 4) { uint32_t wv; memcpy(&wv, s + i, 4); wv = Swap32(wv, endian); memcpy(blk + i, &wv, 4); } }
          else { uint32_t wv; memcpy(&wv, sb + (off & ~3ull), 4); wv = Swap32(wv, endian); memcpy(blk, (const uint8_t*)&wv + (off & 3), bpb); }
          s = blk;
        }
        if (!fi.convert) { memcpy(d, s, bpb); continue; }
        uint16_t v; memcpy(&v, s, 2);
        uint32_t r, g, b, a;
        if (fi.convert == 1) { a = (v >> 15) ? 255 : 0; r = ((v >> 10) & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = (v & 31) * 255 / 31; }
        else if (fi.convert == 2) { r = ((v >> 12) & 15) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; }
        else { r = ((v >> 11) & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; a = 255; }
        d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; d[3] = (uint8_t)a;
      }
      };
      ParallelRows(bh, (size_t)bw * bh, rows);  // streaming loads: large levels decoded on 8 threads
      uint32_t sub = face * levels + (L - first_l);
      if (face == 0 && L == min_l) { if (!fi.convert && B == 1 && (out_bpb == 1 || out_bpb == 4) && out.size() <= 262144) { gt.cpu0 = out; gt.cpu_rel = L - first_l; gt.cpu_w = bw; gt.cpu_h = bh; gt.cpu_bpb = out_bpb; gt.cpu_snorm = snorm_view; gt.cpu_fmt = fi.dxgi; } else { gt.cpu0.clear(); gt.cpu_bpb = 0; } }
      static const uint32_t dump_addr = getenv("NX_DUMPTEX") ? strtoul(getenv("NX_DUMPTEX"), nullptr, 16) : 0;
      if (dump_addr && dump_addr == (base & 0x1FFFFFFF) && face == 0) {  // debug: write this level as BMP (RGBA via decode)
        std::vector<uint8_t> rgba; uint32_t cpp = 4;
        if (B == 4) DecodeBlocks(f.format, out.data(), bw, bh, wl, hl, rgba, cpp); else { rgba = out; cpp = out_bpb; }
        uint32_t ow = (wl + 3) & ~3u; std::vector<uint8_t> bgr((size_t)ow * hl * 3, 0);
        for (uint32_t y = 0; y < hl; ++y) for (uint32_t x = 0; x < wl; ++x) { const uint8_t* q = &rgba[((size_t)y * wl + x) * cpp]; uint8_t* d = &bgr[((size_t)(hl - 1 - y) * ow + x) * 3];
          d[0] = q[cpp > 2 ? 2 : 0]; d[1] = q[cpp > 1 ? 1 : 0]; d[2] = q[0]; }
        char nm[64]; snprintf(nm, sizeof nm, "texdump_%08X_L%u.bmp", dump_addr, L);
        FILE* fp = fopen(nm, "wb"); uint32_t sz = 54 + (uint32_t)bgr.size(), off = 54, bi = 40; uint16_t pl = 1, bp = 24; uint8_t hdr[54] = {'B', 'M'};
        memcpy(hdr + 2, &sz, 4); memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &ow, 4); memcpy(hdr + 22, &hl, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
        if (fp) { fwrite(hdr, 1, 54, fp); fwrite(bgr.data(), 1, bgr.size(), fp); fclose(fp); }
      }
      if (decode) { uint32_t cpp = 4; td.Format = DecodeBlocks(f.format, out.data(), bw, bh, wl, hl, lvl[sub], cpp); sd[sub] = {lvl[sub].data(), wl * cpp, 0}; }
      else { lvl[sub] = std::move(out); sd[sub] = {lvl[sub].data(), bw * out_bpb, 0}; }
    }
  }
  gt.tex.Reset(); gt.srv.Reset(); for (auto& v : gt.views) v.Reset(); gt.up_seq = g_bake_seq;
  if (FAILED(device->CreateTexture2D(&td, sd.data(), &gt.tex)) || FAILED(device->CreateShaderResourceView(gt.tex.Get(), nullptr, &gt.srv))) return nullptr;
  {
    TexUpRec r{base_addr ? base_addr : mip_addr, w, h, (uint32_t)f.format, levels, (uint32_t)((base_bytes + mip_bytes) >> 10), (uint32_t)(PerfNowUs() - up_timer.t0), up_why};
    if (tex_up_recs.size() < 6) tex_up_recs.push_back(r);
    else { auto m = std::min_element(tex_up_recs.begin(), tex_up_recs.end(), [](const TexUpRec& a, const TexUpRec& b) { return a.us < b.us; }); if (m->us < r.us) *m = r; }
  }
  static unsigned logged = 0;
  if (logged++ < 40) Log("nx: texture upload idx=%u addr=%08X mips=%08X %ux%u L%u-%u fmt=%u tiled=%d endian=%u pitch=%u swz=%03X", idx, base, mip_addr, w, h, min_l, max_l, (uint32_t)f.format, tiled, endian, (uint32_t)f.pitch, (uint32_t)f.swizzle);
  return GtView(gt, min_l - first_l);
}
}  // namespace
void GpuTexNoteCpuWrite(uint32_t phys, uint32_t len) { TexNoteCpuWriteImpl(phys, len); }
void GpuLmSnapshot(uint32_t phys, uint32_t len) { LmSnapshotImpl(phys, len); }  // lightmap_stream_sync.cpp (main thread)  // lightmap_stream_sync.cpp (guest thread)

// Display gamma ramp (DC_LUT_*), same semantics as Xenia CommandProcessor::WriteRegister. Defaults are Xenia's linear
// ramps; D3D SetGammaRamp/SetPWLGamma overwrite them. Applied in GraphicsPresent (PWL for a 2_10_10_10 frontbuffer,
// 256-entry table for 8_8_8_8). gamma_ramp[0..255] = DC_LUT_30_COLOR, [256 + i*3 + c] = DC_LUT_PWL_DATA.
static uint32_t gamma_ramp[256 + 128 * 3];
static uint32_t gamma_component = 0;
static bool gamma_dirty = true, gamma_written = false;
static const bool gamma_init = [] {
  for (uint32_t i = 0; i < 256; ++i) { uint32_t v = i * 0x3FF / 0xFF; gamma_ramp[i] = v | (v << 10) | (v << 20); }
  for (uint32_t i = 0; i < 128; ++i) for (uint32_t c = 0; c < 3; ++c)
    gamma_ramp[256 + i * 3 + c] = ((i * 0xFFFF / 0x7F) & ~0x3Fu) | ((i < 0x7F ? 0x200u : 0u) << 16);
  return true;
}();
static void GammaRegister(uint32_t index, uint32_t value) {
  enum : uint32_t { RW_MODE = 0x1921, RW_INDEX = 0x1922, SEQ_COLOR = 0x1923, PWL_DATA = 0x1924, COLOR30 = 0x1925, WRITE_EN = 0x1927 };
  uint32_t& rw = registers[RW_INDEX]; uint32_t en = registers[WRITE_EN];
  switch (index) {
    case RW_INDEX: gamma_component = 0; break;
    case SEQ_COLOR: {
      uint32_t idx = rw & 0xFF;
      if (en & (1u << (2 - gamma_component))) {
        uint32_t v = (value & 0xFFFF) >> 6, shift = (2 - gamma_component) * 10;  // R, G, B order; red in bits 20:29
        gamma_ramp[idx] = (gamma_ramp[idx] & ~(0x3FFu << shift)) | (v << shift); gamma_dirty = gamma_written = true;
      }
      if (++gamma_component >= 3) { gamma_component = 0; rw = (rw & ~0xFFu) | ((idx + 1) & 0xFF); }
    } break;
    case PWL_DATA: {
      uint32_t idx = rw & 0x7F;
      if (en & (1u << (2 - gamma_component))) { gamma_ramp[256 + idx * 3 + gamma_component] = value & ~0x003F003Fu; gamma_dirty = gamma_written = true; }
      if (++gamma_component >= 3) { gamma_component = 0; rw = (rw & ~0x7Fu) | ((idx + 1) & 0x7F); }
    } break;
    case COLOR30: {
      uint32_t idx = rw & 0xFF, m = en & 7, keep = 0;
      if (!(m & 1)) keep |= 0x3FFu; if (!(m & 2)) keep |= 0x3FFu << 10; if (!(m & 4)) keep |= 0x3FFu << 20;
      if (m) { gamma_ramp[idx] = (gamma_ramp[idx] & keep) | (value & 0x3FFFFFFFu & ~keep); gamma_dirty = gamma_written = true; }
      gamma_component = 0; rw = (rw & ~0xFFu) | ((idx + 1) & 0xFF);
    } break;
  }
  (void)RW_MODE;
}
// Type-0 packet of float constants [first, first + n) within 0x4000..0x47FF (big-endian words): same effect as
// GraphicsRegister per register (store + bank generation bump on change), without the per-register call.
void GraphicsConstBlockBE(uint32_t first, const uint32_t* be, uint32_t n) {
  uint32_t diff[2] = {0, 0};
  for (uint32_t k = 0; k < n; ++k) {
    uint32_t idx = first + k, v = __builtin_bswap32(be[k]);
    diff[idx >= 0x4400] |= registers[idx] ^ v; registers[idx] = v;
  }
  if (diff[0]) ++const_gen[0];
  if (diff[1]) ++const_gen[1];
}
void GraphicsRegister(uint32_t index, uint32_t value) {
  if (index < registers.size()) {
    if (index >= 0x4000 && index < 0x4928 && registers[index] != value) ++const_gen[index < 0x4400 ? 0 : index < 0x4800 ? 1 : 2];
    registers[index] = value;
  }
  if (index >= 0x1922 && index <= 0x1925) GammaRegister(index, value);
}
void GraphicsShader(uint32_t stage, const uint32_t* words, uint32_t count) {
  if (stage > 1 || !count || count > 0x10000) return;
  // ~2400 shader loads per frame in heavy scenes: a CRC of the raw words maps to the (serial FNV) shader id once known.
  static std::unordered_map<uint64_t, uint64_t> load_memo;
  uint64_t crc = HashBytes((const uint8_t*)words, (size_t)count * 4) ^ ((uint64_t)stage << 63);
  if (auto m = load_memo.find(crc); m != load_memo.end()) { shaders[stage] = m->second; return; }
  struct MemoAdd { uint64_t k; uint32_t st; ~MemoAdd() { if (load_memo.size() < 65536) load_memo[k] = shaders[st]; } } memo_add{crc, stage};
  uint64_t hash = 14695981039346656037ull;
  std::vector<uint32_t> code(count);
  for (uint32_t i = 0; i < count; ++i) {
    code[i] = __builtin_bswap32(words[i]); hash ^= code[i]; hash *= 1099511628211ull;
  }
  shaders[stage] = hash;
  auto it = shader_cache.find(hash);
  if (it == shader_cache.end()) {
    ShaderEntry& e = shader_cache[hash]; e.code = code;
    if (PrefetchEnabled()) e.job = QueueShaderPrep(hash, stage == 1, code);
  }
  if (saved_shaders.insert(hash).second) {
    char name[64]; snprintf(name, sizeof name, "%s_%016llx.bin", stage ? "ps" : "vs", (unsigned long long)hash);
    std::ofstream file(CaptureDirectory() / name, std::ios::binary);
    file.write((char*)code.data(), code.size() * 4);
    // Remembered for the startup precompile (shader_cache\guest), independent of the capture folder.
    std::filesystem::path g = GuestShaderDir() / name;
    if (!std::filesystem::exists(g)) { std::ofstream gf(g, std::ios::binary); gf.write((char*)code.data(), code.size() * 4); }
    Log("nx: shader stage=%u hash=%016llX words=%u", stage, (unsigned long long)hash, count);
  }
}

// Startup precompile, as PC games do: every guest shader seen in earlier runs (shader_cache\guest, seeded once from
// gpu-capture) is translated and compiled on all cores before the game starts, with a progress bar in the window.
// Results go to the disk cache and stay in shader_cache, so the game never waits on FXC for a known shader.
// NX_NOPRECOMPILE=1 skips it.
void GraphicsPrecompileShaders(bool (*pump)(), void (*status)(const wchar_t*)) {
  if (getenv("NX_NOPRECOMPILE") || getenv("NX_NOSHADERCACHE") || !PrefetchEnabled() || !InitDevice()) return;
  ULONGLONG t0 = GetTickCount64();
  std::error_code ec;
  auto is_shader = [](const std::string& n) { return n.size() == 23 && (n.rfind("vs_", 0) == 0 || n.rfind("ps_", 0) == 0) && n.substr(19) == ".bin"; };
  if (std::filesystem::exists(CaptureDirectory()))
    for (auto& f : std::filesystem::directory_iterator(CaptureDirectory(), ec))
      if (is_shader(f.path().filename().string()) && !std::filesystem::exists(GuestShaderDir() / f.path().filename()))
        std::filesystem::copy_file(f.path(), GuestShaderDir() / f.path().filename(), ec);
  std::vector<std::shared_ptr<ShaderJob>> jobs;
  for (auto& f : std::filesystem::directory_iterator(GuestShaderDir(), ec)) {
    std::string n = f.path().filename().string();
    if (!is_shader(n)) continue;
    std::ifstream in(f.path(), std::ios::binary); std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
    if (b.empty() || b.size() % 4) continue;
    auto j = std::make_shared<ShaderJob>(); j->pixel = n[0] == 'p'; j->code.resize(b.size() / 4); memcpy(j->code.data(), b.data(), b.size());
    uint64_t h = 14695981039346656037ull; for (uint32_t w : j->code) { h ^= w; h *= 1099511628211ull; }
    j->hash = h;
    if (shader_cache.count(h)) continue;
    jobs.push_back(j);
  }
  if (jobs.empty()) return;
  std::atomic<size_t> next{0}, done{0};
  unsigned nt = std::max(2u, std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 2u);
  std::vector<std::thread> th;
  for (unsigned i = 0; i < nt; ++i) th.emplace_back([&] {
    for (size_t k; (k = next++) < jobs.size();) { int e = 0; if (jobs[k]->state.compare_exchange_strong(e, 1)) jobs[k]->Run(); ++done; }
  });
  // Progress screen: dark background, bar (copied from two solid textures), text drawn with GDI over the blt-model swapchain.
  ComPtr<ID3D11Texture2D> bar_bg, bar_fg;
  auto solid = [&](uint32_t rgba, ComPtr<ID3D11Texture2D>& t) {
    std::vector<uint32_t> px(1000 * 20, rgba);
    D3D11_TEXTURE2D_DESC d{}; d.Width = 1000; d.Height = 20; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{px.data(), 1000 * 4, 0}; device->CreateTexture2D(&d, &sd, &t);
  };
  solid(0xFF3A3A3A, bar_bg); solid(0xFF3CB4E6, bar_fg);  // ABGR in memory: gray, warm gold
  HFONT font = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  bool shown = false, quit = false;
  while (done < jobs.size()) {
    if (pump && !pump()) { quit = true; break; }
    size_t d = done;
    if (GetTickCount64() - t0 > 300) {
      shown = true;
      wchar_t text[128]; swprintf(text, 128, L"Compilando shaders: %zu / %zu", d, jobs.size());
      if (status) status(text);
      float bg[4] = {0.03f, 0.03f, 0.04f, 1}; context->ClearRenderTargetView(target.Get(), bg);
      if (bar_bg && bar_fg) {
        D3D11_BOX all{0, 0, 0, 1000, 20, 1}; context->CopySubresourceRegion(backbuffer.Get(), 0, 140, 400, 0, bar_bg.Get(), 0, &all);
        UINT w = (UINT)(1000 * d / jobs.size());
        if (w) { D3D11_BOX part{0, 0, 0, w, 20, 1}; context->CopySubresourceRegion(backbuffer.Get(), 0, 140, 400, 0, bar_fg.Get(), 0, &part); }
      }
      swapchain->Present(1, 0);
      HWND hwnd = (HWND)WindowHandle();
      if (HDC dc = GetDC(hwnd)) {
        RECT rc; GetClientRect(hwnd, &rc); rc.top = rc.bottom * 300 / 720; rc.bottom = rc.bottom * 390 / 720;
        HGDIOBJ old = SelectObject(dc, font); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(235, 235, 235));
        DrawTextW(dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old); ReleaseDC(hwnd, dc);
      }
    }
    Sleep(30);
  }
  for (auto& t : th) t.join();
  if (quit) ExitProcess(0);
  size_t ok = 0;
  for (auto& j : jobs) {
    ok += j->prep.blob != nullptr;
    ShaderEntry& e = shader_cache[j->hash]; e.code = j->code; e.job = j;  // GetShader picks the finished job up
  }
  DeleteObject(font);
  if (status) status(nullptr);
  if (shown) { float black[4] = {0, 0, 0, 1}; context->ClearRenderTargetView(target.Get(), black); swapchain->Present(0, 0); }
  Log("nx: precompiled %zu guest shaders (%zu ok) in %llu ms", jobs.size(), ok, (unsigned long long)(GetTickCount64() - t0));
}

static float Float20e4To32(uint32_t f24) {
  f24 &= 0xFFFFFF; if (!f24) return 0.0f;
  uint32_t mant = f24 & 0xFFFFF, exp = f24 >> 20;
  if (!exp) { uint32_t lz = __builtin_clz(mant) - 11; exp = (uint32_t)(1 - (int32_t)lz); mant = (mant << lz) & 0xFFFFF; }
  uint32_t u = ((exp + 112) << 23) | (mant << 3); float f; memcpy(&f, &u, 4); return f;
}

// Resolve rectangle, as the SDK's GetResolveInfo: bounding box of the 3 rect-list vertices clamped to the window scissor.
static void ResolveRegion(int& x0, int& y0, int& x1, int& y1) {
  uint32_t tl = registers[kPA_SC_WINDOW_SCISSOR_TL], br = registers[kPA_SC_WINDOW_SCISSOR_BR], wo = registers[0x2080];
  int32_t wx = ((int32_t)(wo << 17)) >> 17, wy = ((int32_t)((wo >> 16) << 17)) >> 17;
  int32_t sx0 = tl & 0x3FFF, sy0 = (tl >> 16) & 0x3FFF, sx1 = br & 0x3FFF, sy1 = (br >> 16) & 0x3FFF;
  if (!(tl >> 31)) { sx0 += wx; sy0 += wy; sx1 += wx; sy1 += wy; }
  sx0 = std::max(sx0, 0); sy0 = std::max(sy0, 0);
  uint32_t d0 = registers[0x4800], d1 = registers[0x4801];
  x0 = sx0; y0 = sy0; x1 = sx1; y1 = sy1;
  if ((d0 & 3) == 3 && ((d1 >> 2) & 0xFFFFFF) == 6) {
    const uint32_t* g = (const uint32_t*)Phys((d0 >> 2) << 2);
    float v[6]; for (int i = 0; i < 6; ++i) { uint32_t u = Swap32(g[i], d1 & 3); memcpy(&v[i], &u, 4); }
    auto fx = [](float f) { return (int32_t)(floorf(f * 256.f + 0.5f)); };
    int32_t ax = std::min({fx(v[0]), fx(v[2]), fx(v[4])}), ay = std::min({fx(v[1]), fx(v[3]), fx(v[5])});
    int32_t bx = std::max({fx(v[0]), fx(v[2]), fx(v[4])}), by = std::max({fx(v[1]), fx(v[3]), fx(v[5])});
    ax = (ax + 127) >> 8; ay = (ay + 127) >> 8; bx = (bx + 127) >> 8; by = (by + 127) >> 8;
    if ((registers[kPA_SU_SC_MODE_CNTL] >> 16) & 1) { ax += wx; ay += wy; bx += wx; by += wy; }
    x0 = std::clamp(ax, sx0, sx1); y0 = std::clamp(ay, sy0, sy1); x1 = std::clamp(bx, sx0, sx1); y1 = std::clamp(by, sy0, sy1);
  }
  x0 &= ~7; y0 &= ~7; x1 = (x1 + 7) & ~7; y1 = (y1 + 7) & ~7;
  int32_t pitch = (registers[kRB_SURFACE_INFO] & 0x3FFF) & ~7;
  if (pitch > 0) { x1 = std::min(x1, pitch); x0 = std::min(x0, pitch); }
  x1 = std::min(x1, (int)kRtW); y1 = std::min(y1, (int)kRtH);
}

static uint64_t trace_frame = ~0ull;
static void ResolveDepth(int x0, int y0, int w, int h, uint32_t dest) {
  const float S = CurScale();
  DepthTexture& dp = ScaledDepth(registers[kRB_DEPTH_INFO] & 0xFFF, S);
  if (!dp.srv) return;
  HostTexture& dst = GetTexture(resolved, dest, w, h, DXGI_FORMAT_R32_FLOAT); dst.rs = 1;
  resolve_seq[dest & 0x1FFFFFFF] = ++resolve_counter;
  if (!dst.rtv) return;
  static ComPtr<ID3D11VertexShader> vs; static ComPtr<ID3D11PixelShader> ps; static ComPtr<ID3D11Buffer> cb; static ComPtr<ID3D11RasterizerState> rs;
  if (!vs) {
    ComPtr<ID3DBlob> b;
    if (!Compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }", "vs_5_0", "depthres_vs", b)) return;
    device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    if (!Compile("Texture2D<float> t : register(t0); cbuffer C : register(b0) { int2 o; float mul; }; float main(float4 p : SV_Position) : SV_Target0 { return t.Load(int3(int2(max(ceil((floor(p.xy) + o + 0.5) * mul - 1.0), 0)), 0)); }", "ps_5_0", "depthres_ps", b)) return;
    device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&bd, nullptr, &cb);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; device->CreateRasterizerState(&rd, &rs);
  }
  if (!vs || !ps || !cb) return;
  { D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return; int32_t o[4] = {x0, y0, 0, 0}; memcpy(&o[2], &S, 4); memcpy(m.pData, o, 16); context->Unmap(cb.Get(), 0); }
  BindShadowInvalidate(); ID3D11RenderTargetView* rtv = dst.rtv.Get(); context->OMSetRenderTargets(1, &rtv, nullptr);
  context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); context->OMSetDepthStencilState(nullptr, 0); context->RSSetState(rs.Get());
  D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1}; context->RSSetViewports(1, &vp);
  context->IASetInputLayout(nullptr); context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->GSSetShader(nullptr, nullptr, 0); context->VSSetShader(vs.Get(), nullptr, 0); context->PSSetShader(ps.Get(), nullptr, 0);
  BindShadowInvalidate(); ID3D11ShaderResourceView* sv = dp.srv.Get(); context->PSSetShaderResources(0, 1, &sv);
  ID3D11Buffer* c = cb.Get(); context->PSSetConstantBuffers(0, 1, &c);
  context->Draw(3, 0);
  ID3D11ShaderResourceView* nsv = nullptr; context->PSSetShaderResources(0, 1, &nsv);
}

// Resolve with RB_COPY_DEST_INFO.copy_dest_swap: red and blue are exchanged in the destination (Xenia resolve.xesli).
// The game's fetch swizzle (e.g. 0x60A) swaps them back when sampling.
static std::set<uint32_t> swapped_resolves;
// Also applies copy_dest_exp_bias and the unorm packing of 8/10-bit destinations (saturate + quantize), as Xenia packs.
// pack: 0 none, 1 = 8-bit unorm, 2 = 10:10:10:2 unorm.
namespace {
// Format of the data last written to each EDRAM base (RB_COLOR_INFO cfmt). The host proxy is FP16 for every format, so a
// resolve that reads the tiles in a different 32bpp format must reinterpret the bits, as the console (and Xenia) do.
static std::map<uint32_t, uint32_t> edram_content_cfmt;
// f7e3: source tiles hold 2_10_10_10_FLOAT (7e3) data read as 2_10_10_10 unorm -> each RGB value becomes its 7e3 bit
// pattern / 1023 (Xenia's Float32To7e3: clamp to [0, 31.875], round to nearest even).
// mul == 1: x0/y0 are host texels of rt. mul != 1: x0/y0 are guest pixels and rt is at scale mul (one sample per pixel).
static void ResolveColorConvert(HostTexture& rt, int x0, int y0, int w, int h, HostTexture& dst, bool swap, int pack, float scale, bool single_alpha, bool f7e3 = false, float mul = 1.f) {
  static ComPtr<ID3D11VertexShader> vs; static ComPtr<ID3D11PixelShader> ps; static ComPtr<ID3D11Buffer> cb; static ComPtr<ID3D11RasterizerState> rs;
  if (!vs) {
    ComPtr<ID3DBlob> b;
    if (!Compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }", "vs_5_0", "swapres_vs", b)) return;
    device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    if (!Compile("Texture2D<float4> t : register(t0); cbuffer C : register(b0) { int2 o; int sw; int pk; float sc; int f7; float mul; }; "
                 "uint To7e3(float x) { x = min(max(x, 0.0), 31.875); uint u = asuint(x), b; if (u < 0x3E800000u) b = ((u & 0x7FFFFFu) | 0x800000u) >> min(125u - (u >> 23), 24u); else b = u + 0xC2000000u; return ((b + 0x7FFFu + ((b >> 16) & 1u)) >> 16) & 0x3FFu; } "
                 "float4 main(float4 p : SV_Position) : SV_Target0 { float4 v = t.Load(int3(int2(max(ceil((floor(p.xy) + o + 0.5) * mul - 1.0), 0)), 0)); if (f7) v = float4(To7e3(v.r) / 1023.0, To7e3(v.g) / 1023.0, To7e3(v.b) / 1023.0, round(saturate(v.a) * 3.0) / 3.0); v *= sc; if (sw == 2) v = v.aaaa; else if (sw) v = v.bgra; if (pk == 1) v = round(saturate(v) * 255.0) / 255.0; else if (pk == 2) v = round(saturate(v) * float4(1023, 1023, 1023, 3)) / float4(1023, 1023, 1023, 3); return v; }", "ps_5_0", "convres_ps", b)) return;
    device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&bd, nullptr, &cb);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; device->CreateRasterizerState(&rd, &rs);
  }
  if (!vs || !ps || !cb || !rt.srv || !dst.rtv) return;
  { D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return; int32_t o[8] = {x0, y0, swap ? (single_alpha ? 2 : 1) : 0, pack, 0, f7e3 ? 1 : 0, 0, 0}; memcpy(&o[4], &scale, 4); memcpy(&o[6], &mul, 4); memcpy(m.pData, o, 32); context->Unmap(cb.Get(), 0); }
  context->OMSetRenderTargets(0, nullptr, nullptr);
  BindShadowInvalidate(); ID3D11RenderTargetView* rtv = dst.rtv.Get(); context->OMSetRenderTargets(1, &rtv, nullptr);
  context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); context->OMSetDepthStencilState(nullptr, 0); context->RSSetState(rs.Get());
  D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1}; context->RSSetViewports(1, &vp);
  context->IASetInputLayout(nullptr); context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->GSSetShader(nullptr, nullptr, 0); context->VSSetShader(vs.Get(), nullptr, 0); context->PSSetShader(ps.Get(), nullptr, 0);
  ID3D11ShaderResourceView* sv = rt.srv.Get(); context->PSSetShaderResources(0, 1, &sv);
  ID3D11Buffer* c = cb.Get(); context->PSSetConstantBuffers(0, 1, &c);
  context->Draw(3, 0);
  ID3D11ShaderResourceView* nsv = nullptr; context->PSSetShaderResources(0, 1, &nsv);
}
}  // namespace


// Writes a resolved texture back to guest memory in the destination format (tiled, endian-swapped), as the console's
// resolve does. Only small float resolves: the game's CPU reads the luminance result for auto-exposure (PS c20.w ramps
// to its 16.0 cap when it reads zeros). Larger resolves stay GPU-only (sampled from `resolved`).
// Deferred (as memexport): the copy is queued and read back at the next point where the guest can observe GPU progress
// (GraphicsMexPublish: fence, interrupt, swap, CP idle) or when a later GPU command reads the range on the CPU side
// (ResolveWbGuard). A synchronous readback per resolve drained the GPU queue ~10% of the CP time in heavy scenes.
// NX_RESOLVEWBSYNC=1 = old synchronous behaviour.
// The small resolves of a frame are copied into one staging atlas (shelf-packed) and read back with one Map once the
// frame is over and the GPU finished it (event query polled every 64 calls; forced after 3 frames).
struct WbStage { ComPtr<ID3D11Texture2D> tex; uint32_t frame = 0, x = 0, y = 0, shelf = 0; bool closed = false, ready = false; ComPtr<ID3D11Query> done; };
constexpr uint32_t kWbAtlasW = 2048, kWbAtlasH = 1024;
struct ResolveWb { std::shared_ptr<WbStage> st; uint32_t ax, ay, dest, w, h, dinfo, pitch, frame; bool bake = false; uint64_t seq = 0; uint32_t span = 0; };  // span: exact bytes a bake wrote (BakeResolveGpu maxoff)
static std::deque<ResolveWb> resolve_wb;
static bool TexPatchResolve(GuestTex& gt, uint32_t dest, int w, int h, uint32_t pitch);
// Pending write-back destinations counted per 64 KB granule (all / non-bake): ResolveWbGuard runs for every vertex fetch
// and texture lookup (~3000 + textures per frame in the cave) and scanned every queued entry (~50 bakes per frame,
// kept up to 3 frames) each time. The granule check answers "nothing pending here" without the scan.
static uint16_t rwb_gran_all[0x2000], rwb_gran_nb[0x2000];
static uint64_t rwb_flush_n = 0, rwb_flush_us = 0;  // PERF4: blocking write-back flushes forced by a reader
static uint32_t RwbBytes(const ResolveWb& r) { return r.pitch * ((r.h + 31) & ~31u) * (((r.dinfo >> 7) & 63) == 36 ? 4 : 8) + 4096; }
static void RwbCount(const ResolveWb& r, int d) {
  uint32_t lo = r.dest & 0x1FFFFFFF; uint64_t hi = (uint64_t)lo + RwbBytes(r);
  uint32_t g1 = (uint32_t)std::min<uint64_t>((hi - 1) >> 16, 0x1FFF);
  for (uint32_t g = lo >> 16; g <= g1; ++g) { rwb_gran_all[g] = (uint16_t)(rwb_gran_all[g] + d); if (!r.bake) rwb_gran_nb[g] = (uint16_t)(rwb_gran_nb[g] + d); }
}
static std::vector<std::shared_ptr<WbStage>> wb_stage_pool; static std::shared_ptr<WbStage> wb_stage_cur;
static void WbStageClose() { if (wb_stage_cur) { wb_stage_cur->closed = true; wb_stage_cur->done = GpuEventMark(); wb_stage_cur.reset(); } }
// Half -> float as the write-back always did (denormals scaled, exponent 31 = 65504, no inf/NaN), as a 64K table built
// with that same expression: bit-identical results without an exp2f per texel.
static float WbH2fExact(uint16_t hv) { uint32_t e = (hv >> 10) & 31, mn = hv & 1023; float v = e == 0 ? mn / 1024.f * 6.1035e-5f : (e == 31 ? 65504.f : (1.f + mn / 1024.f) * exp2f((float)e - 15.f)); return (hv >> 15) ? -v : v; }
static const uint32_t* WbH2fTable() {
  static const std::vector<uint32_t> t = [] { std::vector<uint32_t> v(65536); for (uint32_t i = 0; i < 65536; ++i) { float f = WbH2fExact((uint16_t)i); memcpy(&v[i], &f, 4); } return v; }();
  return t.data();
}
static void ResolveWbFinish(ResolveWb& r, const D3D11_MAPPED_SUBRESOURCE& m) {
  int w = (int)r.w, h = (int)r.h; uint32_t dest = r.dest, dfmt = (r.dinfo >> 7) & 63, endian = r.dinfo & 7, pitch = r.pitch;
  uint32_t bpp = dfmt == 36 ? 4 : 8;
  uint8_t* out = (uint8_t*)Phys(dest);
  // Write-protected pages in the destination (page tracker): unprotect the whole extent at once rather than take a
  // write fault per 4 KB page (~900 for a 720p surface). Tiled 2D: within 32-aligned pitch x 32-aligned rows.
  if (w > 0 && h > 0) PagesInvalidate(dest, (uint32_t)std::min<uint64_t>((uint64_t)((pitch + 31) & ~31u) * ((h + 31) & ~31u) * bpp, 0x20000000ull));
  const uint32_t* h2f = WbH2fTable();  // (rows in parallel measured slower: the loop is memory bound, tools/rwb_test.cpp)
  // TiledOffset2D(x, y) = (32x32 macro tile index << (bpb_log2 + 10)) + TiledOffset2D(x & 31, y & 31): the in-tile part
  // from a table instead of the full formula per pixel (ResolveWbFinish was 4% of the CP thread, sprof2).
  const uint32_t bl = bpp == 4 ? 2 : 3, ptiles = ((pitch + 31) & ~31u) >> 5;
  static uint32_t tile_off[2][32 * 32]; static bool tile_init = false;
  if (!tile_init) { for (uint32_t k = 0; k < 2; ++k) for (int ty = 0; ty < 32; ++ty) for (int tx = 0; tx < 32; ++tx) tile_off[k][ty * 32 + tx] = (uint32_t)TiledOffset2D(tx, ty, 32, k + 2); tile_init = true; }
  const uint32_t* toff = tile_off[bl - 2];
  for (int y = 0; y < h; ++y) {
    const uint16_t* row = (const uint16_t*)((const uint8_t*)m.pData + (r.ay + y) * m.RowPitch + r.ax * 8);
    const uint32_t* trow = toff + (y & 31) * 32; const uint32_t mrow = (uint32_t)(y >> 5) * ptiles;
    for (int x = 0; x < w; ++x) {
      const uint16_t* px = row + x * 4;
      uint32_t off = ((mrow + ((uint32_t)x >> 5)) << (bl + 10)) + trow[x & 31];
      if (bpp == 4) { uint32_t g = Swap32(h2f[px[0]], endian); memcpy(out + off, &g, 4); }
      else { uint32_t a = px[0] | ((uint32_t)px[1] << 16), b = px[2] | ((uint32_t)px[3] << 16); a = Swap32(a, endian); b = Swap32(b, endian); memcpy(out + off, &a, 4); memcpy(out + off + 4, &b, 4); }
    }
  }
  if (r.bake) {  // guest memory now holds this bake: patch cached textures from the final guest bytes before validating them
    // The bytes actually written (as BakeResolveGpu's patch loop), not pitch x rows: the coarse span also covered
    // neighbouring textures the bake never touched, which were then invalidated (5 MB lightmap pool re-uploads).
    uint32_t lo = dest & 0x1FFFFFFF, hi = lo + (r.span ? r.span : r.pitch * ((r.h + 31) & ~31u) * 8);
    for (auto& [key, gt] : tex_cache) if ((gt.extent && gt.base < hi && lo < gt.base + gt.extent) || (gt.mextent && gt.mbase < hi && lo < gt.mbase + gt.mextent)) {
      static const bool patchwb = getenv("NX_TEXPATCHWB") != nullptr;  // 2026-12-16: opt-in (flicker report on the 21:38 build)
      if (!patchwb) { if (gt.srv && gt.gpu_seq >= r.seq && gt.up_seq < r.seq) { gt.hash_c = TexSampleHash(gt, 256); gt.hash = TexSampleHash(gt, 2048); gt.hash_f = TexExact(gt) ? TexFullHash(gt) : 0; } else { gt.hash = 0; gt.hash_c = 0; gt.checked = 0xFFFFFFFF; } continue; }
      if (gt.srv && gt.up_seq < r.seq && TexPatchResolve(gt, lo, (int)r.w, (int)r.h, r.pitch)) gt.gpu_seq = r.seq;
      else { gt.hash = 0; gt.hash_c = 0; gt.checked = 0xFFFFFFFF; }
    }
  }
}
struct RwbProf { uint64_t map_us = 0, fin_us = 0, maps = 0, n = 0, px = 0, bakes = 0; } g_rwbp;  // PERF2 "write-back detail"
static void ResolveWbFlushFront() {  // one Map: every queued entry of the front stage
  std::shared_ptr<WbStage> st = resolve_wb.front().st;
  CpWhere cw("resolve readback Map");
  uint64_t q0 = PerfNowUs();
  D3D11_MAPPED_SUBRESOURCE m; bool ok = SUCCEEDED(context->Map(st->tex.Get(), 0, D3D11_MAP_READ, 0, &m));
  uint64_t q1 = PerfNowUs(); g_rwbp.map_us += q1 - q0; ++g_rwbp.maps;
  while (!resolve_wb.empty() && resolve_wb.front().st == st) {
    ResolveWb& r = resolve_wb.front(); ++g_rwbp.n; g_rwbp.px += (uint64_t)r.w * r.h; if (r.bake) ++g_rwbp.bakes;
    { static std::set<uint64_t> seen; uint64_t key = ((uint64_t)(r.dest & 0x1FFFFFFF) << 24) ^ ((uint64_t)r.w << 12) ^ r.h; if (seen.size() < 40 && !r.bake && seen.insert(key).second) Log("nx: RWB non-bake write-back dest=%08X %ux%u dinfo=%08X frame=%u", r.dest, r.w, r.h, r.dinfo, (unsigned)g_frame); }
    if (ok) ResolveWbFinish(r, m); RwbCount(r, -1); resolve_wb.pop_front(); }
  if (ok) context->Unmap(st->tex.Get(), 0);
  g_rwbp.fin_us += PerfNowUs() - q1;
  if (st->closed && st.use_count() == 1) { GpuEventPut(st->done); wb_stage_pool.push_back(st); }
}
static void ResolveWbFlush(bool block) {
  if (wb_stage_cur && wb_stage_cur->frame != g_frame) WbStageClose();
  static uint32_t n = 0; bool check = (++n & 63) == 0;
  while (!resolve_wb.empty()) {
    WbStage& s = *resolve_wb.front().st;
    if (!block && resolve_wb.front().frame + 3 > g_frame) {
      if (!s.closed) break;
      if (!s.ready) { if (!check) break; check = false; s.ready = GpuEventDone(s.done.Get()); if (!s.ready) break; }
    }
    ResolveWbFlushFront();
  }
}
namespace { void ResolveWbGuardImpl(uint32_t addr, uint32_t size); void ResolveWbGuard(uint32_t addr, uint32_t size) { ResolveWbGuardImpl(addr, size); } }
namespace { void ResolveWbGuardImpl(uint32_t addr, uint32_t size) {  // a GPU command reads [addr, addr+size) on the CPU side
  if (resolve_wb.empty() || !size) return;
  addr &= 0x1FFFFFFF;
  const uint16_t* gc = rwb_skip_bake ? rwb_gran_nb : rwb_gran_all; bool any = false;
  uint32_t g1 = (uint32_t)std::min<uint64_t>(((uint64_t)addr + size - 1) >> 16, 0x1FFF);
  for (uint32_t g = addr >> 16; g <= g1 && !any; ++g) any = gc[g] != 0;
  if (!any) return;
  for (auto& r : resolve_wb) { if (r.bake && rwb_skip_bake) continue; uint32_t d = r.dest & 0x1FFFFFFF, bytes = RwbBytes(r);
    if (d < addr + size && addr < d + bytes) {
      LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); ResolveWbFlush(true); QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
      ++rwb_flush_n; rwb_flush_us += (uint64_t)((t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart); return; } }
}
}  // namespace
static bool WbQueue(ID3D11Texture2D* src, uint32_t cw, uint32_t ch, uint32_t dest, uint32_t dinfo, uint32_t pitch, bool bake, uint64_t seq);
static void ResolveWriteBack(HostTexture& dst, uint32_t dest, int w, int h, uint32_t dinfo) {
  uint32_t dfmt = (dinfo >> 7) & 63, endian = dinfo & 7;
  uint32_t bpp = dfmt == 36 ? 4 : dfmt == 32 ? 8 : 0;  // k_32_FLOAT, k_16_16_16_16_FLOAT
  if (!bpp || endian > 3 || !dst.tex) return;
  D3D11_TEXTURE2D_DESC d{}; dst.tex->GetDesc(&d); if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return;
  uint32_t cw = std::min<uint32_t>((uint32_t)w, d.Width), ch = std::min<uint32_t>((uint32_t)h, d.Height);
  if (!cw || !ch || cw > kWbAtlasW || ch > kWbAtlasH) return;
  uint32_t pitch = registers[0x231A] & 0x3FFF; if (!pitch) pitch = (uint32_t)w;
  WbQueue(dst.tex.Get(), cw, ch, dest, dinfo, pitch, false, 0);
}
// Queue a deferred write-back: copy [0,cw)x[0,ch) of src (R16G16B16A16 family) into this frame's staging atlas.
static bool WbQueue(ID3D11Texture2D* src, uint32_t cw, uint32_t ch, uint32_t dest, uint32_t dinfo, uint32_t pitch, bool bake, uint64_t seq) {
  if (!cw || !ch || cw > kWbAtlasW || ch > kWbAtlasH) return false;
  if (wb_stage_cur && wb_stage_cur->frame != g_frame) WbStageClose();
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (!wb_stage_cur) {
      if (!wb_stage_pool.empty()) { wb_stage_cur = wb_stage_pool.back(); wb_stage_pool.pop_back(); }
      else {
        auto st = std::make_shared<WbStage>(); D3D11_TEXTURE2D_DESC sd{}; sd.Width = kWbAtlasW; sd.Height = kWbAtlasH; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &st->tex))) return false;
        wb_stage_cur = st;
      }
      wb_stage_cur->frame = g_frame; wb_stage_cur->x = wb_stage_cur->y = wb_stage_cur->shelf = 0; wb_stage_cur->closed = wb_stage_cur->ready = false;
    }
    WbStage& s = *wb_stage_cur;
    if (s.x + cw > kWbAtlasW) { s.x = 0; s.y += s.shelf; s.shelf = 0; }
    if (s.y + ch <= kWbAtlasH) break;
    WbStageClose();
  }
  if (!wb_stage_cur) return false;
  WbStage& s = *wb_stage_cur;
  D3D11_BOX box{0, 0, 0, cw, ch, 1};
  context->CopySubresourceRegion(s.tex.Get(), 0, s.x, s.y, 0, src, 0, &box);
  ResolveWb r{wb_stage_cur, s.x, s.y, dest, cw, ch, dinfo, pitch, g_frame}; r.bake = bake; r.seq = seq;
  resolve_wb.push_back(r); RwbCount(r, +1);
  s.x += (cw + 7) & ~7u; s.shelf = std::max(s.shelf, ch);
  static const bool sync = getenv("NX_RESOLVEWBSYNC") != nullptr;
  if (sync) ResolveWbFlush(true);
  return true;
}

static void DumpTexture(ID3D11Texture2D* tex, const char* name);
static void LogTextureSamples(ID3D11Texture2D* tex, const char* name, uint32_t logicalW = 1280, uint32_t logicalH = 720) {
  if (!tex) return;
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return;
  D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st; D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(device->CreateTexture2D(&sd, nullptr, &st))) return;
  context->CopyResource(st.Get(), tex);
  if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  auto h2f = [](uint16_t hv) { uint32_t e=(hv>>10)&31, mn=hv&1023; float v=e==0?mn/1024.f*6.1035e-5f:(e==31?65504.f:(1.f+mn/1024.f)*exp2f((float)e-15.f)); return (hv&0x8000)?-v:v; };
  const uint32_t pts[][2]={{300,550},{900,250},{1000,100},{640,400},{520,190}}; char b[512]; int n=0;
  for (auto& p:pts) { uint32_t x=(uint32_t)((uint64_t)p[0]*logicalW/1280), y=(uint32_t)((uint64_t)p[1]*logicalH/720); x=std::min(x,d.Width-1);y=std::min(y,d.Height-1);const uint16_t* q=(const uint16_t*)((const uint8_t*)m.pData+y*m.RowPitch+x*8); n+=snprintf(b+n,sizeof(b)-n," (%u,%u)=%.4g,%.4g,%.4g,%.4g",x,y,h2f(q[0]),h2f(q[1]),h2f(q[2]),h2f(q[3]));}
  Log("nx: SAMPLE %s fmt=%u%s",name,(uint32_t)d.Format,b); context->Unmap(st.Get(),0);
}
static void LogViewSamples(ID3D11ShaderResourceView* view, const char* name) {
  if (!view) return;
  ComPtr<ID3D11Resource> resource; view->GetResource(&resource);
  ComPtr<ID3D11Texture2D> tex; if (FAILED(resource.As(&tex))) return;
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
  D3D11_TEXTURE2D_DESC sd=d; sd.Usage=D3D11_USAGE_STAGING; sd.BindFlags=0; sd.CPUAccessFlags=D3D11_CPU_ACCESS_READ; sd.MiscFlags=0;
  ComPtr<ID3D11Texture2D> st; D3D11_MAPPED_SUBRESOURCE m;
  if(FAILED(device->CreateTexture2D(&sd,nullptr,&st))) return;
  context->CopyResource(st.Get(),tex.Get()); if(FAILED(context->Map(st.Get(),0,D3D11_MAP_READ,0,&m))) return;
  const uint32_t pts[][2]={{300,550},{900,250},{1000,100},{640,400},{520,190}}; char b[600]; int n=0;
  for(auto& p:pts){uint32_t x=std::min(d.Width-1,(uint32_t)((uint64_t)p[0]*d.Width/1280)),y=std::min(d.Height-1,(uint32_t)((uint64_t)p[1]*d.Height/720)); const uint8_t* q=(const uint8_t*)m.pData+y*m.RowPitch;
    float v[4]={0,0,0,1};
    if(d.Format==DXGI_FORMAT_R16G16B16A16_FLOAT){const uint16_t* h=(const uint16_t*)(q+x*8); for(int c=0;c<4;c++){uint32_t e=(h[c]>>10)&31,mn=h[c]&1023;v[c]=e==0?mn/1024.f*6.1035e-5f:(e==31?65504.f:(1.f+mn/1024.f)*exp2f((float)e-15.f));if(h[c]&0x8000)v[c]=-v[c];}}
    else if(d.Format==DXGI_FORMAT_R32_FLOAT){memcpy(v,q+x*4,4);}
    else if(d.Format==DXGI_FORMAT_R8_UNORM){v[0]=q[x]/255.f;v[1]=v[2]=v[0];}
    else if(d.Format==DXGI_FORMAT_R8G8_UNORM){const uint8_t* a=q+x*2;v[0]=a[0]/255.f;v[1]=a[1]/255.f;}
    else if(d.Format==DXGI_FORMAT_R8G8B8A8_UNORM){const uint8_t* a=q+x*4;for(int c=0;c<4;c++)v[c]=a[c]/255.f;}
    n+=snprintf(b+n,sizeof(b)-n," (%u,%u)=%.4g,%.4g,%.4g,%.4g",x,y,v[0],v[1],v[2],v[3]);
  }
  Log("nx: SRVSAMPLE %s fmt=%u size=%ux%u%s",name,(uint32_t)d.Format,d.Width,d.Height,b);context->Unmap(st.Get(),0);
}
// One-frame event log: every draw and copy of one frame (F9 in game, or NX_COMPDUMP). With F9 everything goes to
// <exe>\capture_f9_<frame>\ (ev_dir) with a 1/4-size BMP of the render target after each colour draw.
static uint64_t evlog_frame = ~0ull;
static bool g_green_trigger = false;  // NX_F9GREEN: green detected on screen -> capture the next frame
static unsigned evlog_n = 0;
static std::filesystem::path ev_dir;
static bool ev_drawn = false;  // set by DrawGeometry when the host draw was issued (EV SKIP otherwise)
static std::map<uint32_t, uint32_t> res_gen;  // resolve count per destination (F9 replay dumps)
static std::filesystem::path EvDir() { return ev_dir.empty() ? CaptureDirectory() : ev_dir; }
// F9 capture: depth/stencil of a depth target sampled on a 128x72 grid (10-px cells, centre pixel) after each event that
// can write it; appended to depth_grid.bin as {event, depth base, 128, 72, 9216 x D24S8} only when the grid changed.
// tools/f9_zhist.py prints the history of one pixel (which draw set the depth that later rejects a draw there).
static void EvDepthGrid(unsigned n, uint32_t dbase, ID3D11Texture2D* tex) {
  static ComPtr<ID3D11Texture2D> st; static std::filesystem::path dir; static std::map<uint32_t, std::vector<uint32_t>> last;
  if (dir != ev_dir) { dir = ev_dir; last.clear(); }
  if (!tex) return;
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_R24G8_TYPELESS || d.Width < 1280 || d.Height < 720) return;
  if (!st) { D3D11_TEXTURE2D_DESC s = d; s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
             if (FAILED(device->CreateTexture2D(&s, nullptr, &st))) return; }
  context->CopyResource(st.Get(), tex);
  D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  constexpr uint32_t GW = 128, GH = 72; std::vector<uint32_t> g(GW * GH);
  for (uint32_t y = 0; y < GH; ++y) for (uint32_t x = 0; x < GW; ++x) memcpy(&g[y * GW + x], (const uint8_t*)m.pData + (size_t)((y * 10 + 5) * d.Height / 720) * m.RowPitch + (size_t)((x * 10 + 5) * d.Width / 1280) * 4, 4);
  context->Unmap(st.Get(), 0);
  auto& lg = last[dbase]; if (lg == g) return; lg = g;
  std::ofstream f(ev_dir / "depth_grid.bin", std::ios::binary | std::ios::app); uint32_t hd[4] = {n, dbase, GW, GH};
  f.write((const char*)hd, 16); f.write((const char*)g.data(), g.size() * 4);
}
static void WriteBmp(const std::filesystem::path& path, const std::vector<uint8_t>& bgr, uint32_t w, uint32_t h) {  // bgr: bottom-up rows, w*3 bytes each (w % 4 == 0)
  std::ofstream f(path, std::ios::binary);
  uint32_t sz = 54 + (uint32_t)bgr.size(); uint8_t hdr[54] = {'B','M'}; memcpy(hdr + 2, &sz, 4); uint32_t off = 54, bi = 40; uint16_t pl = 1, bp = 24;
  memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
  f.write((char*)hdr, 54); f.write((char*)bgr.data(), bgr.size());
}
// Thumbnail (~320 px wide) of the w x h (host pixels) top-left region of a colour target, as BMP in EvDir().
static void DumpThumb(ID3D11Texture2D* tex, uint32_t w, uint32_t h, const char* name) {
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
  if (d.Format == DXGI_FORMAT_R24G8_TYPELESS || d.SampleDesc.Count != 1) return;
  w = std::min(w, d.Width) & ~15u; h = std::min(h, d.Height) & ~3u; if (!w || !h) return;
  static ComPtr<ID3D11Texture2D> st; static D3D11_TEXTURE2D_DESC sd{};
  if (!st || sd.Format != d.Format || sd.Width < w || sd.Height < h) {
    sd = d; sd.Width = std::max(w, 1280u); sd.Height = std::max(h, 720u); sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    st.Reset(); if (FAILED(device->CreateTexture2D(&sd, nullptr, &st))) return;
  }
  D3D11_BOX box{0, 0, 0, w, h, 1}; context->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, tex, 0, &box);
  D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  auto h2f = [](uint16_t v) { uint32_t e = (v >> 10) & 31, mt = v & 1023; float f = e == 0 ? mt / 1024.f * 6.1035e-5f : (e == 31 ? 65504.f : (1.f + mt / 1024.f) * exp2f((float)e - 15.f)); return (v >> 15) ? -f : f; };
  const uint32_t sp = std::max(4u, w / 320);  // sample step: the whole target, ~320 px wide (scaled targets included)
  uint32_t tw = (w / sp) & ~3u, th = h / sp; if (!tw || !th) { context->Unmap(st.Get(), 0); return; } std::vector<uint8_t> bgr(tw * th * 3);
  for (uint32_t y = 0; y < th; ++y) for (uint32_t x = 0; x < tw; ++x) {
    const uint8_t* row = (const uint8_t*)m.pData + (size_t)(y * sp) * m.RowPitch; uint8_t* o = &bgr[((th - 1 - y) * tw + x) * 3];
    if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) { const uint16_t* p = (const uint16_t*)row + x * sp * 4; for (int c = 0; c < 3; ++c) o[2 - c] = (uint8_t)(std::clamp(h2f(p[c]), 0.f, 1.f) * 255.f + 0.5f); }
    else if (d.Format == DXGI_FORMAT_R32_FLOAT) { float v = ((const float*)row)[x * sp]; o[0] = o[1] = o[2] = (uint8_t)(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); }
    else { const uint8_t* p = row + x * sp * 4; o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; }
  }
  context->Unmap(st.Get(), 0);
  WriteBmp(EvDir() / name, bgr, tw, th);
}
// Raw dump of a texture (header: width, height, DXGI format, row bytes; then rows), cropped to cw x ch (0 = whole).
static void DumpRawTex(ID3D11Resource* res, const char* name, uint32_t cw = 0, uint32_t ch = 0) {
  ComPtr<ID3D11Texture2D> t; if (!res || FAILED(res->QueryInterface(IID_PPV_ARGS(&t)))) return;
  D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; d.MipLevels = 1; d.ArraySize = 1;
  ComPtr<ID3D11Texture2D> st; if (FAILED(device->CreateTexture2D(&d, nullptr, &st))) return;
  context->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t.Get(), 0, nullptr);
  D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  bool bc = d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC5_SNORM;
  uint32_t w = (cw && !bc) ? std::min(cw, d.Width) : d.Width, h = (ch && !bc) ? std::min(ch, d.Height) : d.Height;
  uint32_t rows = bc ? (h + 3) / 4 : h, bpp = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4, rb = bc ? m.RowPitch : std::min<uint32_t>(m.RowPitch, w * bpp);
  uint32_t hdr[4] = {w, h, (uint32_t)d.Format, rb};
  std::ofstream f(EvDir() / name, std::ios::binary); f.write((const char*)hdr, 16);
  for (uint32_t y = 0; y < rows; ++y) f.write((const char*)m.pData + (size_t)y * m.RowPitch, rb);
  context->Unmap(st.Get(), 0);
}
// Decode one 32bpp EDRAM word as colour format cfmt (proxy values, as the colour clear above).
static bool DecodeEdramColorWord(uint32_t c, uint32_t cfmt, float v[4]) {
  switch (cfmt) {
    case 0: case 1: for (int i = 0; i < 4; ++i) v[i] = ((c >> (8 * i)) & 255) / 255.f; return true;
    case 2: case 10: v[0] = (c & 1023) / 1023.f; v[1] = ((c >> 10) & 1023) / 1023.f; v[2] = ((c >> 20) & 1023) / 1023.f; v[3] = (c >> 30) / 3.f; return true;
    case 3: case 12: {
      auto f7e3 = [](uint32_t f) { f &= 0x3FF; if (!f) return 0.f; uint32_t m = f & 0x7F, e = (f >> 7) & 7; if (!e) { e = 1; while (!(m & 0x80)) { --e; m <<= 1; } m &= 0x7F; } uint32_t b = ((e + 124) << 23) | (m << 16); float r; memcpy(&r, &b, 4); return r; };
      v[0] = f7e3(c); v[1] = f7e3(c >> 10); v[2] = f7e3(c >> 20); v[3] = (c >> 30) / 3.f; return true;
    }
    case 14: memcpy(&v[0], &c, 4); v[1] = v[2] = 0; v[3] = 1; return true;
    default: return false;
  }
}

// Xbox D3D clears the bulk of a colour surface with a depth-only rect (VS 388157F6) whose depth base aliases the colour
// tiles: z and the stencil reference encode the clear colour (z=1/ref=FF -> FFFFFFFF, z=0/ref=0 -> 0). On the console and in
// Xenia (EDRAM ownership transfer) those depth bits are then read as colour. Depth and colour are separate host textures here,
// so write the same word into the colour proxy at that base, over the rect.
static void MirrorDepthClearToColor(uint32_t fc, float sx, float sy, float zs, float zo, bool zscale) {
  uint32_t dinfo = registers[kRB_DEPTH_INFO], db = dinfo & 0xFFF, depthctl = registers[kRB_DEPTHCONTROL];
  if (!((depthctl >> 2) & 1) || ((depthctl >> 4) & 7) != 7) return;  // must write depth everywhere
  uint32_t color = registers[kRB_COLOR_INFO], cfmt;
  if ((color & 0xFFF) == db) cfmt = (color >> 16) & 0xF;
  else { auto c = edram_content_cfmt.find(db); cfmt = c != edram_content_cfmt.end() ? c->second : 0; }
  auto it = edram_targets.find(EdramKey(db, GetColorTargetFormat(cfmt << 16)));
  if (it == edram_targets.end() || !it->second.rtv) return;
  // Rect vertices: 3 x (xyz rgba) floats in pixel space (PA_CL_VTE_CNTL without viewport scaling).
  uint32_t f0 = registers[0x4800 + fc * 2], f1 = registers[0x4800 + fc * 2 + 1];
  const uint32_t* g = (const uint32_t*)Phys((f0 >> 2) << 2);
  if (((f1 >> 2) & 0xFFFFFF) < 21) return;
  float x[3], y[3], z = 0;
  for (int k = 0; k < 3; ++k) { uint32_t u; u = Swap32(g[k * 7], f1 & 3); memcpy(&x[k], &u, 4); u = Swap32(g[k * 7 + 1], f1 & 3); memcpy(&y[k], &u, 4); if (!k) { u = Swap32(g[2], f1 & 3); memcpy(&z, &u, 4); } }
  if (zscale) z = z * zs + zo;
  z = std::clamp(z, 0.f, 1.f);
  uint32_t d24;
  if ((dinfo >> 16) & 1) {  // D24FS8: 20e4 float (Xenia Float32To20e4)
    uint32_t u; memcpy(&u, &z, 4);
    if (!(z > 0)) d24 = 0;
    else if (u >= 0x3FFFFFF8u) d24 = 0xFFFFFF;
    else { if (u < 0x38800000u) u = (0x800000u | (u & 0x7FFFFF)) >> std::min(113u - (u >> 23), 24u); else u += 0xC8000000u; u += 2 + ((u >> 3) & 1); d24 = (u >> 3) & 0xFFFFFF; }
  } else d24 = (uint32_t)std::lround((double)z * 16777215.0);
  uint32_t sref = registers[0x210D] & 0xFF, swm = (registers[0x210D] >> 16) & 0xFF;
  bool sreplace = (depthctl & 1) && ((depthctl >> 14) & 7) == 2;  // stencil on, z-pass op REPLACE
  uint32_t word = (d24 << 8) | (sreplace ? (sref & swm) : 0);
  float v[4];
  if (!DecodeEdramColorWord(word, cfmt, v)) return;
  float xa = std::min({x[0], x[1], x[2]}) + 0.5f, xb = std::max({x[0], x[1], x[2]}) + 0.5f;
  float ya = std::min({y[0], y[1], y[2]}) + 0.5f, yb = std::max({y[0], y[1], y[2]}) + 0.5f;
  const float ts = (float)TargetScale(it->second.fmt); sx *= ts; sy *= ts;
  D3D11_RECT r{(LONG)std::max(0.f, xa * sx), (LONG)std::max(0.f, ya * sy), (LONG)std::min((float)kRtW * ts, xb * sx), (LONG)std::min((float)kRtH * ts, yb * sy)};
  if (r.right <= r.left || r.bottom <= r.top) return;
  static ComPtr<ID3D11DeviceContext1> ctx1;
  if (!ctx1 && FAILED(context.As(&ctx1))) return;
  ctx1->ClearView(it->second.rtv.Get(), v, &r, 1);
  edram_content_cfmt[db] = cfmt;
}

// A resolve into (part of) a cached guest texture: copy the written texels from guest memory into the host texture
// (one tile-aligned rect) instead of re-uploading the whole texture at its next use. Fable III builds its lightmap pools
// and atlases from dozens of 32x32 resolves per frame, each one invalidating a 2.7-5 MB texture. The written texels of
// a resolve to dest are dest + TiledOffset2D(x, y, pitch); for a dest that is the start of macro tile k of a stored
// level with the same pitch, that is texel (X0 + x, Y0 + y) of the level (tiled addressing is linear in the macro
// tile index for 4+ byte texels). Anything else: false (the caller invalidates the texture as before).
struct ResolveRect { uint32_t level; int gx, gy, x0, y0, cw, ch; D3D11_BOX box; };  // box: texels of the host level
static bool TexResolveRect(const GuestTex& gt, uint32_t dest, int w, int h, uint32_t pitch, ResolveRect& rr) {
  if (!gt.patchable || !gt.tex || !gt.srv || w <= 0 || h <= 0) return false;
  const uint32_t bl = gt.bpb_log2, tile_bytes = 1u << (bl + 10), B = gt.block;
  for (uint32_t i = 0; i < gt.nlev; ++i) {
    const GuestTex::Lv& lv = gt.lay[i];
    // This level's own slice (levels of a packed tail share one), same pitch, tile-aligned start; else try the next.
    if (!lv.addr || dest < lv.addr || dest >= lv.addr + lv.size) continue;
    uint32_t rel = dest - lv.addr;
    if (((lv.pitch + 31) & ~31u) != ((pitch + 31) & ~31u) || (rel & (tile_bytes - 1))) continue;
    uint32_t k = rel / tile_bytes, tpr = (lv.pitch + 31) / 32;
    int32_t gx = (int32_t)(k % tpr) * 32, gy = (int32_t)(k / tpr) * 32, x0 = gx - (int32_t)lv.ox, y0 = gy - (int32_t)lv.oy;
    if (x0 < 0 || y0 < 0 || x0 >= (int32_t)lv.bw || y0 >= (int32_t)lv.bh) continue;
    int cw = std::min(w, (int)lv.bw - x0), ch = std::min(h, (int)lv.bh - y0);  // the part inside the level (blocks)
    // BC levels: the box is in texels, whole blocks except where it reaches the level's edge.
    UINT bx0 = (UINT)x0 * B, by0 = (UINT)y0 * B, bx1 = std::min((UINT)(x0 + cw) * B, lv.wl), by1 = std::min((UINT)(y0 + ch) * B, lv.hl);
    if (B > 1 && (((bx1 & 3) && bx1 != lv.wl) || ((by1 & 3) && by1 != lv.hl))) return false;
    rr = {i, gx, gy, x0, y0, cw, ch, D3D11_BOX{bx0, by0, 0, bx1, by1, 1}};
    return true;
  }
  return false;
}
static bool TexPatchResolve(GuestTex& gt, uint32_t dest, int w, int h, uint32_t pitch) {
  static const bool off = getenv("NX_NOTEXPATCH") != nullptr;
  // Only a host copy that was current (not invalidated, no deferred re-upload pending): the hashes are refreshed below.
  if (off || !gt.hash || gt.defer) return false;
  ResolveRect rr; if (!TexResolveRect(gt, dest, w, h, pitch, rr)) return false;
  const uint32_t bl = gt.bpb_log2, bpb = 1u << bl; const GuestTex::Lv& lv = gt.lay[rr.level];
  static std::vector<uint8_t> buf; buf.resize((size_t)rr.cw * rr.ch * bpb);
  const uint8_t* sb = Phys(lv.addr);
  for (int y = 0; y < rr.ch; ++y) for (int x = 0; x < rr.cw; ++x) {
    uint32_t o = (uint32_t)TiledOffset2D(rr.gx + x, rr.gy + y, lv.pitch, bl); uint8_t* d = &buf[((size_t)y * rr.cw + x) * bpb];
    if (o + bpb > lv.avail) { memset(d, 0, bpb); continue; }
    for (uint32_t b = 0; b < bpb; b += 4) { uint32_t wv; memcpy(&wv, sb + o + b, 4); wv = Swap32(wv, gt.endian); memcpy(d + b, &wv, 4); }
  }
  context->UpdateSubresource(gt.tex.Get(), rr.level, &rr.box, buf.data(), (UINT)rr.cw * bpb, 0);
  // The host copy matches guest memory again: refresh the hashes so the next use does not re-upload it.
  gt.hash_c = TexSampleHash(gt, 256); gt.hash = TexSampleHash(gt, 2048); gt.hash_f = TexExact(gt) ? TexFullHash(gt) : 0;
  return true;
}
// Bake resolve (k_16_16_16_16 SINT/.. dest from a float EDRAM target, see HandleCopy) on the GPU: a compute pass
// converts the region exactly as the CPU path (clamp to +-32, scale 2^exp_bias, round to the number format), the
// result is copied straight into every cached host texture over the destination (tile rect, any level, BC aliases
// by format reinterpretation), and guest memory gets the same bits through the deferred write-back (WbQueue), whose
// completion keeps those host copies (ResolveWbFinish). The old path read every tile back synchronously, draining
// the GPU queue dozens of times per frame while lightmaps stream. NX_BAKESYNC=1 = old path.
// Bake verification (NX_BAKEVERIFY=1, first 400 bakes): every draw into a k_16_16_16_16 target records the guest
// textures it fetched; at the bake resolve the converted result (what goes to the atlas) is read back and searched in
// those textures' host copies (level 0..3, 8-byte texels / BC blocks). Tells whether a lightmap tile is a faithful
// copy of its source (then wrong tiles come from the game's data) or our draw/resolve changed it. BAKEV lines + summary.
std::vector<GuestTex*> g_bv_srcs; std::vector<std::string> g_bv_draws; bool g_bv_rec = false; static uint64_t g_bv_n = 0, g_bv_exact = 0, g_bv_part = 0, g_bv_none = 0, g_bv_nosrc = 0;
static bool BakeVerifyOn() {
  static const bool on = getenv("NX_BAKEVERIFY") != nullptr;
  static const uint64_t limit = getenv("NX_BAKEVERIFY_MAX") ? std::max<uint64_t>(1, strtoull(getenv("NX_BAKEVERIFY_MAX"), nullptr, 10)) : 400;
  return on && g_bv_n < limit;
}
static bool BakeVerifyTargetOn() {
  if (!BakeVerifyOn()) return false;
  static const char* filter = getenv("NX_BAKEVERIFY_SRC");
  if (!filter) return true;
  for (auto* gt : g_bv_srcs) if (gt) {
    const char* p = filter;
    while (*p) {
      char* end = nullptr; uint32_t a = (uint32_t)strtoul(p, &end, 16) & 0x1FFFFFFF;
      if (end == p) break;
      auto contains = [&](uint32_t b, uint32_t n) { return n && a >= b && a < (uint64_t)b + n; };
      if (contains(gt->base, gt->extent) || contains(gt->mbase, gt->mextent)) return true;
      p = *end == ',' ? end + 1 : end;
    }
  }
  return false;
}
static void BakeVerify(ID3D11Texture2D* out, int w, int h, uint32_t dest, uint32_t pitch) {
  ++g_bv_n;
  auto rd = [&](ID3D11Texture2D* t, UINT lvl, std::vector<uint64_t>& px, uint32_t& pw, uint32_t& ph, uint32_t& fmt, int cw = 0, int ch = 0) -> bool {
    D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); if (lvl >= d.MipLevels || d.ArraySize != 1) return false;
    bool bc = d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC1_UNORM_SRGB;
    bool r16 = d.Format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format <= DXGI_FORMAT_R16G16B16A16_SINT;
    if (!bc && !r16) return false;
    uint32_t lw = std::max(d.Width >> lvl, 1u), lh = std::max(d.Height >> lvl, 1u);
    if (cw) { lw = (uint32_t)cw; lh = (uint32_t)ch; }
    D3D11_TEXTURE2D_DESC sd = d; sd.Width = lw; sd.Height = lh; sd.MipLevels = 1; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    if (bc) { sd.Width = (lw + 3) & ~3u; sd.Height = (lh + 3) & ~3u; }
    ComPtr<ID3D11Texture2D> st; if (FAILED(device->CreateTexture2D(&sd, nullptr, &st))) return false;
    D3D11_BOX box{0, 0, 0, sd.Width, sd.Height, 1};
    if (bc) { box.right = std::min(sd.Width, std::max(d.Width >> lvl, 1u)); box.bottom = std::min(sd.Height, std::max(d.Height >> lvl, 1u)); if ((box.right & 3) || (box.bottom & 3)) return false; }
    context->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t, lvl, &box);
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    pw = bc ? sd.Width / 4 : lw; ph = bc ? sd.Height / 4 : lh; fmt = (uint32_t)d.Format; px.resize((size_t)pw * ph);
    for (uint32_t y = 0; y < ph; ++y) memcpy(&px[(size_t)y * pw], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)pw * 8);
    context->Unmap(st.Get(), 0); return true;
  };
  // DXT1 endpoint words: "green" = both endpoints with R ~0 and B = 0 but G set (the G-only layer seen in ReX).
  auto green = [](uint64_t b) { uint32_t c0 = (uint32_t)(b & 0xFFFF), c1 = (uint32_t)((b >> 16) & 0xFFFF);
    auto g1 = [](uint32_t c) { return (c & 0x1F) == 0 && (c >> 11) <= 1 && ((c >> 5) & 0x3F) != 0; }; return g1(c0) && g1(c1); };
  std::vector<uint64_t> dp; uint32_t dw, dh, dfmt;
  if (!rd(out, 0, dp, dw, dh, dfmt, w, h)) return;
  uint32_t dgreen = 0, dzero = 0; for (uint64_t v : dp) { dgreen += green(v); dzero += v == 0; } uint32_t duniq = (uint32_t)std::set<uint64_t>(dp.begin(), dp.end()).size();
  size_t first = 0; while (first < dp.size() && dp[first] == 0) ++first;
  uint32_t best = 0, bsx = 0, bsy = 0, blvl = 0, bfmt = 0, bsgreen = 0, bszero = 0; GuestTex* bgt = nullptr; uint32_t bpw = 0, bph = 0;
  for (GuestTex* gt : g_bv_srcs) {
    if (!gt || !gt->tex) continue;
    for (UINT lvl = 0; lvl < 4; ++lvl) {
      std::vector<uint64_t> sp; uint32_t pw, ph, sf; if (!rd(gt->tex.Get(), lvl, sp, pw, ph, sf)) break;
      // Candidate offsets: where the first non-zero result texel occurs in the source (plus 0,0).
      std::vector<std::pair<int, int>> cand = {{0, 0}};
      if (first < dp.size()) { int fx = (int)(first % (size_t)w), fy = (int)(first / (size_t)w);
        for (size_t i = 0; i < sp.size() && cand.size() < 16; ++i) if (sp[i] == dp[first]) cand.push_back({(int)(i % pw) - fx, (int)(i / pw) - fy}); }
      for (auto [sx, sy] : cand) {
        if (sx < 0 || sy < 0 || sx + w > (int)pw || sy + h > (int)ph) continue;
        uint32_t mt = 0, sg = 0, sz = 0;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) { uint64_t sv = sp[(size_t)(sy + y) * pw + sx + x]; mt += sv == dp[(size_t)y * w + x]; sg += green(sv); sz += sv == 0; }
        if (mt > best || !bgt) { best = mt; bsx = sx; bsy = sy; blvl = lvl; bfmt = sf; bgt = gt; bpw = pw; bph = ph; bsgreen = sg; bszero = sz; }
      }
    }
  }
  const uint32_t tot = (uint32_t)w * h;
  // Mismatch structure against the best source: rows / columns with errors and, for the first texels, which neighbour
  // of the source holds the value that was written (dx,dy in -2..2; 9,9 = none).
  char mis[700] = ""; int mo = 0;
  if (bgt && best != tot) {
    std::vector<uint64_t> sp; uint32_t pw, ph, sf;
    if (rd(bgt->tex.Get(), blvl, sp, pw, ph, sf)) {
      std::vector<uint32_t> rows(h, 0), cols(w, 0); int shown = 0;
      for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        int X = (int)bsx + x, Y = (int)bsy + y; uint64_t dv = dp[(size_t)y * w + x];
        if (sp[(size_t)Y * pw + X] == dv) continue;
        ++rows[y]; ++cols[x];
        if (shown < 6 && mo < 560) { int fx = 9, fy = 9;
          for (int dy = -2; dy <= 2 && fx == 9; ++dy) for (int dx = -2; dx <= 2; ++dx) { int u = X + dx, v = Y + dy; if (u >= 0 && v >= 0 && u < (int)pw && v < (int)ph && sp[(size_t)v * pw + u] == dv) { fx = dx; fy = dy; break; } }
          mo += snprintf(mis + mo, sizeof mis - mo, " (%d,%d)%016llX<-%016llX nb=%d,%d", x, y, (unsigned long long)dv, (unsigned long long)sp[(size_t)Y * pw + X], fx, fy); ++shown; }
      }
      int rl = 0, cl = 0; char rs[64] = "", cs[64] = "";
      for (int y = 0; y < h && rl < 60; ++y) if (rows[y]) rl += snprintf(rs + rl, sizeof rs - rl, "%d:%u,", y, rows[y]);
      for (int x = 0; x < w && cl < 60; ++x) if (cols[x]) cl += snprintf(cs + cl, sizeof cs - cl, "%d:%u,", x, cols[x]);
      if (mo < 600) mo += snprintf(mis + mo, sizeof mis - mo, " rows[%s] cols[%s]", rs, cs);
    }
  }
  if (!bgt) ++g_bv_nosrc; else if (best == tot) ++g_bv_exact; else if (best * 2 >= tot) ++g_bv_part; else ++g_bv_none;
  static unsigned ln = 0;
  const bool atlas_dest = (dest >= 0x0C3AF000u && dest < 0x0C5AF000u) || (dest >= 0x0C64F000u && dest < 0x0C84F000u);  // lightmap atlases: always
  if (ln++ < 250 || (bgt && best != tot && ln < 400) || atlas_dest)
    Log("nx: BAKEV %llu dest=%08X %dx%d pitch=%u srcs=%zu | best src=%08X+%X lvl=%u %ux%u fmt=%u off=%u,%u match=%u/%u | green dst=%u src=%u zero dst=%u src=%u uniq=%u frame=%u",
        (unsigned long long)g_bv_n, dest, w, h, pitch, g_bv_srcs.size(), bgt ? bgt->base : 0, bgt ? bgt->extent : 0, blvl, bpw, bph, bfmt, bsx, bsy, best, tot, dgreen, bsgreen, dzero, bszero, duniq, (unsigned)g_frame);
  static unsigned dl = 0;
  if ((dl < 120 && (best != tot || !bgt || dl < 10)) || atlas_dest) { ++dl;
    if (mo) Log("nx: BAKEV %llu   mismatch:%s", (unsigned long long)g_bv_n, mis);
    for (auto& d : g_bv_draws) Log("nx: BAKEV %llu   %s", (unsigned long long)g_bv_n, d.c_str());
    if (GuestTex* g = bgt) Log("nx: BAKEV %llu   src lay0 addr=%08X pitch=%u off=%u,%u %ux%u endian=%u vmode=%u", (unsigned long long)g_bv_n, g->lay[0].addr, g->lay[0].pitch, g->lay[0].ox, g->lay[0].oy, g->lay[0].bw, g->lay[0].bh, g->endian, g->vmode); }
}
static bool BakeResolveGpu(HostTexture& rt, int x0, int y0, int w, int h, uint32_t dest) {
  static const bool off = getenv("NX_BAKESYNC") != nullptr;
  uint32_t dinfo = registers[0x231B], endian = dinfo & 7, pitch = registers[0x231A] & 0x3FFF;
  if (off || endian > 3 || !pitch || w <= 0 || h <= 0 || (uint32_t)w > kWbAtlasW || (uint32_t)h > kWbAtlasH) return false;
  static ComPtr<ID3D11ComputeShader> cs; static ComPtr<ID3D11Buffer> cb; static bool tried = false;
  if (!tried) {
    tried = true;
    const char* src = R"HLSL(
Texture2D<float4> src : register(t0);
RWTexture2D<uint4> dst : register(u0);
cbuffer P : register(b0) { uint w; uint h; uint nt; float sc; };
uint Sn(float f) {
  f = clamp(f, -32.0, 32.0) * sc; int v;
  if (nt == 3u) v = clamp((int)round(f), -32768, 32767);
  else if (nt == 2u) v = clamp((int)round(f), 0, 65535);
  else if (nt == 1u) v = (int)round(clamp(f, -1.0, 1.0) * 32767.0);
  else v = (int)round(clamp(f, 0.0, 1.0) * 65535.0);
  return (uint)v & 0xFFFFu;
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= w || id.y >= h) return;
  float4 c = src.Load(int3(id.xy, 0));
  dst[id.xy] = uint4(Sn(c.x), Sn(c.y), Sn(c.z), Sn(c.w));
}
)HLSL";
    ComPtr<ID3DBlob> b;
    if (!Compile(src, "cs_5_0", "bakeresolve", b) || FAILED(device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs))) { cs.Reset(); Log("nx: bake resolve shader failed"); }
    D3D11_BUFFER_DESC d{}; d.ByteWidth = 16; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&d, nullptr, &cb))) cs.Reset();
  }
  if (!cs || !rt.tex) return false;
  // Scratch copies: the EDRAM target may be bound as a render target, so the pass reads a copy of the region.
  static ComPtr<ID3D11Texture2D> in, out; static ComPtr<ID3D11ShaderResourceView> in_srv; static ComPtr<ID3D11UnorderedAccessView> out_uav; static uint32_t sw = 0, sh = 0;
  if (!in || sw < (uint32_t)w || sh < (uint32_t)h) {
    in.Reset(); out.Reset(); in_srv.Reset(); out_uav.Reset(); sw = std::max(sw, (uint32_t)w); sh = std::max(sh, (uint32_t)h);
    D3D11_TEXTURE2D_DESC d{}; d.Width = sw; d.Height = sh; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &in)) || FAILED(device->CreateShaderResourceView(in.Get(), nullptr, &in_srv))) { in.Reset(); sw = sh = 0; return false; }
    d.Format = DXGI_FORMAT_R16G16B16A16_UINT; d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &out)) || FAILED(device->CreateUnorderedAccessView(out.Get(), nullptr, &out_uav))) { in.Reset(); out.Reset(); sw = sh = 0; return false; }
  }
  D3D11_BOX rbox{(UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1};
  context->CopySubresourceRegion(in.Get(), 0, 0, 0, 0, rt.tex.Get(), 0, &rbox);
  uint32_t nt = (dinfo >> 13) & 7; int eb = (int)((dinfo >> 16) & 63); if (eb & 32) eb -= 64; float sc = ldexpf(1.0f, eb);
  D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
  uint32_t c[4] = {(uint32_t)w, (uint32_t)h, nt, 0}; memcpy(&c[3], &sc, 4); memcpy(m.pData, c, 16); context->Unmap(cb.Get(), 0);
  BindShadowInvalidate();
  context->CSSetShader(cs.Get(), nullptr, 0);
  ID3D11Buffer* cbp = cb.Get(); context->CSSetConstantBuffers(0, 1, &cbp);
  ID3D11ShaderResourceView* sv = in_srv.Get(); context->CSSetShaderResources(0, 1, &sv);
  ID3D11UnorderedAccessView* uv = out_uav.Get(); context->CSSetUnorderedAccessViews(0, 1, &uv, nullptr);
  context->Dispatch(((uint32_t)w + 7) / 8, ((uint32_t)h + 7) / 8, 1);
  ID3D11UnorderedAccessView* nu = nullptr; context->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
  ID3D11ShaderResourceView* ns = nullptr; context->CSSetShaderResources(0, 1, &ns);
  if (BakeVerifyTargetOn()) BakeVerify(out.Get(), w, h, dest & 0x1FFFFFFF, pitch);
  g_bv_srcs.clear(); g_bv_draws.clear();
  uint64_t seq = ++g_bake_seq;
  // Guest bytes written: dest + TiledOffset2D(x, y, pitch) for the region.
  uint32_t maxoff = 0;
  if ((uint64_t)w * h <= 65536) { for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) maxoff = std::max(maxoff, (uint32_t)TiledOffset2D(x, y, pitch, 3) + 8); }
  else maxoff = pitch * (((uint32_t)h + 31) & ~31u) * 8;
  uint32_t lo_a = dest & 0x1FFFFFFF, hi_a = lo_a + maxoff; static uint64_t patched = 0, refused = 0;
  for (auto& [key, gt] : tex_cache) if ((gt.extent && gt.base < hi_a && lo_a < gt.base + gt.extent) || (gt.mextent && gt.mbase < hi_a && lo_a < gt.mbase + gt.mextent)) {
    ResolveRect rr;
    // D3D11 copies R16G16B16A16 into the same family, or into BC1/BC4 (64-bit blocks, format reinterpretation).
    auto copyable = [&] { D3D11_TEXTURE2D_DESC td; gt.tex->GetDesc(&td);
      switch (td.Format) { case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return gt.block == 1;
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: return gt.block == 4;
        default: return false; } };
    if (gt.hash && !gt.defer && gt.endian == endian && gt.tex && gt.bpb_log2 == 3 && copyable() && TexResolveRect(gt, lo_a, w, h, pitch, rr)) {
      D3D11_BOX sbox{0, 0, 0, (UINT)rr.cw, (UINT)rr.ch, 1};
      context->CopySubresourceRegion(gt.tex.Get(), rr.level, rr.box.left, rr.box.top, 0, out.Get(), 0, &sbox);
      gt.gpu_seq = seq; ++patched;
    } else {
      static int told = 0;
      if (gt.extent >= (1u << 20) && told < 30) { ++told; D3D11_TEXTURE2D_DESC td{}; if (gt.tex) gt.tex->GetDesc(&td);
        Log("nx: bake invalidates %08X+%X fmt=%u blk=%u bpb=%u hash=%d defer=%u endian=%u/%u -> bake %08X %dx%d pitch=%u", gt.base, gt.extent, (uint32_t)td.Format, gt.block, gt.bpb_log2, gt.hash != 0, gt.defer, gt.endian, endian, lo_a, w, h, pitch); }
      gt.hash = 0; gt.hash_c = 0; gt.checked = 0xFFFFFFFF; ++refused;
    }
  }
  if (WbQueue(out.Get(), (uint32_t)w, (uint32_t)h, lo_a, dinfo, pitch, true, seq)) resolve_wb.back().span = maxoff;
  else Log("nx: bake resolve write-back queue full (dest %08X)", lo_a);
  resolved_to_memory.insert(lo_a);
  static uint64_t n = 0; if (++n % 1000 == 1) Log("nx: bake resolves on GPU: %llu (host copies patched %llu, invalidated %llu)", (unsigned long long)n, (unsigned long long)patched, (unsigned long long)refused);
  return true;
}
// ---------------- upscaler: scene phase -> post phase ----------------
// Temporal inputs: motion vectors (R16G16F, UV units, previous - current) written by the scene's opaque 3D draws into
// render-target slot 4, and the per-frame sub-pixel jitter (render pixels, Halton 2/3) applied to the scene's 3D draws.
static bool TemporalOn() { return Upscaler() == 1 || Upscaler() == 2; }
static std::map<uint32_t, HostTexture> mv_tex;
static float g_jit[2] = {0, 0};
static uint64_t g_mv_frame = ~0ull;
static float Halton(uint32_t i, uint32_t b) { float f = 1, r = 0; while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; } return r; }

// Temporal upscalers (FSR 3.1 / XeSS) plug in here; returns false when unavailable (then the bilinear blit is used).
// Applies the video-menu scale settings at a frame boundary; a change frees the EDRAM proxies (re-created at the new size).
static void RefreshScaleCfg() {
  static const char* er = getenv("NX_RESSCALE"); static const char* eu = getenv("NX_UPSCALER"); static const char* eq = getenv("NX_UPQUALITY");
  ScaleCfg c; c.out = (float)std::clamp(er ? atoi(er) : WindowResScale(), 1, 3); c.up = eu ? atoi(eu) : WindowUpscaler(); c.quality = std::clamp(eq ? atoi(eq) : WindowUpQuality(), 0, 4);
  static bool first = true;
  if (!first && !(c != g_cfg)) return;
  if (!first) { edram_targets.clear(); depth_targets.clear(); mv_tex.clear(); context->OMSetRenderTargets(0, nullptr, nullptr); BindShadowInvalidate(); bsh.rt_valid = false; }
  first = false; g_cfg = c;
  Log("nx: video scale: output x%.0f, upscaler %d, quality %d -> scene x%.3f", c.out, c.up, c.quality, RenderScale());
}
static bool UpscaleTemporal(HostTexture& src, DepthTexture& depth, int w, int h, HostTexture& dst) {
  const float R = RenderScale(), O = ResScale(); const uint32_t rw = Sz(w, R), rh = Sz(h, R), ow = Sz(w, O), oh = Sz(h, O);
  if (!src.tex || !dst.tex || !depth.srv || src.w < rw || src.h < rh || dst.w < ow || dst.h < oh) return false;
  if (!nx::up::Init(device.Get(), context.Get(), Upscaler(), rw, rh, ow, oh)) return false;
  static ComPtr<ID3D11VertexShader> vs; static ComPtr<ID3D11PixelShader> ps; static ComPtr<ID3D11RenderTargetView> drtv, mrtv; static ComPtr<ID3D11RasterizerState> rs;
  static ID3D11Texture2D* rtv_for = nullptr;
  if (rtv_for != nx::up::InDepth()) { drtv.Reset(); mrtv.Reset(); device->CreateRenderTargetView(nx::up::InDepth(), nullptr, &drtv); device->CreateRenderTargetView(nx::up::InMotion(), nullptr, &mrtv); rtv_for = nx::up::InDepth(); }
  if (!vs) {
    ComPtr<ID3DBlob> b;
    if (!Compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }", "vs_5_0", "updepth_vs", b)) return false;
    device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    if (!Compile("Texture2D<float> t : register(t0); float main(float4 p : SV_Position) : SV_Target0 { return t.Load(int3(p.xy, 0)); }", "ps_5_0", "updepth_ps", b)) return false;
    device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; device->CreateRasterizerState(&rd, &rs);
  }
  if (!vs || !ps || !drtv) return false;
  BindShadowInvalidate();
  D3D11_BOX box{0, 0, 0, rw, rh, 1};
  context->OMSetRenderTargets(0, nullptr, nullptr);
  context->CopySubresourceRegion(nx::up::InColor(), 0, 0, 0, 0, src.tex.Get(), 0, &box);
  auto mt = mv_tex.find(0);
  if (mt != mv_tex.end() && mt->second.tex && mt->second.w >= rw && mt->second.h >= rh && g_mv_frame == g_frame) context->CopySubresourceRegion(nx::up::InMotion(), 0, 0, 0, 0, mt->second.tex.Get(), 0, &box);
  else if (mrtv) { float z[4] = {}; context->ClearRenderTargetView(mrtv.Get(), z); }
  ID3D11RenderTargetView* rtv = drtv.Get(); context->OMSetRenderTargets(1, &rtv, nullptr);
  context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); context->OMSetDepthStencilState(nullptr, 0); context->RSSetState(rs.Get());
  D3D11_VIEWPORT vp{0, 0, (float)rw, (float)rh, 0, 1}; context->RSSetViewports(1, &vp);
  context->IASetInputLayout(nullptr); context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->GSSetShader(nullptr, nullptr, 0); context->VSSetShader(vs.Get(), nullptr, 0); context->PSSetShader(ps.Get(), nullptr, 0);
  ID3D11ShaderResourceView* sv = depth.srv.Get(); context->PSSetShaderResources(0, 1, &sv);
  context->Draw(3, 0);
  ID3D11ShaderResourceView* nsv = nullptr; context->PSSetShaderResources(0, 1, &nsv);
  context->OMSetRenderTargets(0, nullptr, nullptr);
  static uint64_t last = 0; const bool reset = g_frame - last > 2; last = g_frame;
  const bool ok = nx::up::Run(g_jit[0], g_jit[1], reset, 1000.f / 60.f);
  D3D11_BOX ob{0, 0, 0, ow, oh, 1}; context->CopySubresourceRegion(dst.tex.Get(), 0, 0, 0, 0, nx::up::Output(), 0, &ob);
  BindShadowInvalidate();
  static unsigned logged = 0; if (logged++ < 3) Log("nx: temporal upscale %s %ux%u -> %ux%u jitter %.3f,%.3f ok=%d", nx::up::Name(), rw, rh, ow, oh, g_jit[0], g_jit[1], (int)ok);
  return ok;
}
// Called at the HDR scene resolve: writes the scene (EDRAM proxy at RenderScale) into the ResScale proxy of the same base,
// carries the depth over (point), and switches the frame to the post phase (post-processing, composite and HUD at ResScale).
static void UpscaleScene(uint32_t base, int w, int h) {
  const float R = RenderScale(), O = ResScale();
  const DXGI_FORMAT f = GetColorTargetFormat(registers[kRB_COLOR_INFO]);
  const uint32_t dkey = registers[kRB_DEPTH_INFO] & 0xFFF;
  HostTexture& src = GetTexture(edram_targets, EdramKey(base, f), Sz(kRtW, R), Sz(kRtH, R), f);
  DepthTexture& dsrc = ScaledDepth(dkey, R);
  g_post_phase = true;
  HostTexture& dst = GetTexture(edram_targets, EdramKey(base, f), Sz(kRtW, O), Sz(kRtH, O), f);
  DepthTexture& ddst = ScaledDepth(dkey, O);
  static unsigned logged = 0; if (logged++ < 4) Log("nx: upscale scene base=%X %dx%d render x%.3f -> output x%.3f (mode %d)", base, w, h, R, O, Upscaler());
  if (!src.srv || !dst.rtv) return;
  static ComPtr<ID3D11VertexShader> vs; static ComPtr<ID3D11PixelShader> cps, dps; static ComPtr<ID3D11Buffer> cb; static ComPtr<ID3D11RasterizerState> rs;
  static ComPtr<ID3D11SamplerState> lin; static ComPtr<ID3D11DepthStencilState> dss;
  if (!vs) {
    ComPtr<ID3DBlob> b;
    if (!Compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }", "vs_5_0", "upscale_vs", b)) return;
    device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    if (Compile("Texture2D<float4> t : register(t0); SamplerState s : register(s0); cbuffer C : register(b0) { float2 k; float2 dk; }; float4 main(float4 p : SV_Position) : SV_Target0 { return t.SampleLevel(s, p.xy * k, 0); }", "ps_5_0", "upscale_ps", b))
      device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cps);
    if (Compile("Texture2D<float> t : register(t0); cbuffer C : register(b0) { float2 k; float2 dk; }; void main(float4 p : SV_Position, out float d : SV_Depth) { d = t.Load(int3(int2(p.xy * dk), 0)); }", "ps_5_0", "upscale_depth_ps", b))
      device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &dps);
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&bd, nullptr, &cb);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; device->CreateRasterizerState(&rd, &rs);
    D3D11_SAMPLER_DESC sm{}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX; device->CreateSamplerState(&sm, &lin);
    D3D11_DEPTH_STENCIL_DESC dd{}; dd.DepthEnable = TRUE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; dd.DepthFunc = D3D11_COMPARISON_ALWAYS; device->CreateDepthStencilState(&dd, &dss);
  }
  if (!vs || !cps || !dps || !cb) return;
  const bool temporal = (Upscaler() == 1 || Upscaler() == 2) && UpscaleTemporal(src, dsrc, w, h, dst);
  { D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    float k[4] = {R / (O * (float)src.w), R / (O * (float)src.h), R / O, R / O}; memcpy(m.pData, k, 16); context->Unmap(cb.Get(), 0); }
  BindShadowInvalidate();
  context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); context->RSSetState(rs.Get());
  D3D11_VIEWPORT vp{0, 0, (float)Sz(w, O), (float)Sz(h, O), 0, 1}; context->RSSetViewports(1, &vp);
  context->IASetInputLayout(nullptr); context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->GSSetShader(nullptr, nullptr, 0); context->VSSetShader(vs.Get(), nullptr, 0);
  ID3D11Buffer* c = cb.Get(); context->PSSetConstantBuffers(0, 1, &c);
  // Native AA (ratio 1): source and destination are the same proxy/depth twin. A self-copy would bind one resource as
  // SRV and RTV/DSV, D3D11 nulls the SRV and the depth becomes 0 (post fog over the whole scene), so skip it.
  if (!temporal && &src != &dst) {
    ID3D11RenderTargetView* rtv = dst.rtv.Get(); context->OMSetRenderTargets(1, &rtv, nullptr); context->OMSetDepthStencilState(nullptr, 0);
    context->PSSetShader(cps.Get(), nullptr, 0); ID3D11SamplerState* sp = lin.Get(); context->PSSetSamplers(0, 1, &sp);
    BindShadowInvalidate(); ID3D11ShaderResourceView* sv = src.srv.Get(); context->PSSetShaderResources(0, 1, &sv);
    context->Draw(3, 0);
  }
  if (dsrc.srv && ddst.dsv && &dsrc != &ddst) {
    context->OMSetRenderTargets(0, nullptr, ddst.dsv.Get()); context->OMSetDepthStencilState(dss.Get(), 0);
    context->PSSetShader(dps.Get(), nullptr, 0);
    BindShadowInvalidate(); ID3D11ShaderResourceView* sv = dsrc.srv.Get(); context->PSSetShaderResources(0, 1, &sv);
    context->Draw(3, 0);
  }
  ID3D11ShaderResourceView* nsv = nullptr; context->PSSetShaderResources(0, 1, &nsv);
  context->OMSetRenderTargets(0, nullptr, nullptr); context->OMSetDepthStencilState(nullptr, 0);
  BindShadowInvalidate();
}
static void HandleCopy() {
  ++tex_memo_epoch;
  uint32_t ctl = registers[kRB_COPY_CONTROL], base = registers[kRB_COLOR_INFO] & 0xFFF, dest = registers[kRB_COPY_DEST_BASE] & 0x1FFFFFFF;
  uint32_t command = (ctl >> 20) & 3, src = ctl & 7;
  int x0, y0, x1, y1; ResolveRegion(x0, y0, x1, y1);
  int w = x1 - x0, h = y1 - y0;
  // Arm diagnostics on the actual bloom resolve, since its frame can vary with
  // startup timing and a fixed NX_TRACE_FRAME can miss the copy entirely.
  static const bool trace_dest = getenv("NX_TRACE_DEST") != nullptr;
  if (trace_dest && dest == 0x0DC6C000) trace_frame = g_frame;
  static unsigned logged = 0;
  if (logged++ < 24 || (uint64_t)g_frame == trace_frame) Log("nx: copy src=%u cmd=%u base=%X region=%d,%d %dx%d ctl=%08X dest=%08X depth_info=%08X", src, command, base, x0, y0, w, h, ctl, dest, registers[kRB_DEPTH_INFO]);
  {  // every distinct resolve destination once (dest/size/format/pitch), to find textures built from resolves
    static std::set<uint64_t> seen_dest; uint32_t di = registers[0x231B], pitch = registers[0x231A];
    if (seen_dest.size() < 600 && seen_dest.insert(((uint64_t)dest << 32) ^ ((uint64_t)w << 20) ^ ((uint64_t)h << 6) ^ ((di >> 7) & 63)).second)
      Log("nx: RESOLVE-NEW dest=%08X region=%d,%d %dx%d cmd=%u src=%u colinfo=%08X dinfo=%08X dfmt=%u dpitch=%08X frame=%u", dest, x0, y0, w, h, command, src, registers[kRB_COLOR_INFO], di, (di >> 7) & 63, pitch, (unsigned)g_frame);
  }
  // Resolve to guest memory, as Xenia does for every resolve; here only k_16_16_16_16 -> k_16_16_16_16, which Fable III
  // uses to bake terrain/floor textures (DXT1 blocks rendered as 64-bit pixels, resolved tile by tile into the DXT1
  // texture and its mips, e.g. 4096x2048 at 0C8F6000). Host-only resolves left those textures all zero (black floor).
  if (command != 3 && dest && w > 0 && h > 0 && src <= 3 && ((registers[kRB_COLOR_INFO] >> 16) & 0xF) == 5 &&
      ((registers[0x231B] >> 7) & 63) == 26 && !GetColorTargetNoRwb()) {
    HostTexture& rt = GetTexture(edram_targets, EdramKey(base, GetColorTargetFormat(registers[kRB_COLOR_INFO])), Sz(kRtW, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), Sz(kRtH, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), GetColorTargetFormat(registers[kRB_COLOR_INFO]));
    if (rt.tex && rt.fmt == DXGI_FORMAT_R32G32B32A32_FLOAT && x0 >= 0 && y0 >= 0 && (uint32_t)(x0 + w) <= rt.w && (uint32_t)(y0 + h) <= rt.h && BakeResolveGpu(rt, x0, y0, w, h, dest)) {
      ev_bake_seen = true;
    } else if (rt.tex && rt.fmt == DXGI_FORMAT_R32G32B32A32_FLOAT && x0 >= 0 && y0 >= 0 && (uint32_t)(x0 + w) <= rt.w && (uint32_t)(y0 + h) <= rt.h) {
      static ComPtr<ID3D11Texture2D> stg; static uint32_t sw = 0, sh = 0;
      if (!stg || sw < (uint32_t)w || sh < (uint32_t)h) {
        stg.Reset(); sw = std::max(sw, (uint32_t)w); sh = std::max(sh, (uint32_t)h);
        D3D11_TEXTURE2D_DESC d{}; d.Width = sw; d.Height = sh; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; device->CreateTexture2D(&d, nullptr, &stg);
      }
      D3D11_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1};
      D3D11_MAPPED_SUBRESOURCE m;
      if (stg) { context->CopySubresourceRegion(stg.Get(), 0, 0, 0, 0, rt.tex.Get(), 0, &box); }
      if (stg && SUCCEEDED(context->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        uint32_t dinfo = registers[0x231B], endian = dinfo & 7, pitch = registers[0x231A] & 0x3FFF;
        uint8_t* dst = GetMemory().phys_base() + dest;
        // EDRAM k_16_16_16_16 holds -32..32; the copy scales by 2^exp_bias and converts to the dest number format
        // (Fable III's bakes: dinfo 000A6D01 = SINT, exp_bias 10 -> the raw integer, as the ReX fix).
        uint32_t nt = (dinfo >> 13) & 7; int eb = (int)((dinfo >> 16) & 63); if (eb & 32) eb -= 64; float sc = ldexpf(1.0f, eb);
        auto sn = [nt, sc](float f) {
          f = std::clamp(f, -32.0f, 32.0f) * sc;
          int32_t v;
          if (nt == 3) v = std::clamp((int32_t)lrintf(f), -32768, 32767);
          else if (nt == 2) v = std::clamp((int32_t)lrintf(f), 0, 65535);
          else if (nt == 1) v = (int32_t)lrintf(std::clamp(f, -1.0f, 1.0f) * 32767.0f);
          else v = (int32_t)lrintf(std::clamp(f, 0.0f, 1.0f) * 65535.0f);
          return (uint32_t)(uint16_t)v;
        };
        uint32_t maxoff = 0, nzpx = 0;
        for (int y = 0; y < h; ++y) {
          const float* row = (const float*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
          for (int x = 0; x < w; ++x) {
            const float* p = row + x * 4;
            uint32_t lo = sn(p[0]) | (sn(p[1]) << 16), hi = sn(p[2]) | (sn(p[3]) << 16);
            if (endian == 4) { uint64_t v = __builtin_bswap64(((uint64_t)hi << 32) | lo); lo = (uint32_t)v; hi = (uint32_t)(v >> 32); }
            else { lo = Swap32(lo, endian); hi = Swap32(hi, endian); }
            uint32_t off = (uint32_t)TiledOffset2D(x, y, pitch, 3);
            memcpy(dst + off, &lo, 4); memcpy(dst + off + 4, &hi, 4); maxoff = std::max(maxoff, off + 8); nzpx += (lo | hi) != 0;
          }
        }
        context->Unmap(stg.Get(), 0);
        uint32_t lo_a = dest, hi_a = dest + maxoff;
        for (auto& [key, gt] : tex_cache) if ((gt.extent && gt.base < hi_a && lo_a < gt.base + gt.extent) || (gt.mextent && gt.mbase < hi_a && lo_a < gt.mbase + gt.mextent))
          if (!TexPatchResolve(gt, dest, w, h, pitch)) {
            static std::set<uint64_t> told; if (gt.srv && told.size() < 30 && told.insert(((uint64_t)gt.hb_addr << 32) ^ gt.hm_addr ^ ((uint64_t)gt.block << 60)).second)
              Log("nx: resolve patch refused: dest=%08X %dx%d pitch=%u tex base=%08X mips=%08X patchable=%d B=%u lv0 pitch=%u hash=%d defer=%u", dest, w, h, pitch, gt.hb_addr, gt.hm_addr, (int)gt.patchable, gt.block, gt.lay[0].pitch, gt.hash != 0, gt.defer);
            gt.hash = 0; gt.hash_c = 0; gt.checked = 0xFFFFFFFF; }
        resolved_to_memory.insert(dest);
        static unsigned wl = 0; if (wl++ < 40) Log("nx: resolve->memory dest=%08X %dx%d pitch=%u endian=%u nt=%u eb=%d bytes=%X nonzero=%u/%d", dest, w, h, pitch, endian, nt, eb, maxoff, nzpx, w * h);
      }
    }
  }
  if (command != 3 && dest && w > 0 && h > 0) {
    if (src <= 3 && Upscaler() && !g_post_phase && w >= 1280 && h >= 720 && x0 == 0 && y0 == 0) {
      auto ct = edram_content_cfmt.find(base);
      if (ct != edram_content_cfmt.end() && (ct->second == 3 || ct->second == 12)) UpscaleScene(base, w, h);  // HDR scene (7e3)
    }
    if (src <= 3) {
      HostTexture& rt = GetTexture(edram_targets, EdramKey(base, GetColorTargetFormat(registers[kRB_COLOR_INFO])), Sz(kRtW, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), Sz(kRtH, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), GetColorTargetFormat(registers[kRB_COLOR_INFO]));
      // Scaled resolve: large colour copies from a scaled target keep the scaled image (sampled with normalized UVs;
      // texel offsets/vPos are corrected in the shaders). Small ones are written back to memory and stay 1x.
      const float rts = TargetScale(rt.fmt), dsc = (rts != 1.f && w >= 640 && w * h > 320 * 184) ? rts : 1.f;
      HostTexture& dst = GetTexture(resolved, dest, Sz(w, dsc), Sz(h, dsc)); dst.rs = dsc;
      const int hx0 = (int)lroundf(x0 * rts), hy0 = (int)lroundf(y0 * rts); const uint32_t hw = Sz(w, rts), hh = Sz(h, rts);
      resolve_seq[dest & 0x1FFFFFFF] = ++resolve_counter;
      static const bool noswap = getenv("NX_NORESOLVESWAP") != nullptr;
      bool swap = !noswap && ((registers[0x231B] >> 24) & 1);  // RB_COPY_DEST_INFO.copy_dest_swap
      if (swap) swapped_resolves.insert(dest); else swapped_resolves.erase(dest);
      uint32_t dinfo = registers[0x231B], dfmt = (dinfo >> 7) & 63;
      int bias = (int)((dinfo >> 16) & 63); if (bias & 32) bias -= 64;
      static const bool nopack = getenv("NX_NORESOLVEPACK") != nullptr;
      int pack = nopack ? 0 : (dfmt == 2 || dfmt == 6 || dfmt == 10 || dfmt == 14) ? 1 : (dfmt == 7) ? 2 : 0;  // k_8, k_8_8_8_8, k_8_8, k_8_8_8_8_A, k_2_10_10_10
      uint32_t src_cfmt = (registers[kRB_COLOR_INFO] >> 16) & 0xF;
      // Tiles written as 7e3 float but resolved as 10:10:10:2 unorm: reinterpret the bits (the game's HDR encoding).
      auto cit = edram_content_cfmt.find(base);
      static const bool no7e3 = getenv("NX_NO7E3") != nullptr;
      bool f7e3 = !no7e3 && (src_cfmt == 2 || src_cfmt == 10) && cit != edram_content_cfmt.end() && (cit->second == 3 || cit->second == 12);
      float scale = (nopack || !bias) ? 1.f : ldexpf(1.f, bias);
      if ((uint64_t)g_frame == trace_frame && (dest == 0x056DC000 || dest == 0x0DC6C000 || dest == 0x0DCA8000 || dest == 0x016A4000)) {
        Log("nx: RESOLVE-STATE dest=%08X sourceBase=%X sourceFmt=%u contentFmt=%d f7e3=%d dstInfo=%08X dstFmt=%u swap=%d bias=%d pack=%d scale=%g",dest,base,src_cfmt,cit != edram_content_cfmt.end() ? (int)cit->second : -1,(int)f7e3,dinfo,dfmt,(int)swap,bias,pack,scale);
        LogTextureSamples(rt.tex.Get(), "source-before-resolve", (uint32_t)w, (uint32_t)h);
      }
      if (rt.tex && dst.tex && rts != dsc)  // scaled target -> 1x destination: one sample per guest pixel
        ResolveColorConvert(rt, x0, y0, w, h, dst, swap, pack, scale, dfmt == 2, f7e3, rts);
      else if (rt.tex && dst.tex && (swap || pack || f7e3 || scale != 1.f || rt.fmt != dst.fmt)) ResolveColorConvert(rt, hx0, hy0, (int)hw, (int)hh, dst, swap, pack, scale, dfmt == 2, f7e3);  // k_8 + swap takes source alpha (Xenia)
      else if (rt.tex && dst.tex) { D3D11_BOX box{(UINT)hx0, (UINT)hy0, 0, std::min((UINT)hx0 + hw, rt.w), std::min((UINT)hy0 + hh, rt.h), 1}; context->CopySubresourceRegion(dst.tex.Get(), 0, 0, 0, 0, rt.tex.Get(), 0, &box); }
      // Capture the actual scene texture consumed downstream, immediately after
      // the 056DC000 resolve. This is deliberately inside the resolve path so it
      // doesn't depend on which address GraphicsPresent later displays.
      static bool dumped_scene_resolve = false;
      if (dest == 0x056DC000 && !dumped_scene_resolve && dst.tex && w == 1280 && h == 720) {
        D3D11_TEXTURE2D_DESC sd{}; dst.tex->GetDesc(&sd);
        if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && sd.Width >= (UINT)w && sd.Height >= (UINT)h) {
          D3D11_TEXTURE2D_DESC stage = sd; stage.Usage = D3D11_USAGE_STAGING; stage.BindFlags = 0; stage.CPUAccessFlags = D3D11_CPU_ACCESS_READ; stage.MiscFlags = 0;
          ComPtr<ID3D11Texture2D> staging; D3D11_MAPPED_SUBRESOURCE map;
          if (SUCCEEDED(device->CreateTexture2D(&stage, nullptr, &staging))) {
            context->CopyResource(staging.Get(), dst.tex.Get());
            if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
              std::ofstream dump(CaptureDirectory() / "scene_resolve_056DC000.rgba16f", std::ios::binary);
              double sum = 0.0; uint64_t count = (uint64_t)w * h * 3, clipped = 0; float max_channel = 0.f;
              const uint32_t pts[][2] = {{300,550},{900,250},{1000,100},{640,400},{520,190}};
              char samples[480] = {}; size_t used = 0;
              auto half_to_float = [](uint16_t v) { uint32_t e=(v>>10)&31,m=v&1023; float f=e==0?m/1024.f*6.103515625e-5f:(e==31?(m?NAN:INFINITY):(1.f+m/1024.f)*ldexpf(1.f,(int)e-15)); return (v&0x8000)?-f:f; };
              for (int y = 0; y < h; ++y) {
                const uint8_t* row = (const uint8_t*)map.pData + (size_t)y * map.RowPitch;
                dump.write((const char*)row, (std::streamsize)w * 8);
                const uint16_t* px = (const uint16_t*)row;
                for (int x = 0; x < w; ++x) for (int c = 0; c < 3; ++c) { float v=half_to_float(px[x*4+c]); sum+=v; max_channel=std::max(max_channel,v); clipped += v >= 0.999f; }
              }
              for (const auto& p : pts) { const uint16_t* q=(const uint16_t*)((const uint8_t*)map.pData+(size_t)p[1]*map.RowPitch)+p[0]*4; used += (size_t)snprintf(samples+used,sizeof(samples)-used," (%u,%u)=%.4g,%.4g,%.4g",p[0],p[1],half_to_float(q[0]),half_to_float(q[1]),half_to_float(q[2])); }
              context->Unmap(staging.Get(), 0);
              if (dump.good()) { dumped_scene_resolve = true; Log("nx: captured post-resolve scene 056DC000 frame=%u %ux%u meanRGB=%.5g max=%.5g clipped=%.2f%%%s",g_frame,w,h,sum/count,max_channel,100.0*clipped/count,samples); }
            }
          }
        }
      }
      if ((uint64_t)g_frame == trace_frame && (dest == 0x056DC000 || dest == 0x0DC6C000 || dest == 0x0DCA8000 || dest == 0x016A4000)) LogTextureSamples(dst.tex.Get(), "destination-after-resolve", (uint32_t)w, (uint32_t)h);
      ++res_gen[dest & 0x1FFFFFFF];
      if ((uint64_t)g_frame == evlog_frame) {
        unsigned n = evlog_n++;
        Log("nx: EV %04u COPY dest=%08X %dx%d at %d,%d base=%X srcfmt=%u content=%d f7e3=%d dinfo=%08X ctl=%08X surf=%08X clear=%08X pack=%d swap=%d", n, dest, w, h, x0, y0, base, src_cfmt,
            cit != edram_content_cfmt.end() ? (int)cit->second : -1, (int)f7e3, dinfo, ctl, registers[kRB_SURFACE_INFO], registers[kRB_COLOR_CLEAR], pack, (int)swap);
        if (dst.tex && w <= 1280 && h <= 720) { char nm[64];
          if (!ev_dir.empty()) { snprintf(nm, sizeof nm, "ev_%04u_copy_%08X.bmp", n, dest); DumpThumb(dst.tex.Get(), Sz((uint32_t)w, dst.rs), Sz((uint32_t)h, dst.rs), nm); }
          else { snprintf(nm, sizeof nm, "ev_%04u_copy_%08X.raw", n, dest); DumpRawTex(dst.tex.Get(), nm); } }
      }
      static const bool nowb = getenv("NX_NORESOLVEWB") != nullptr;
      if (!nowb && rt.tex && dst.tex && w * h <= 320 * 184) ResolveWriteBack(dst, dest, w, h, dinfo);
      // A full-frame GPU readback stalls the PM4 consumer until the GPU reaches
      // the copy. Keep resolve diagnostics opt-in; tracing every resolve can
      // stall the intro long enough to trigger a device hang.
      static const bool trace_res = getenv("NX_TRACE_RESOLVES") != nullptr;
      if (rt.tex && dst.tex && trace_res && (uint64_t)g_frame == trace_frame) {
        static int rn = 0;
        if (rn < 80) { char nm[64]; snprintf(nm, sizeof nm, "res_%02d_%08X_%dx%d.bmp", rn++, dest, w, h); DumpTexture(dst.tex.Get(), nm); }
      }
    } else if (src == 4) {
      ResolveDepth(x0, y0, w, h, dest); ++res_gen[dest & 0x1FFFFFFF];
    }
  }
  if (ctl & 0x100) {  // color clear
    HostTexture& rt = GetTexture(edram_targets, EdramKey(base, GetColorTargetFormat(registers[kRB_COLOR_INFO])), Sz(kRtW, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), Sz(kRtH, TargetScale(GetColorTargetFormat(registers[kRB_COLOR_INFO]))), GetColorTargetFormat(registers[kRB_COLOR_INFO]));
    uint32_t c = registers[kRB_COLOR_CLEAR];
    float v[4] = {(c & 255) / 255.f, ((c >> 8) & 255) / 255.f, ((c >> 16) & 255) / 255.f, ((c >> 24) & 255) / 255.f};
    uint32_t cfmt = (registers[kRB_COLOR_INFO] >> 16) & 0xF;
    if (cfmt == 2 || cfmt == 10) {  // 2_10_10_10: packed unorm
      v[0] = (c & 1023) / 1023.f; v[1] = ((c >> 10) & 1023) / 1023.f; v[2] = ((c >> 20) & 1023) / 1023.f; v[3] = (c >> 30) / 3.f;
    } else if (cfmt == 3 || cfmt == 12) {  // 2_10_10_10_FLOAT: packed 7e3 floats
      auto f7e3 = [](uint32_t f) { f &= 0x3FF; if (!f) return 0.f; uint32_t m = f & 0x7F, e = (f >> 7) & 7; if (!e) { e = 1; while (!(m & 0x80)) { --e; m <<= 1; } m &= 0x7F; } uint32_t b = ((e + 124) << 23) | (m << 16); float r; memcpy(&r, &b, 4); return r; };
      v[0] = f7e3(c); v[1] = f7e3(c >> 10); v[2] = f7e3(c >> 20); v[3] = (c >> 30) / 3.f;
    }
    if ((uint64_t)g_frame == trace_frame) Log("nx: copy color clear fmt=%u value=%08X -> %g %g %g %g", cfmt, c, v[0], v[1], v[2], v[3]);
    if (rt.rtv) { context->ClearRenderTargetView(rt.rtv.Get(), v); edram_content_cfmt[base] = cfmt; }
    if ((uint64_t)g_frame == evlog_frame) Log("nx: EV %04u CLEAR base=%X cfmt=%u value=%08X -> %g %g %g %g", evlog_n++, base, cfmt, c, v[0], v[1], v[2], v[3]);
  }
  if (ctl & 0x200) {  // depth clear
    DepthTexture& dp = ScaledDepth(registers[kRB_DEPTH_INFO] & 0xFFF, CurScale());
    uint32_t dc = registers[0x231D];
    float d = ((registers[kRB_DEPTH_INFO] >> 16) & 1) ? Float20e4To32(dc >> 8) : (dc >> 8) / 16777215.f;
    if (dp.dsv) context->ClearDepthStencilView(dp.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, std::clamp(d, 0.f, 1.f), dc & 255);
    for (auto tw = depth_targets.begin(); tw != depth_targets.end(); ++tw) { if ((tw->first & 0xFFFFF) != (registers[kRB_DEPTH_INFO] & 0xFFF) || &tw->second == &dp) continue;
      if (tw->second.dsv) context->ClearDepthStencilView(tw->second.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, std::clamp(d, 0.f, 1.f), dc & 255); }
    if ((uint64_t)g_frame == evlog_frame && !ev_dir.empty()) EvDepthGrid(evlog_n, registers[kRB_DEPTH_INFO] & 0xFFF, dp.tex.Get());  // recorded under the next event's number
  }
}

static void DumpTexture(ID3D11Texture2D* tex, const char* name) {
  D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st; D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(device->CreateTexture2D(&d, nullptr, &st))) return;
  context->CopyResource(st.Get(), tex);
  if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  std::vector<uint8_t> bgr(d.Width * d.Height * 3);
  auto h2f = [](uint16_t h) { uint32_t e = (h >> 10) & 31, mnt = h & 1023; float v = e == 0 ? mnt / 1024.f * 6.1035e-5f : (e == 31 ? 65504.f : (1.f + mnt / 1024.f) * exp2f((float)e - 15.f)); return (h >> 15) ? -v : v; };
  for (uint32_t y = 0; y < d.Height; ++y) for (uint32_t x = 0; x < d.Width; ++x) {
    uint8_t* o = &bgr[((d.Height - 1 - y) * d.Width + x) * 3];
    if (d.Format == DXGI_FORMAT_R24G8_TYPELESS) {
      uint32_t raw = *(const uint32_t*)((const uint8_t*)m.pData + y * m.RowPitch + x * 4); float dv = (raw & 0xFFFFFF) / 16777215.f;
      uint8_t g = (uint8_t)(std::clamp(dv, 0.f, 1.f) * 255.f + 0.5f); o[0] = o[2] = g; o[1] = (uint8_t)(raw >> 24);  // G = stencil
    } else if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
      const uint16_t* p = (const uint16_t*)((const uint8_t*)m.pData + y * m.RowPitch + x * 8);
      for (int c = 0; c < 3; ++c) o[2 - c] = (uint8_t)(std::clamp(h2f(p[c]), 0.f, 1.f) * 255.f + 0.5f);
    } else {
      const uint8_t* p = (const uint8_t*)m.pData + y * m.RowPitch + x * 4;
      o[0] = p[2]; o[1] = p[1]; o[2] = p[0];
    }
  }
  if (d.Format == DXGI_FORMAT_R24G8_TYPELESS) {
    const uint32_t pts[7][2] = {{300, 550}, {900, 250}, {1000, 100}, {640, 400}, {520, 190}, {100, 100}, {500, 300}}; char b[400]; std::string o;
    for (auto& pt : pts) { uint32_t raw = *(const uint32_t*)((const uint8_t*)m.pData + pt[1] * m.RowPitch + pt[0] * 4); snprintf(b, sizeof b, " (%u,%u)=%.9f s%u", pt[0], pt[1], (raw & 0xFFFFFF) / 16777215.0, raw >> 24); o += b; }
    Log("nx: DEPTHSTAT %s%s", name, o.c_str());
  }
  if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && d.Width >= 1000) {
    auto at = [&](uint32_t x, uint32_t y, float* v) { const uint16_t* p = (const uint16_t*)((const uint8_t*)m.pData + y * m.RowPitch + x * 8); for (int c = 0; c < 4; ++c) v[c] = h2f(p[c]); };
    const uint32_t pts[5][2] = {{300, 550}, {900, 250}, {1000, 100}, {640, 400}, {520, 190}}; char b[400]; std::string o;
    for (auto& pt : pts) { float v[4]; at(pt[0], pt[1], v); snprintf(b, sizeof b, " (%u,%u)=%g %g %g %g", pt[0], pt[1], v[0], v[1], v[2], v[3]); o += b; }
    uint64_t nneg = 0, nbig = 0, nzero = 0, n = 0; for (uint32_t y = 0; y < 720 && y < d.Height; ++y) for (uint32_t x = 0; x < 1280 && x < d.Width; ++x) { float v[4]; at(x, y, v); ++n; if (v[0] < 0 || v[1] < 0 || v[2] < 0) ++nneg; else if (v[0] > 1 || v[1] > 1 || v[2] > 1) ++nbig; else if (v[0] == 0 && v[1] == 0 && v[2] == 0) ++nzero; }
    Log("nx: DUMPSTAT %s%s neg=%llu big=%llu zero=%llu of %llu", name, o.c_str(), (unsigned long long)nneg, (unsigned long long)nbig, (unsigned long long)nzero, (unsigned long long)n);
    // Preserve unclamped HDR values for offline comparison with RenderDoc captures.
    std::string raw_name(name);
    size_t ext = raw_name.rfind('.');
    if (ext != std::string::npos) raw_name.resize(ext);
    raw_name += ".rgba16f";
    std::ofstream raw(EvDir() / raw_name, std::ios::binary);
    for (uint32_t y = 0; y < d.Height; ++y) {
      const uint8_t* row = (const uint8_t*)m.pData + y * m.RowPitch;
      raw.write((const char*)row, (std::streamsize)d.Width * 8);
    }
  }
  context->Unmap(st.Get(), 0);
  std::ofstream f(EvDir() / name, std::ios::binary);
  uint32_t sz = 54 + (uint32_t)bgr.size(); uint8_t hdr[54] = {'B','M'}; memcpy(hdr + 2, &sz, 4); uint32_t off = 54, bi = 40, w = d.Width, h = d.Height; uint16_t pl = 1, bp = 24;
  memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
  f.write((char*)hdr, 54); f.write((char*)bgr.data(), bgr.size());
}
// ---------------- memory export (eA/eM) ----------------
// Xenos vertex shaders can write to memory ("memexport"). Fable III uses it for the adaptive tessellation edge factors
// of the terrain/sea (VS A7F1CB89: 28 patches per draw -> k_32_32_32_32_FLOAT at the patch-draw index buffer) and for
// particles. Without it the factors stay 1.0 (level 2) while the layer passes use level 16, so the layers fail the
// GEQUAL depth test in wave-shaped patches. Each memexport draw is replayed with a stream-out variant of the VS; the
// records are read back lazily and packed/stored exactly like Xenia's DxbcShaderTranslator::ExportToMemory.
namespace {
// Readback staging shared by the memexport passes of a frame: one Map reads them all (each Map of a staging resource
// costs ~0.4 ms on the CP even when the GPU is done - it syncs with the driver's submission thread).
struct MexStage { ComPtr<ID3D11Buffer> buf; uint32_t cap = 0, used = 0, frame = 0; bool closed = false, ready = false; ComPtr<ID3D11Query> done; };
std::vector<std::shared_ptr<MexStage>> mex_stage_pool; std::shared_ptr<MexStage> mex_stage_cur;
static void MexStageClose() { if (mex_stage_cur) { mex_stage_cur->closed = true; mex_stage_cur->done = GpuEventMark(); mex_stage_cur.reset(); } }
static std::shared_ptr<MexStage> MexStageFor(uint32_t bytes) {
  if (mex_stage_cur && (mex_stage_cur->frame != g_frame || mex_stage_cur->used + bytes > mex_stage_cur->cap)) MexStageClose();
  if (!mex_stage_cur) {
    for (size_t i = 0; i < mex_stage_pool.size(); ++i) if (mex_stage_pool[i]->cap >= bytes) { mex_stage_cur = mex_stage_pool[i]; mex_stage_pool.erase(mex_stage_pool.begin() + i); break; }
    if (!mex_stage_cur) {
      auto st = std::make_shared<MexStage>(); D3D11_BUFFER_DESC d{}; d.ByteWidth = std::max(bytes, 4u << 20); d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(device->CreateBuffer(&d, nullptr, &st->buf))) return nullptr;
      st->cap = d.ByteWidth; mex_stage_cur = st;
    }
    mex_stage_cur->used = 0; mex_stage_cur->frame = g_frame; mex_stage_cur->closed = mex_stage_cur->ready = false; GpuEventPut(mex_stage_cur->done);
  }
  return mex_stage_cur;
}
struct MexPending { std::shared_ptr<MexStage> stage; uint32_t off = 0; uint32_t count; uint64_t vs; uint64_t frame;
                    bool exact = false; std::vector<std::pair<uint32_t, uint32_t>> ranges;  /* Xenia AddMemExportRanges */ bool shm_patched = false; ComPtr<ID3D11Buffer> gbuf; ComPtr<ID3D11ShaderResourceView> gsrv; uint64_t seq = 0; std::vector<uint32_t> cpu_recs; ComPtr<ID3D11Query> done; };
uint64_t mex_seq = 0;
std::unordered_map<uint64_t, int> mex_gpu_cap;  // VS hash -> 1: every store so far in a format the GPU patch packs, -1: not
std::deque<MexPending> mex_pending;
std::map<uint64_t, std::pair<uint32_t, uint32_t>> mex_range;  // VS hash -> union of guest ranges it has written
// VS hash -> the distinct ranges its passes wrote (up to 16; merged when they touch). A pass's own range is only known
// once its results are read back, so a pending pass is assumed to write one of the ranges its shader wrote before.
// The union alone was too coarse: the occlusion VS 597113F4 rotates between flag buffers far apart, and the hull
// between them covered textures and vertex buffers that then waited for it every frame. NX_MEXUNION=1 = union only.
// Only for shaders whose destinations repeat: a shader that wrote a range not seen before in the last 300 frames
// (skinning passes AB61BD37/F7517CD4 write into the dynamic vertex ring at a new offset every frame) is "roaming" and
// keeps the union, so its pending passes are still waited for / GPU-patched wherever they may land.
std::map<uint64_t, std::vector<std::pair<uint32_t, uint32_t>>> mex_ranges;
std::map<uint64_t, uint32_t> mex_range_new;  // VS -> g_frame of its last new (unmerged) range
static void MexRangeAdd(uint64_t vs, uint32_t lo, uint32_t hi) {
  auto& v = mex_ranges[vs];
  for (auto& r : v) if (lo <= r.second && r.first <= hi) { r.first = std::min(r.first, lo); r.second = std::max(r.second, hi); return; }
  mex_range_new[vs] = g_frame;
  if (v.size() >= 16) { auto u = mex_range[vs]; u.first = std::min(u.first, lo); u.second = std::max(u.second, hi); v.assign(1, u); return; }
  v.push_back({lo, hi});
  static unsigned n = 0; if (n++ < 40) Log("nx: memexport vs=%016llX new range %08X-%08X (%zu known)", (unsigned long long)vs, lo, hi, v.size());
}
static bool mex_guard_union = false;  // set around guest-CPU syncs: a pass writing a buffer not seen yet must still be waited for
static bool MexMayWrite(const MexPending& p, uint32_t addr, uint32_t size) {  // false: the pass cannot write [addr, addr+size)
  static const bool noexact = getenv("NX_MEXNOEXACT") != nullptr;
  if (p.exact && !noexact) {  // as Xenia: the ranges of the pass's own stream constants
    for (auto& r : p.ranges) if (r.first < addr + size && addr < r.second) return true;
    return false;
  }
  uint64_t vs = p.vs;
  static const bool union_only = getenv("NX_MEXUNION") != nullptr;
  auto it = mex_range.find(vs);
  if (it == mex_range.end()) return true;  // unknown destination (first run of this VS): assume overlap
  if (!(it->second.first < addr + size && addr < it->second.second)) return false;
  if (union_only || mex_guard_union) return true;
  auto nf = mex_range_new.find(vs);
  if (nf == mex_range_new.end() || g_frame - nf->second < 300) return true;  // roaming or still learning: union
  auto rs = mex_ranges.find(vs);
  if (rs == mex_ranges.end()) return true;
  for (auto& r : rs->second) if (r.first < addr + size && addr < r.second) return true;
  return false;
}
ComPtr<ID3D11Buffer> mex_so, mex_ib, mex_cb_misc; uint32_t mex_so_cap = 0, mex_ib_cap = 0;
constexpr uint32_t kMexStride = 100;  // eA, eM0..4 (float4 each) + eM-written mask

static uint16_t MexF32ToF16(float f) {  // IEEE half, round to nearest even
  uint32_t x; memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000, ex = (x >> 23) & 0xFF, m = x & 0x7FFFFF;
  if (ex == 0xFF) return (uint16_t)(sign | 0x7C00 | (m ? 0x200 : 0));
  int32_t e = (int32_t)ex - 127 + 15;
  if (e >= 31) return (uint16_t)(sign | 0x7C00);
  if (e <= 0) {
    if (e < -10) return (uint16_t)sign;
    m |= 0x800000; uint32_t sh = (uint32_t)(14 - e), hm = m >> sh, rem = m & ((1u << sh) - 1), half = 1u << (sh - 1);
    if (rem > half || (rem == half && (hm & 1))) ++hm;
    return (uint16_t)(sign | hm);
  }
  uint32_t hm = m >> 13, rem = m & 0x1FFF, h = sign | ((uint32_t)e << 10) | hm;
  if (rem > 0x1000 || (rem == 0x1000 && (hm & 1))) ++h;
  return (uint16_t)h;
}
static uint32_t MexF16Ext(float v) {  // Xenia Float32ToF16ExtendedRange: no NaN/Inf, exponent 31 is finite (max 131008)
  if (v != v) v = 0.f;
  uint16_t h = MexF32ToF16(v);
  if ((h & 0x7C00) == 0x7C00) h = (uint16_t)(MexF32ToF16(std::min(std::max(v, -131008.f), 131008.f) * 0.5f) + 0x400);
  return h;
}
// Packs eM# for the export colour format; returns log2 of the element size in bytes, or -1 for unknown formats.
static int MexPack(uint32_t fmt, bool sgn, bool integer, const uint32_t in[4], uint32_t o[4]) {
  using CF = xe::ColorFormat;
  float v[4]; memcpy(v, in, 16); memcpy(o, in, 16);
  auto pack = [&](int w0, int w1, int w2, int w3) {
    int wd[4] = {w0, w1, w2, w3}; uint32_t x = 0, off = 0;
    for (int i = 0; i < 4; ++i) {
      int w = wd[i]; if (!w) continue;
      float f = v[i] != v[i] ? 0.f : v[i]; uint32_t bits;
      if (sgn) {
        if (integer) { float mx = float((1u << (w - 1)) - 1); f = std::min(std::max(f, -1.f - mx), mx); }
        else { f = std::min(std::max(f, -1.f), 1.f); if (w > 2) f *= float((1u << (w - 1)) - 1); }
        f += std::copysign(0.5f, f); bits = (uint32_t)(int32_t)f;
      } else {
        if (integer) f = std::min(std::max(f, 0.f), float((1u << w) - 1));
        else { f = std::min(std::max(f, 0.f), 1.f); if (w > 1) f *= float((1u << w) - 1); }
        bits = (uint32_t)(f + 0.5f);
      }
      x |= (bits & ((1u << w) - 1)) << off; off += w;
    }
    o[0] = x;
  };
  switch ((CF)fmt) {
    case CF::k_8: case CF::k_8_A: case CF::k_8_B: pack(8, 0, 0, 0); return 0;
    case CF::k_1_5_5_5: pack(5, 5, 5, 1); return 1;
    case CF::k_5_6_5: pack(5, 6, 5, 0); return 1;
    case CF::k_6_5_5: pack(5, 5, 6, 0); return 1;
    case CF::k_8_8_8_8: case CF::k_8_8_8_8_A: case CF::k_8_8_8_8_AS_16_16_16_16: pack(8, 8, 8, 8); return 2;
    case CF::k_2_10_10_10: case CF::k_2_10_10_10_AS_16_16_16_16: pack(10, 10, 10, 2); return 2;
    case CF::k_8_8: pack(8, 8, 0, 0); return 1;
    case CF::k_4_4_4_4: pack(4, 4, 4, 4); return 1;
    case CF::k_10_11_11: case CF::k_10_11_11_AS_16_16_16_16: pack(11, 11, 10, 0); return 2;
    case CF::k_11_11_10: case CF::k_11_11_10_AS_16_16_16_16: pack(10, 11, 11, 0); return 2;
    case CF::k_16: pack(16, 0, 0, 0); return 1;
    case CF::k_16_16: pack(16, 16, 0, 0); return 2;
    case CF::k_16_16_16_16: {
      uint32_t q[4];
      for (int i = 0; i < 4; ++i) {
        float f = v[i] != v[i] ? 0.f : v[i];
        if (sgn) { f = integer ? std::min(std::max(f, -32768.f), 32767.f) : std::min(std::max(f, -1.f), 1.f) * 32767.f; f += std::copysign(0.5f, f); q[i] = (uint32_t)(int32_t)f; }
        else { f = integer ? std::min(std::max(f, 0.f), 65535.f) : std::min(std::max(f, 0.f), 1.f) * 65535.f; q[i] = (uint32_t)(f + 0.5f); }
      }
      o[0] = (q[0] & 0xFFFF) | (q[1] << 16); o[1] = (q[2] & 0xFFFF) | (q[3] << 16); return 3;
    }
    case CF::k_16_FLOAT: o[0] = MexF16Ext(v[0]); return 1;
    case CF::k_16_16_FLOAT: o[0] = MexF16Ext(v[0]) | (MexF16Ext(v[1]) << 16); return 2;
    case CF::k_16_16_16_16_FLOAT: o[0] = MexF16Ext(v[0]) | (MexF16Ext(v[1]) << 16); o[1] = MexF16Ext(v[2]) | (MexF16Ext(v[3]) << 16); return 3;
    case CF::k_32_FLOAT: return 2;
    case CF::k_32_32_FLOAT: return 3;
    case CF::k_32_32_32_32_FLOAT: return 4;
    default: return -1;
  }
}
static bool MexGpuFormat(uint32_t fmt) {  // formats MexPatchGpu's compute shader packs exactly as MexPack (4+ bytes)
  using CF = xe::ColorFormat;
  switch ((CF)fmt) {
    case CF::k_8_8_8_8: case CF::k_8_8_8_8_A: case CF::k_8_8_8_8_AS_16_16_16_16: case CF::k_2_10_10_10: case CF::k_2_10_10_10_AS_16_16_16_16:
    case CF::k_10_11_11: case CF::k_10_11_11_AS_16_16_16_16: case CF::k_11_11_10: case CF::k_11_11_10_AS_16_16_16_16: case CF::k_16_16:
    case CF::k_16_16_16_16: case CF::k_32_FLOAT: case CF::k_32_32_FLOAT: case CF::k_32_32_32_32_FLOAT:
    case CF::k_16_16_FLOAT: case CF::k_16_16_16_16_FLOAT: return true;
    // Sub-dword stores: read-modify-write of the bytes in the dword (atomic and/or), as the CPU memcpy of the low bytes.
    case CF::k_8: case CF::k_8_A: case CF::k_8_B: case CF::k_1_5_5_5: case CF::k_5_6_5: case CF::k_6_5_5: case CF::k_8_8:
    case CF::k_4_4_4_4: case CF::k_16: case CF::k_16_FLOAT: { static const bool no8 = getenv("NX_NOMEX8PATCH") != nullptr; return !no8; }
    default: return false;
  }
}
// Xenia draw_util::AddMemExportRanges: each stream constant of the VS gives [base, base + count * element size).
// Constants not set up (validity bits) are skipped as Xenia does; unknown eA forms / formats leave the pass inexact.
static void MexStreamRanges(ShaderEntry* vse, MexPending& p) {
  if (!vse->t.mex_consts_ok || vse->t.mex_consts.empty()) return;
  uint32_t cbase = Reg(kSQ_VS_CONST) & 0x1FF;
  for (uint32_t c : vse->t.mex_consts) {
    uint32_t sidx = cbase + c; if (sidx >= 512) return;
    const uint32_t* a = &registers[0x4000 + sidx * 4];
    if ((a[0] >> 30) != 1 || (a[1] >> 23) != 0x96 || (a[2] >> 23) != 0x96 || (a[3] >> 23) != 0x96) continue;
    uint32_t fmt = (a[2] >> 8) & 0x3F, limit = a[3] & 0x7FFFFF; if (!limit) continue;
    uint32_t m[4] = {}, o[4]; int sz = MexPack(fmt, false, false, m, o); if (sz < 0) return;
    uint32_t lo = (a[0] << 2) & 0x1FFFFFFF; uint64_t hi = (uint64_t)lo + ((uint64_t)limit << sz);
    bool merged = false; for (auto& r : p.ranges) if (r.first == lo) { r.second = (uint32_t)std::max<uint64_t>(r.second, hi); merged = true; }
    if (!merged) p.ranges.push_back({lo, (uint32_t)std::min<uint64_t>(hi, 0x20000000)});
  }
  p.exact = true;
  static std::set<uint64_t> told;
  if (told.insert(p.vs).second && told.size() <= 20) {
    char b[256]; int n = 0; for (auto& r : p.ranges) if (n < 200) n += snprintf(b + n, sizeof b - n, " %08X-%08X", r.first, r.second);
    Log("nx: memexport vs=%016llX exact ranges from %zu stream constant(s):%s", (unsigned long long)p.vs, vse->t.mex_consts.size(), n ? b : " none");
  }
}
static void MexApply(const uint8_t* recs, uint32_t count, uint64_t vs) {
  uint32_t lo = ~0u, hi = 0, stores = 0; bool cap_ok = true;
  for (uint32_t r = 0; r < count; ++r) {
    const uint32_t* q = (const uint32_t*)(recs + (size_t)r * kMexStride);
    const uint32_t* a = q; uint32_t written = q[24] & 0x1F;
    if (!written) continue;
    // Address validity as Xenia: eA.x = 01 + dword address, eA.yzw are floats with exponent 0x96 (2^23 + integer).
    if ((a[0] >> 30) != 1 || (a[1] >> 23) != 0x96 || (a[2] >> 23) != 0x96 || (a[3] >> 23) != 0x96) continue;
    uint32_t fmt = (a[2] >> 8) & 0x3F, endian = a[2] & 7, index = a[1] & 0x7FFFFF, limit = a[3] & 0x7FFFFF;
    bool sgn = (a[2] >> 16) & 1, integer = (a[2] >> 17) & 1, swap_rb = (a[2] >> 19) & 1;
    if (index >= limit) continue;
    uint32_t base = a[0] << 2;
    for (uint32_t k = 0; k < 5; ++k) {
      if (!((written >> k) & 1) || index + k >= limit) continue;
      uint32_t m[4]; memcpy(m, q + 4 + k * 4, 16);
      if (swap_rb) std::swap(m[0], m[2]);
      uint32_t o[4]; int sz = MexPack(fmt, sgn, integer, m, o);
      if (!MexGpuFormat(fmt)) { cap_ok = false; static std::set<uint64_t> told; if (told.insert(vs ^ fmt).second) Log("nx: memexport vs=%016llX format %u not GPU-patchable", (unsigned long long)vs, fmt); }
      if (sz < 0) { static std::set<uint32_t> warned; if (warned.insert(fmt).second) Log("nx: memexport: unsupported format %u", fmt); continue; }
      uint32_t e = endian;
      if (e == 4) { std::swap(o[0], o[1]); std::swap(o[2], o[3]); e = 2; }            // 8-in-64 -> YXWZ, then 8-in-32
      else if (e == 5) { std::swap(o[0], o[3]); std::swap(o[1], o[2]); e = 2; }       // 8-in-128 -> WZYX, then 8-in-32
      for (int i = 0; i < 4; ++i) {
        if (e == 1 || e == 2) o[i] = ((o[i] & 0x00FF00FF) << 8) | ((o[i] >> 8) & 0x00FF00FF);
        if (e == 2 || e == 3) o[i] = (o[i] << 16) | (o[i] >> 16);
      }
      uint32_t addr = (base + ((index + k) << sz)) & 0x1FFFFFFF, bytes = 1u << sz;
      memcpy(const_cast<uint8_t*>(Phys(addr)), o, bytes);  // sub-dword sizes: low bytes, little-endian host layout as Xenia
      lo = std::min(lo, addr); hi = std::max(hi, addr + bytes); ++stores;
    }
  }
  { int& c = mex_gpu_cap[vs]; if (!cap_ok) c = -1; else if (c == 0 && stores) c = 1; }
  if (!stores) return;
  auto it = mex_range.find(vs);
  MexRangeAdd(vs, lo, hi);
  if (it == mex_range.end()) { mex_range[vs] = {lo, hi}; Log("nx: memexport vs=%016llX first stores=%u range=%08X-%08X", (unsigned long long)vs, stores, lo, hi); }
  else { it->second.first = std::min(it->second.first, lo); it->second.second = std::max(it->second.second, hi); }
  // Textures in the written range must be re-read. Ranges seen to overlap no texture are skipped until tex_cache grows.
  static std::unordered_map<uint64_t, uint64_t> no_overlap; uint64_t rk = ((uint64_t)lo << 32) | hi;
  auto nit = no_overlap.find(rk);
  if (nit != no_overlap.end() && nit->second == tex_gen) return;
  bool any = false;
  for (auto& [key, gt] : tex_cache) if ((gt.extent && gt.base < hi && lo < gt.base + gt.extent) || (gt.mextent && gt.mbase < hi && lo < gt.mbase + gt.mextent)) { gt.hash = 0; gt.hash_c = 0; gt.checked = 0xFFFFFFFF; any = true; }
  if (no_overlap.size() > 4096) no_overlap.clear();
  if (!any) no_overlap[rk] = tex_gen; else no_overlap.erase(rk);
}
static bool GpuWritesPending() { return !mex_pending.empty() || !resolve_wb.empty(); }
// GPU copies of stream-out records (for MexPatchGpu), pooled.
std::vector<std::pair<ComPtr<ID3D11Buffer>, ComPtr<ID3D11ShaderResourceView>>> mex_gpool;
static void MexPoolPut(MexPending& p) { if (p.gbuf) mex_gpool.push_back({p.gbuf, p.gsrv}); p.gbuf.Reset(); p.gsrv.Reset(); }
static bool MexPoolGet(uint32_t bytes, MexPending& p) {
  for (size_t i = 0; i < mex_gpool.size(); ++i) {
    D3D11_BUFFER_DESC d; mex_gpool[i].first->GetDesc(&d);
    if (d.ByteWidth >= bytes) { p.gbuf = mex_gpool[i].first; p.gsrv = mex_gpool[i].second; mex_gpool.erase(mex_gpool.begin() + i); return true; }
  }
  D3D11_BUFFER_DESC d{}; d.ByteWidth = std::max((bytes + 0xFFFF) & ~0xFFFFu, 64u << 10); d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  if (FAILED(device->CreateBuffer(&d, nullptr, &p.gbuf))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
  v.BufferEx.NumElements = d.ByteWidth / 4; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
  if (FAILED(device->CreateShaderResourceView(p.gbuf.Get(), &v, &p.gsrv))) { p.gbuf.Reset(); return false; }
  return true;
}
static bool MexFlushFront(bool block) {
  std::shared_ptr<MexStage> stage = mex_pending.front().stage;
  D3D11_MAPPED_SUBRESOURCE m;
  uint64_t t0 = block ? PerfNowUs() : 0;
  CpWhere cw(block ? "memexport Map" : "memexport Map (poll)");
  HRESULT hr = context->Map(stage->buf.Get(), 0, D3D11_MAP_READ, block ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
  if (block) { uint64_t dt = PerfNowUs() - t0; ++perf.mex_block; perf.mex_block_us += dt; ++mex_site_n[mex_site & 7]; mex_site_us[mex_site & 7] += dt; }
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
  // Every entry of this stage at the front was copied before the Map: all of them are complete.
  while (!mex_pending.empty() && mex_pending.front().stage == stage) {
  MexPending& p = mex_pending.front();
  const uint8_t* data = SUCCEEDED(hr) ? (const uint8_t*)m.pData + p.off : nullptr;
  if (data && !p.cpu_recs.empty()) {  // NX_CPUVS_CHECK: recompiled C++ shader vs GPU
    static uint64_t verts = 0, bad = 0, logged = 0; static uint32_t last_log = 0;
    const uint32_t* g = (const uint32_t*)data;
    for (uint32_t r = 0; r < p.count; ++r) {
      const uint32_t* a = g + (size_t)r * 25; const uint32_t* c = p.cpu_recs.data() + (size_t)r * 25; ++verts;
      bool same = (a[24] & 0x1F) == (c[24] & 0x1F);
      for (int k = 0; k < 4 && same; ++k) same = a[k] == c[k];
      for (int e = 0; e < 5 && same; ++e) if ((c[24] >> e) & 1) for (int k = 0; k < 4 && same; ++k) same = a[4 + e * 4 + k] == c[4 + e * 4 + k];
      if (!same) { ++bad; if (logged++ < 20) Log("nx: CPUVS check vs=%016llX vtx %u differs: gpu eA=%08X %08X m0=%08X %08X %08X %08X w=%X | cpu eA=%08X %08X m0=%08X %08X %08X %08X w=%X",
        (unsigned long long)p.vs, r, a[0], a[1], a[4], a[5], a[6], a[7], a[24], c[0], c[1], c[4], c[5], c[6], c[7], c[24]); }
    }
    if (g_frame - last_log >= 150) { last_log = g_frame; Log("nx: CPUVS check: %llu vertices, %llu differ", (unsigned long long)verts, (unsigned long long)bad); }
  }
  if (data) MexApply(data, p.count, p.vs);
  MexPoolPut(p); GpuEventPut(p.done);
  mex_pending.pop_front();
  }
  if (SUCCEEDED(hr)) context->Unmap(stage->buf.Get(), 0);
  if (stage->closed && stage.use_count() == 1) mex_stage_pool.push_back(stage);
  return true;
}
// PERF6 GPU latency: time from the end of a frame's submission (Present) until the GPU finished that frame, polled at
// Present and every 64 draws (~1 ms resolution in heavy scenes). Near the frame time = the GPU is the bottleneck.
static void GpuLatPoll(bool mark) {
  struct GpuMark { ComPtr<ID3D11Query> q; uint64_t t; };
  static std::deque<GpuMark> marks;
  if (marks.empty() && !mark) return;
  uint64_t now = PerfNowUs();
  while (!marks.empty() && GpuEventDone(marks.front().q.Get())) { gpu_lat_us += now - marks.front().t; ++gpu_lat_n; GpuEventPut(marks.front().q); marks.pop_front(); }
  if (mark && marks.size() < 8) { ComPtr<ID3D11Query> q = GpuEventMark(); if (q) marks.push_back({q, now}); }
}
uint64_t g_poll_rwb_maps = 0, g_poll_mex_maps = 0;  // PERF2: readback Maps done inside the per-draw MexPoll
static void MexPoll(bool prof = false) {  // non-blocking; a stage is read once its frame is over and the GPU finished it (forced after 3 frames)
  size_t wb0 = resolve_wb.size(); ResolveWbFlush(false); if (prof && resolve_wb.size() != wb0) ++g_poll_rwb_maps;
  if (prof) DrawProf(13);  // PERF2 mexpoll part: bake/resolve write-back flush
  if (mex_stage_cur && mex_stage_cur->frame != g_frame) MexStageClose();
  static uint32_t n = 0; bool check = (++n & 63) == 0;  // event queries are polled every 64 draws (GetData costs a kernel call)
  if (check) GpuLatPoll(false);
  if (prof) DrawProf(14);  // PERF2 mexpoll part: stage close + GPU latency poll
  if (prof && !mex_pending.empty()) { MexStage& s0 = *mex_pending.front().stage; if (mex_pending.front().frame + 3 <= g_frame || (s0.closed && (s0.ready || check))) ++g_poll_mex_maps; }
  while (!mex_pending.empty()) {
    MexStage& s = *mex_pending.front().stage;
    bool forced = mex_pending.front().frame + 3 <= g_frame;
    if (!forced) {
      if (!s.closed) break;
      if (!s.ready) { if (!check) break; check = false; s.ready = GpuEventDone(s.done.Get()); if (!s.ready) break; }
    }
    if (!MexFlushFront(true)) break;
  }
}
static bool ev_rec = false;                                    // F9 frame: record the guest ranges each draw reads
static std::vector<std::pair<uint32_t, uint32_t>> ev_ranges;
static void MexGuard(uint32_t addr, uint32_t size) {
  if (ev_rec) ev_ranges.push_back({addr & 0x1FFFFFFF, size});
  ResolveWbGuard(addr, size);
  if (mex_pending.empty()) return;
  addr &= 0x1FFFFFFF;
  size_t last = SIZE_MAX;
  for (size_t i = 0; i < mex_pending.size(); ++i) {
    if (MexMayWrite(mex_pending[i], addr, size)) last = i;
  }
  if (last == SIZE_MAX) return;
  uint64_t target = mex_pending[last].seq;
  while (!mex_pending.empty() && mex_pending.front().seq <= target) MexFlushFront(true);
}
// MexGuard without blocking (guest-CPU syncs serviced while the CP is executing packets): applies the passes up to
// seq_limit that may write the range as their stages complete; false = still waiting on the GPU (retry later). The
// event query is polled at most every 50 us (GetData is a driver call, ~10% of the CP when polled every 8 packets).
static bool MexGuardTry(uint32_t addr, uint32_t size, uint64_t seq_limit) {
  ResolveWbGuard(addr, size);
  if (mex_pending.empty()) return true;
  addr &= 0x1FFFFFFF;
  uint64_t target = 0; bool any = false;
  for (auto& p : mex_pending) if (p.seq <= seq_limit && MexMayWrite(p, addr, size)) { target = p.seq; any = true; }
  if (!any) return true;
  static uint64_t last_poll = 0; static const uint64_t poll_gap = (uint64_t)(TscPerSec() / 20000);  // poll the GPU at most every 50 us
  while (!mex_pending.empty() && mex_pending.front().seq <= target) {
    MexStage& s = *mex_pending.front().stage;
    if (!s.closed) {  // the frame's open stage: close it and submit, so its completion event can signal
      if (mex_stage_cur.get() != &s) { MexFlushFront(true); continue; }
      MexStageClose(); context->Flush();
    }
    if (!s.ready) {
      uint64_t now = Tsc(); if (now - last_poll < poll_gap) return false;
      last_poll = now; s.ready = GpuEventDone(s.done.Get()); if (!s.ready) return false;
    }
    if (!MexFlushFront(true)) return false;
  }
  return true;
}
static int MexOverlap(uint32_t addr, uint32_t size) {
  if (mex_pending.empty()) return 0;
  addr &= 0x1FFFFFFF; int r = 0;
  for (auto& p : mex_pending) {
    auto it = mex_range.find(p.vs);
    if (!MexMayWrite(p, addr, size)) continue;
    if (it == mex_range.end() || !p.gsrv) {
      static std::set<uint64_t> told; if (told.insert(p.vs ^ ((uint64_t)addr << 1)).second && told.size() < 40)
        Log("nx: MEXWAIT vfetch %08X+%X waits for vs=%016llX (%s, cap=%d)", addr, size, (unsigned long long)p.vs, it == mex_range.end() ? "no range" : "no gpu copy", mex_gpu_cap[p.vs]);
      return 2;
    }
    r = 1;
  }
  return r;
}
static ComPtr<ID3D11ComputeShader> mex_patch_cs; static ComPtr<ID3D11Buffer> mex_patch_cb;
static void MexPatchGpu(RawBuf* e, uint32_t addr, uint32_t size_dwords, uint32_t endian, uint32_t lo, uint32_t hi) {
  if (!mex_patch_cs) {
    using CF = xe::ColorFormat;
    char hdr[1024];
    snprintf(hdr, sizeof hdr, "#define F8888 %u\n#define F8888A %u\n#define F8888X %u\n#define F2101010 %u\n#define F2101010X %u\n#define F101111 %u\n#define F101111X %u\n"
             "#define F111110 %u\n#define F111110X %u\n#define F1616 %u\n#define F16161616 %u\n#define F32 %u\n#define F3232 %u\n#define F32323232 %u\n"
             "#define F1616F %u\n#define F16161616F %u\n#define F8 %u\n#define F8A %u\n#define F8B %u\n#define F1555 %u\n#define F565 %u\n#define F655 %u\n"
             "#define F88 %u\n#define F4444 %u\n#define F16 %u\n#define F16F %u\n",
             (uint32_t)CF::k_8_8_8_8, (uint32_t)CF::k_8_8_8_8_A, (uint32_t)CF::k_8_8_8_8_AS_16_16_16_16, (uint32_t)CF::k_2_10_10_10, (uint32_t)CF::k_2_10_10_10_AS_16_16_16_16,
             (uint32_t)CF::k_10_11_11, (uint32_t)CF::k_10_11_11_AS_16_16_16_16, (uint32_t)CF::k_11_11_10, (uint32_t)CF::k_11_11_10_AS_16_16_16_16, (uint32_t)CF::k_16_16,
             (uint32_t)CF::k_16_16_16_16, (uint32_t)CF::k_32_FLOAT, (uint32_t)CF::k_32_32_FLOAT, (uint32_t)CF::k_32_32_32_32_FLOAT,
             (uint32_t)CF::k_16_16_FLOAT, (uint32_t)CF::k_16_16_16_16_FLOAT, (uint32_t)CF::k_8, (uint32_t)CF::k_8_A, (uint32_t)CF::k_8_B,
             (uint32_t)CF::k_1_5_5_5, (uint32_t)CF::k_5_6_5, (uint32_t)CF::k_6_5_5, (uint32_t)CF::k_8_8, (uint32_t)CF::k_4_4_4_4, (uint32_t)CF::k_16, (uint32_t)CF::k_16_FLOAT);
    std::string src = std::string(hdr) + R"HLSL(
// MexApply (Xenia ExportToMemory) on the GPU: stream-out records -> the host copy of a vertex fetch range.
ByteAddressBuffer rec : register(t0);
RWByteAddressBuffer dst : register(u0);
cbuffer P : register(b0) { uint cbase; uint csize; uint cend; uint count; uint clo; uint chi; uint pad0; uint pad1; };
uint Swap(uint v, uint e) { if (e == 1u || e == 2u) v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); if (e == 2u || e == 3u) v = (v << 16) | (v >> 16); return v; }
float Clean(float f) { uint u = asuint(f); return ((u & 0x7F800000u) == 0x7F800000u && (u & 0x7FFFFFu) != 0u) ? 0.0 : f; }
// MexF32ToF16 / MexF16Ext (Xenia Float32ToF16ExtendedRange) in integer ops: bit-exact with the CPU path.
uint F32ToF16(uint x) {
  uint sign = (x >> 16) & 0x8000u, ex = (x >> 23) & 0xFFu, m = x & 0x7FFFFFu;
  if (ex == 0xFFu) return sign | 0x7C00u | (m != 0u ? 0x200u : 0u);
  int e = (int)ex - 112;
  if (e >= 31) return sign | 0x7C00u;
  if (e <= 0) {
    if (e < -10) return sign;
    m |= 0x800000u; uint sh = (uint)(14 - e), hm = m >> sh, rem = m & ((1u << sh) - 1u), hf = 1u << (sh - 1u);
    if (rem > hf || (rem == hf && (hm & 1u) != 0u)) hm += 1u;
    return sign | hm;
  }
  uint hm2 = m >> 13, rem2 = m & 0x1FFFu, h = sign | ((uint)e << 10) | hm2;
  if (rem2 > 0x1000u || (rem2 == 0x1000u && (hm2 & 1u) != 0u)) h += 1u;
  return h & 0xFFFFu;
}
uint F16Ext(uint x) {
  if ((x & 0x7F800000u) == 0x7F800000u && (x & 0x7FFFFFu) != 0u) x = 0u;
  uint h = F32ToF16(x);
  if ((h & 0x7C00u) == 0x7C00u) { float f = min(max(asfloat(x), -131008.0), 131008.0) * 0.5; h = (F32ToF16(asuint(f)) + 0x400u) & 0xFFFFu; }
  return h;
}
uint Pack(float4 v, uint4 wd, bool sgn, bool integer) {
  uint x = 0u, off = 0u;
  [unroll] for (int i = 0; i < 4; ++i) {
    uint w = wd[i]; if (w == 0u) continue;
    float f = Clean(v[i]); uint bits;
    if (sgn) {
      if (integer) { float mx = (float)((1u << (w - 1u)) - 1u); f = min(max(f, -1.0 - mx), mx); }
      else { f = min(max(f, -1.0), 1.0); if (w > 2u) f *= (float)((1u << (w - 1u)) - 1u); }
      f += asfloat((asuint(f) & 0x80000000u) | asuint(0.5)); bits = (uint)(int)f;
    } else {
      if (integer) f = min(max(f, 0.0), (float)((1u << w) - 1u));
      else { f = min(max(f, 0.0), 1.0); if (w > 1u) f *= (float)((1u << w) - 1u); }
      bits = (uint)(f + 0.5);
    }
    x |= (bits & ((1u << w) - 1u)) << off; off += w;
  }
  return x;
}
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint r = id.x; if (r >= count) return;
  uint o = r * 100u;
  uint4 a = rec.Load4(o); uint written = rec.Load(o + 96u) & 0x1Fu;
  if (written == 0u) return;
  if ((a.x >> 30) != 1u || (a.y >> 23) != 0x96u || (a.z >> 23) != 0x96u || (a.w >> 23) != 0x96u) return;
  uint fmt = (a.z >> 8) & 0x3Fu, endian = a.z & 7u, index = a.y & 0x7FFFFFu, limit = a.w & 0x7FFFFFu;
  bool sgn = ((a.z >> 16) & 1u) != 0u, integer = ((a.z >> 17) & 1u) != 0u, swap_rb = ((a.z >> 19) & 1u) != 0u;
  if (index >= limit) return;
  uint base = a.x << 2;
  for (uint k = 0u; k < 5u; ++k) {
    if (((written >> k) & 1u) == 0u || index + k >= limit) continue;
    uint4 m = rec.Load4(o + 16u + k * 16u);
    if (swap_rb) m = m.zyxw;
    float4 v = asfloat(m); uint4 q = m; uint sz;
    if (fmt == F8888 || fmt == F8888A || fmt == F8888X) { q.x = Pack(v, uint4(8, 8, 8, 8), sgn, integer); sz = 2u; }
    else if (fmt == F2101010 || fmt == F2101010X) { q.x = Pack(v, uint4(10, 10, 10, 2), sgn, integer); sz = 2u; }
    else if (fmt == F101111 || fmt == F101111X) { q.x = Pack(v, uint4(11, 11, 10, 0), sgn, integer); sz = 2u; }
    else if (fmt == F111110 || fmt == F111110X) { q.x = Pack(v, uint4(10, 11, 11, 0), sgn, integer); sz = 2u; }
    else if (fmt == F1616) { q.x = Pack(v, uint4(16, 16, 0, 0), sgn, integer); sz = 2u; }
    else if (fmt == F16161616) {
      uint4 t;
      [unroll] for (int i = 0; i < 4; ++i) {
        float f = Clean(v[i]);
        if (sgn) { f = integer ? min(max(f, -32768.0), 32767.0) : min(max(f, -1.0), 1.0) * 32767.0; f += asfloat((asuint(f) & 0x80000000u) | asuint(0.5)); t[i] = (uint)(int)f; }
        else { f = integer ? min(max(f, 0.0), 65535.0) : min(max(f, 0.0), 1.0) * 65535.0; t[i] = (uint)(f + 0.5); }
      }
      q.x = (t.x & 0xFFFFu) | (t.y << 16); q.y = (t.z & 0xFFFFu) | (t.w << 16); sz = 3u;
    }
    else if (fmt == F1616F) { q.x = F16Ext(m.x) | (F16Ext(m.y) << 16); sz = 2u; }
    else if (fmt == F16161616F) { q.x = F16Ext(m.x) | (F16Ext(m.y) << 16); q.y = F16Ext(m.z) | (F16Ext(m.w) << 16); sz = 3u; }
    else if (fmt == F32) sz = 2u; else if (fmt == F3232) sz = 3u; else if (fmt == F32323232) sz = 4u;
    else if (fmt == F8 || fmt == F8A || fmt == F8B) { q.x = Pack(v, uint4(8, 0, 0, 0), sgn, integer); sz = 0u; }
    else if (fmt == F1555) { q.x = Pack(v, uint4(5, 5, 5, 1), sgn, integer); sz = 1u; }
    else if (fmt == F565) { q.x = Pack(v, uint4(5, 6, 5, 0), sgn, integer); sz = 1u; }
    else if (fmt == F655) { q.x = Pack(v, uint4(5, 5, 6, 0), sgn, integer); sz = 1u; }
    else if (fmt == F88) { q.x = Pack(v, uint4(8, 8, 0, 0), sgn, integer); sz = 1u; }
    else if (fmt == F4444) { q.x = Pack(v, uint4(4, 4, 4, 4), sgn, integer); sz = 1u; }
    else if (fmt == F16) { q.x = Pack(v, uint4(16, 0, 0, 0), sgn, integer); sz = 1u; }
    else if (fmt == F16F) { q.x = F16Ext(m.x); sz = 1u; }
    else continue;
    uint e = endian;
    if (e == 4u) { q = q.yxwz; e = 2u; } else if (e == 5u) { q = q.wzyx; e = 2u; }
    uint addr = (base + ((index + k) << sz)) & 0x1FFFFFFFu, nd = (1u << sz) / 4u;
    if (sz < 2u) {  // the CPU path writes the low 1/2 bytes of the swapped dword at addr (little-endian host layout)
      uint ga = addr & ~3u, sh = (addr & 3u) * 8u, lm = sz == 0u ? 0xFFu : 0xFFFFu;
      if (ga < cbase + clo * 4u || ga >= cbase + chi * 4u) continue;
      uint mk = Swap(lm << sh, cend), vl = Swap((Swap(q.x, e) & lm) << sh, cend), old;
      dst.InterlockedAnd(ga - cbase, ~mk, old); dst.InterlockedOr(ga - cbase, vl, old);
      continue;
    }
    [unroll] for (uint i = 0u; i < 4u; ++i) {
      if (i >= nd) break;
      uint ga = addr + i * 4u;
      if (ga < cbase + clo * 4u || ga >= cbase + chi * 4u) continue;
      dst.Store(ga - cbase, Swap(Swap(q[i], e), cend));
    }
  }
}
)HLSL";
    ComPtr<ID3DBlob> b;
    if (!Compile(src, "cs_5_0", "mexpatch", b) || FAILED(device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &mex_patch_cs))) { Log("nx: memexport GPU patch shader failed"); return; }
    D3D11_BUFFER_DESC d{}; d.ByteWidth = 32; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device->CreateBuffer(&d, nullptr, &mex_patch_cb);
  }
  if (!mex_patch_cs || !mex_patch_cb) return;
  if (!e) { ShmPatch(addr, hi); return; }  // shared memory: [addr, hi) = the guest range being fetched
  if (!e->uav) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_R32_TYPELESS; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = size_dwords; u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(device->CreateUnorderedAccessView(e->buf.Get(), &u, &e->uav))) return;
  }
  (void)lo; (void)hi;
  context->CSSetShader(mex_patch_cs.Get(), nullptr, 0);
  BindShadowInvalidate();  // binding the UAV unbinds the buffer's SRV from the VS slots
  ID3D11UnorderedAccessView* uav = e->uav.Get(); context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
  ID3D11Buffer* cb = mex_patch_cb.Get(); context->CSSetConstantBuffers(0, 1, &cb);
  for (auto& p : mex_pending) {  // in submission order: later passes overwrite earlier ones
    auto it = mex_range.find(p.vs);
    if (p.seq <= e->patch_seq || !p.gsrv || it == mex_range.end() || !(it->second.first < addr + size_dwords * 4 && addr < it->second.second)) continue;
    e->patch_seq = p.seq;
    uint32_t c[8] = {addr, size_dwords, endian & 3, p.count, 0, size_dwords, 0, 0};  // whole buffer: patch_seq covers every later range
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(mex_patch_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) continue;
    memcpy(m.pData, c, sizeof c); context->Unmap(mex_patch_cb.Get(), 0);
    ID3D11ShaderResourceView* sv = p.gsrv.Get(); context->CSSetShaderResources(0, 1, &sv);
    context->Dispatch((p.count + 63) / 64, 1, 1);
    ++mex_site_n[7];
  }
  ID3D11UnorderedAccessView* nu = nullptr; context->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
  ID3D11ShaderResourceView* ns = nullptr; context->CSSetShaderResources(0, 1, &ns);
}
// Shared memory: pages of [lo, hi) whose guest bytes changed (or were never uploaded) are uploaded in place. Pages stable
// for 30+ frames get the sampled check (full hash every 4th frame, staggered), others a full hash on every use, so data
// rewritten within a frame (vertex rings) is always seen. An upload overwrites patched memexport results there: those
// passes are re-patched before the next fetch that overlaps them.
static void ShmValidate(uint32_t lo, uint32_t hi) {
  if (hi <= lo) return;
  static const bool fullhash = getenv("NX_VBFULLHASH") != nullptr;
  uint64_t th = Qpc(), th_up = vb_stats.up_t;
  uint32_t run_b = ~0u, run_e = 0;
  // Page tracker: a page whose host copy was confirmed after its pages were protected (shm_pep) and that nobody wrote
  // since needs no check at all. Pages stable for 30 frames are protected (then re-hashed); a write fault backs the page
  // off (30/60/120/240 stable frames before the next protect) so pages rewritten every frame never fault every frame.
  const bool track = !fullhash && PagesEnabled();
  static std::vector<uint32_t> prot;  // pages to protect after this range (ascending)
  auto flush = [&] {
    if (run_b == ~0u) return;
    uint64_t tu = Qpc();
    uint32_t a0 = run_b * kShmPage, a1 = run_e * kShmPage;
    D3D11_BOX box{a0, 0, 0, a1, 1, 1};
    context->UpdateSubresource(shm_buf.Get(), 0, &box, Phys(a0), 0, 0);
    ++vb_stats.up; vb_stats.up_bytes += a1 - a0; vb_stats.up_t += Qpc() - tu;
    for (auto& p : mex_pending) if (p.shm_patched && MexMayWrite(p, a0, a1 - a0)) p.shm_patched = false;
    run_b = ~0u;
  };
  for (uint32_t b = lo / kShmPage, be = (hi - 1) / kShmPage; b <= be; ++b) {
    const uint8_t* bp = Phys(b * kShmPage);
    if (track && shm_pep[b]) {
      if (PagesCleanSince(b * kShmPage, kShmPage, shm_pep[b])) { ++vb_stats.pt_hit; flush(); continue; }
      shm_pep[b] = 0; shm_pst[b] = 0; if (shm_pflt[b] < 3) ++shm_pflt[b];  // written since: check as before, back off
    }
    bool dirty;
    if (!fullhash && shm_pup[b] && shm_pst[b] >= 30 && (shm_pchk[b] == g_frame || ((g_frame + b) & 3)) && SampleBytes(bp, kShmPage) == shm_ps[b]) {
      dirty = false; shm_pchk[b] = g_frame;
    } else {
      uint64_t h = HashBytes(bp, kShmPage);
      dirty = !shm_pup[b] || h != shm_ph[b];
      bool first_this_frame = shm_pchk[b] != g_frame;  // "stable" counts frames, not uses
      shm_pst[b] = dirty ? 0 : (first_this_frame ? (uint8_t)std::min(255, shm_pst[b] + 1) : shm_pst[b]);
      shm_ph[b] = h; shm_ps[b] = SampleBytes(bp, kShmPage); shm_pchk[b] = g_frame; shm_pup[b] = 1;
    }
    if (dirty) { if (run_b == ~0u) run_b = b; run_e = b + 1; }
    else { flush(); if (track && !shm_pep[b] && shm_pst[b] >= (30u << shm_pflt[b])) prot.push_back(b); }
  }
  flush();
  // Protect runs of stable pages, then confirm each against its host copy's hash (a write between the last check and
  // the protect shows as a mismatch: the page stays unconfirmed and is checked as before on its next use).
  for (size_t i = 0; i < prot.size();) {
    size_t j = i + 1; while (j < prot.size() && prot[j] == prot[j - 1] + 1) ++j;
    if (!PtBudget()) break;
    uint32_t ep = PagesProtect(prot[i] * kShmPage, (uint32_t)(j - i) * kShmPage);
    for (size_t k = i; ep && k < j; ++k) { uint32_t b = prot[k]; if (HashBytes(Phys(b * kShmPage), kShmPage) == shm_ph[b]) { shm_pep[b] = ep; ++vb_stats.pt_new; } }
    i = j;
  }
  prot.clear();
  vb_stats.hash_t += (Qpc() - th) - (vb_stats.up_t - th_up);
}
// Pending GPU memexport results into the shared memory, as MexPatchGpu does for a per-range buffer: from the first
// unpatched pass overlapping [lo, hi), that pass and every later one (submission order: a later pass overwrites an
// earlier one where both write, so re-patching an earlier pass must be followed by the later ones).
static void ShmPatch(uint32_t lo, uint32_t hi) {
  size_t first = SIZE_MAX;
  for (size_t i = 0; i < mex_pending.size(); ++i) { auto& p = mex_pending[i]; if (p.gsrv && !p.shm_patched && MexMayWrite(p, lo, hi - lo)) { first = i; break; } }
  if (first == SIZE_MAX) return;
  if (!mex_patch_cs || !mex_patch_cb) { MexPatchGpu(nullptr, lo, 0, 0, 0, hi); return; }  // creates the CS, then comes back here
  context->CSSetShader(mex_patch_cs.Get(), nullptr, 0);
  BindShadowInvalidate();  // the UAV unbinds the shared memory SRV from the VS slots
  ID3D11UnorderedAccessView* uav = shm_uav.Get(); context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
  ID3D11Buffer* cb = mex_patch_cb.Get(); context->CSSetConstantBuffers(0, 1, &cb);
  for (size_t j = first; j < mex_pending.size(); ++j) {
    auto& p = mex_pending[j]; if (!p.gsrv) continue;
    uint32_t c[8] = {0, 1u << 27, 0, p.count, 0, 1u << 27, 0, 0};  // base 0, stored as guest memory (no swap), all of it
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(mex_patch_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) continue;
    memcpy(m.pData, c, sizeof c); context->Unmap(mex_patch_cb.Get(), 0);
    ID3D11ShaderResourceView* sv = p.gsrv.Get(); context->CSSetShaderResources(0, 1, &sv);
    context->Dispatch((p.count + 63) / 64, 1, 1);
    p.shm_patched = true; ++mex_site_n[7];
  }
  ID3D11UnorderedAccessView* nu = nullptr; context->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
  ID3D11ShaderResourceView* ns = nullptr; context->CSSetShaderResources(0, 1, &ns);
}
// Texture for a recompiled CPU shader: base level of a 2D k_8 texture (texels as the host R8 UNORM/SNORM view returns
// them). false = not supported here (the pass then runs on the GPU).
// Texture for a recompiled CPU shader: the first level exactly as GetGuestTexture decoded and uploaded it (1-byte
// formats; texels as the host R8 UNORM/SNORM view returns them). Call right after GetGuestTexture. false = unsupported.
static bool CpuTexture8(std::vector<nx::cpu::float4>& out, uint32_t& w, uint32_t& h) {
  GuestTex* gt = g_last_guest_tex;
  if (!gt || gt->cpu0.empty() || gt->cpu_rel != g_last_tex_rel) return false;  // cpu0 is another mip than the one viewed
  auto n8 = [&](uint8_t b) { return gt->cpu_snorm ? std::max((float)(int8_t)b / 127.f, -1.f) : (float)b / 255.f; };
  w = gt->cpu_w; h = gt->cpu_h; out.resize((size_t)w * h);
  if (gt->cpu_bpb == 1 && (gt->cpu_fmt == DXGI_FORMAT_R8_UNORM || gt->cpu_fmt == DXGI_FORMAT_R8_SNORM)) {
    for (size_t i = 0; i < out.size(); ++i) out[i] = nx::cpu::float4(n8(gt->cpu0[i]), 0.f, 0.f, 1.f);
    return true;
  }
  if (gt->cpu_bpb == 4 && (gt->cpu_fmt == DXGI_FORMAT_R8G8B8A8_UNORM || gt->cpu_fmt == DXGI_FORMAT_R8G8B8A8_SNORM)) {
    for (size_t i = 0; i < out.size(); ++i) { const uint8_t* q = &gt->cpu0[i * 4]; out[i] = nx::cpu::float4(n8(q[0]), n8(q[1]), n8(q[2]), n8(q[3])); }
    return true;
  }
  return false;
}
// Memexport pass of a shader recompiled to C++ (cpu_shaders.cpp): results written to guest memory now. Builds the same
// records as the stream-out pass and applies them with MexApply. false = not available (run on the GPU).
// Helper threads for the recompiled culling shader (port of Fable3-ReX's CullWorkerPool, command_processor.cpp): the
// vertices are independent (constants, CPU-written node data, a static mask texture), so they run in parts on several
// threads into a per-vertex record array, applied afterwards in vertex order exactly as the serial loop. The caller runs
// part 0; helpers spin briefly between jobs (the culling draws come in bursts), then sleep. MXCSR is copied (FTZ/DAZ).
// Never destroyed. NX_CPUVS_THREADS=n overrides the helper count (0 = serial).
class CpuVsPool {
 public:
  static CpuVsPool& Get() { static CpuVsPool* p = new CpuVsPool(); return *p; }
  uint32_t parts() const { return helpers_ + 1; }
  void Run(void (*fn)(void*, uint32_t), void* ctx) {
    fn_ = fn; ctx_ = ctx; csr_ = _mm_getcsr();
    remaining_.store(helpers_, std::memory_order_relaxed);
    generation_.fetch_add(1, std::memory_order_release); generation_.notify_all();
    fn(ctx, 0);
    while (remaining_.load(std::memory_order_acquire)) _mm_pause();
  }
 private:
  CpuVsPool() {
    const uint32_t hw = std::thread::hardware_concurrency();
    helpers_ = hw >= 12 ? 3 : (hw >= 6 ? 2 : (hw >= 4 ? 1 : 0));
    if (const char* e = getenv("NX_CPUVS_THREADS")) helpers_ = std::min(7u, (uint32_t)atoi(e));
    for (uint32_t i = 0; i < helpers_; ++i) std::thread([this, i] { Loop(i + 1); }).detach();
    Log("nx: cpuvs worker pool: %u helper threads", helpers_);
  }
  void Loop(uint32_t part) {
    uint32_t seen = 0;
    for (;;) {
      uint32_t cur = seen;
      for (uint32_t spin = 0; spin < 2000; ++spin) { cur = generation_.load(std::memory_order_acquire); if (cur != seen) break; _mm_pause(); }
      if (cur == seen) { generation_.wait(seen, std::memory_order_acquire); cur = generation_.load(std::memory_order_acquire); if (cur == seen) continue; }
      seen = cur; _mm_setcsr(csr_);
      fn_(ctx_, part);
      remaining_.fetch_sub(1, std::memory_order_acq_rel);
    }
  }
  uint32_t helpers_ = 0;
  std::atomic<uint32_t> generation_{0}, remaining_{0};
  void (*fn_)(void*, uint32_t) = nullptr; void* ctx_ = nullptr; uint32_t csr_ = 0;
};
struct CpuVsJob {
  nx::cpu::CpuVs fn; const nx::cpu::VsState* st; const uint32_t* idx; uint32_t n, parts; uint32_t* recs;
  static void RunPart(void* c, uint32_t part) {
    auto& j = *static_cast<CpuVsJob*>(c);
    uint32_t b = (uint32_t)((uint64_t)j.n * part / j.parts), e = (uint32_t)((uint64_t)j.n * (part + 1) / j.parts);
    if (b >= e) return;
    nx::cpu::VsState s = *j.st;
    for (uint32_t v = b; v < e; ++v) {
      s.Reset(j.idx[v]); j.fn(s);
      uint32_t* q = j.recs + (size_t)v * 25;
      memcpy(q, &s.xe_eA, 16); for (int k = 0; k < 5; ++k) memcpy(q + 4 + k * 4, &s.xe_eM[k], 16); q[24] = s.xe_eMw;
    }
  }
};
static bool RunMemexportCpu(ShaderEntry* vse, const std::vector<uint32_t>& idx, std::vector<uint32_t>* recs_out) {
  static const bool off = getenv("NX_NOCPUVS") != nullptr;
  if (off) return false;
  auto fn = nx::cpu::FindCpuVertexShader(shaders[0]);
  if (!fn) return false;
  static nx::cpu::VsState st;
  static nx::cpu::float4 consts[256];
  uint32_t cbase = Reg(kSQ_VS_CONST) & 0x1FF;
  for (uint32_t i = 0; i < 256; ++i) for (uint32_t k = 0; k < 4; ++k) { uint32_t sidx = cbase + i; uint32_t u = sidx < 512 ? registers[0x4000 + sidx * 4 + k] : 0; memcpy(&consts[i][k], &u, 4); }
  st.fc = consts;
  static std::vector<nx::cpu::float4> texels[4];
  nx::cpu::CpuTexture* tex[4] = {&st.tex0, &st.tex1, &st.tex2, &st.tex3};
  memset(st.tsw, 0, sizeof st.tsw);
  for (size_t i = 0; i < vse->t.tex_slots.size(); ++i) {
    static uint32_t why_n[3]; auto why = [&](int k) { if (why_n[k]++ % 500 == 0) { xe::xe_gpu_texture_fetch_t f; memcpy(&f, &registers[0x4800 + vse->t.tex_slots[i] * 6], 24);
      Log("nx: CPUVS fallback reason=%d (n=%u) tex fmt=%u %ux%u base=%08X resolved=%d", k, why_n[k], (uint32_t)f.format, f.size_2d.width + 1, f.size_2d.height + 1, f.base_address << 12, (int)resolved.count((f.base_address << 12) & 0x1FFFFFFF)); } return false; };
    if (i >= 4) return false;
    uint32_t c = vse->t.tex_slots[i], swz = 0, w = 0, h = 0;
    if (!GetGuestTexture(c, swz)) return why(0);  // also the swizzle/format bits the GPU path uses
    if (!CpuTexture8(texels[i], w, h)) return why(g_last_guest_tex ? 1 : 2);
    *tex[i] = {w, h, texels[i].data()}; st.tsw[i >> 2][i & 3] = swz;
    static int tl = 0;
    if (tl++ < 2) {
      xe::xe_gpu_texture_fetch_t f; memcpy(&f, &registers[0x4800 + c * 6], 24);
      char b[1200]; int o = 0;
      for (uint32_t y = 0; y < h && o < 1100; ++y) { for (uint32_t x = 0; x < w; ++x) o += snprintf(b + o, sizeof b - o, "%X", (int)(texels[i][y * w + x].x * 15.f + 0.5f)); o += snprintf(b + o, sizeof b - o, "|"); }
      Log("nx: CPUVS tex c=%u %ux%u fmt=%u tiled=%u endian=%u pitch=%u base=%08X swz=%08X sign=%u: %s", c, w, h, (uint32_t)f.format, (uint32_t)f.tiled, (uint32_t)f.endianness, (uint32_t)f.pitch, f.base_address << 12, swz, (uint32_t)f.sign_x, b);
    }
    static const char* tmode = getenv("NX_CPUVS_TEX");  // debug: 0 = zero texels, 1 = white
    if (tmode) for (auto& t : texels[i]) t = tmode[0] == '1' ? nx::cpu::float4(1.f) : nx::cpu::float4(0.f);
  }
  nx::cpu::VfBuffer* vf[4] = {&st.vf0, &st.vf1, &st.vf2, &st.vf3};
  for (size_t i = 0; i < vse->t.vfetch_slots.size(); ++i) {
    if (i >= 4) return false;
    uint32_t c = vse->t.vfetch_slots[i], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1];
    uint32_t addr = (d0 >> 2) << 2, size = ((d1 >> 2) & 0xFFFFFF) * 4;
    mex_site = 0; MexGuard(addr, size);
    *vf[i] = {Phys(addr), size, d1 & 3};
  }
  static std::vector<uint32_t> recs; recs.resize(idx.size() * 25);  // every record fully written by RunPart
  LARGE_INTEGER tc0; QueryPerformanceCounter(&tc0);
  uint32_t csr = _mm_getcsr(); _mm_setcsr(csr | 0x8040);  // FTZ + DAZ: GPU float32 flushes denormals
  {
    CpuVsPool& pool = CpuVsPool::Get();
    CpuVsJob job{fn, &st, idx.data(), (uint32_t)idx.size(), 1, recs.data()};
    job.parts = idx.size() >= 64 ? pool.parts() : 1;
    if (job.parts > 1) pool.Run(&CpuVsJob::RunPart, &job); else CpuVsJob::RunPart(&job, 0);
  }
  _mm_setcsr(csr);
  { LARGE_INTEGER tc1, fq; QueryPerformanceCounter(&tc1); QueryPerformanceFrequency(&fq); perf.mex_cpu_us += (uint64_t)((tc1.QuadPart - tc0.QuadPart) * 1000000 / fq.QuadPart); }
  if (recs_out) { *recs_out = recs; return false; }  // check mode: the GPU pass runs too and is compared
  MexApply((const uint8_t*)recs.data(), (uint32_t)idx.size(), shaders[0]);
  ++perf.mex_cpu;
  return true;
}
static int MexMode() {  // 0 lazy (default), 1 sync per draw, 2 async
  static const int m = getenv("NX_MEXSYNC") ? 1 : getenv("NX_MEXASYNC") ? 2 : 0;
  return m;
}
static void RunMemexport(ShaderEntry* vse, uint32_t prim, uint32_t src_select, uint32_t count, bool idx32, uint32_t index_address, uint32_t index_info, const uint32_t* imm, uint32_t imm_dwords) {
  if (prim == 18) { static bool w = false; if (!w) { w = true; Log("nx: memexport in a tessellated draw is not supported"); } return; }
  if (!count || count > (1u << 22)) return;
  EnsureCommon();
  static std::vector<uint32_t> idx; idx.resize(count);  // reused (was a heap allocation per memexport draw)
  if (src_select == 0) {
    uint32_t endian = index_info >> 30, bytes = idx32 ? count * 4 : count * 2;
    mex_site = 2; MexGuard(index_address, bytes);
    const uint8_t* p = Phys(index_address);
    for (uint32_t i = 0; i < count; ++i) {
      if (idx32) { uint32_t v; memcpy(&v, p + i * 4, 4); idx[i] = Swap32(v, endian); }
      else { uint32_t w; memcpy(&w, p + (i & ~1u) * 2, 4); w = Swap32(w, endian); idx[i] = (i & 1) ? (w >> 16) : (w & 0xFFFF); }
    }
  } else if (src_select == 1 && imm) {
    for (uint32_t i = 0; i < count; ++i) {
      if (idx32) idx[i] = i < imm_dwords ? __builtin_bswap32(imm[i]) : 0;
      else { uint32_t w = (i >> 1) < imm_dwords ? __builtin_bswap32(imm[i >> 1]) : 0; idx[i] = (i & 1) ? (w & 0xFFFF) : (w >> 16); }
    }
  } else {
    for (uint32_t i = 0; i < count; ++i) idx[i] = i;
  }
  for (uint32_t& i : idx) i = (i + registers[0x2102]) & 0xFFFFFF;
  // Recompiled C++ version of the shader (culling): no GPU pass. NX_CPUVS_CHECK=1 runs both and compares.
  static const bool cpuvs_check = getenv("NX_CPUVS_CHECK") != nullptr;
  std::vector<uint32_t> cpu_recs;
  if (RunMemexportCpu(vse, idx, cpuvs_check ? &cpu_recs : nullptr)) return;
  // VS resources, as for the regular draw.
  UploadConstants(cb_vs.Get(), kSQ_VS_CONST, vse->t.fc_count);
  if (!mex_cb_misc) { float z[16] = {}; D3D11_BUFFER_DESC d{}; d.ByteWidth = sizeof z; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; D3D11_SUBRESOURCE_DATA sd{z, 0, 0}; device->CreateBuffer(&d, &sd, &mex_cb_misc); }
  if (!cb_tex_vs) { D3D11_BUFFER_DESC d{}; d.ByteWidth = 128; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&d, nullptr, &cb_tex_vs); }
  ID3D11ShaderResourceView* vsrv[32] = {}; ID3D11SamplerState* vs_smp[16] = {}; uint32_t tsw_vs[32] = {}; TexScalesOne(tsw_vs);
  for (size_t i = 0; i < vse->t.tex_slots.size() && i < 16; ++i) {
    uint32_t c = vse->t.tex_slots[i], swz = 0;
    ID3D11ShaderResourceView* v = GetGuestTexture(c, swz);
    vsrv[16 + i] = v ? v : white_srv.Get();
    vs_smp[i] = v ? GetSampler(&registers[0x4800 + c * 6]) : sampler_linear.Get();
    tsw_vs[i] = v ? swz : ((0) | (1 << 3) | (2 << 6) | (3 << 9));
  }
  WriteCb64(cb_tex_vs.Get(), tsw_vs, g_last_tsw_vs, g_have_tsw_vs);
  uint32_t vfc[64] = {}; const bool shm = ShmOn();
  for (size_t i = 0; i < vse->t.vfetch_slots.size() && i < 16; ++i) {
    uint32_t c = vse->t.vfetch_slots[i], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1];
    vsrv[i] = MakeRawSRV((d0 >> 2) << 2, (d1 >> 2) & 0xFFFFFF, d1 & 3);
    if (shm) { vfc[i] = ((d0 >> 2) << 2) & 0x1FFFFFFF; vfc[32 + i] = d1 & 3; }
  }
  { uint64_t tv = Qpc(); ShmFinishDraw(); vb_stats.all_t += Qpc() - tv; }
  uint32_t ib_bytes = count * 4, so_bytes = count * kMexStride;
  if (!mex_ib || mex_ib_cap < ib_bytes) {
    D3D11_BUFFER_DESC d{}; d.ByteWidth = std::max(ib_bytes, 4096u); d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_INDEX_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    mex_ib.Reset(); if (FAILED(device->CreateBuffer(&d, nullptr, &mex_ib))) return; mex_ib_cap = d.ByteWidth;
  }
  if (!mex_so || mex_so_cap < so_bytes) {
    D3D11_BUFFER_DESC d{}; d.ByteWidth = std::max(so_bytes, 64u * 1024); d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_STREAM_OUTPUT;
    mex_so.Reset(); if (FAILED(device->CreateBuffer(&d, nullptr, &mex_so))) return; mex_so_cap = d.ByteWidth;
  }
  { D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(mex_ib.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return; memcpy(m.pData, idx.data(), ib_bytes); context->Unmap(mex_ib.Get(), 0); }
  // The occlusion export (597113F4) is read by the guest CPU a frame later (GraphicsMexSync). It gets a staging buffer
  // of its own and the command buffer is flushed right after its copy: the Map at the consumer then waits only for this
  // copy. Shared with the rest of the frame's passes and left in the open command buffer, it waited for everything
  // recorded after it (4-6 ms per frame at 60 FPS). NX_NOOCCLFLUSH=1 = old behaviour.
  static const bool occl_flush = getenv("NX_NOOCCLFLUSH") == nullptr;
  const bool own_stage = occl_flush && shaders[0] == 0x597113F410C6755Bull;
  if (own_stage) MexStageClose();
  std::shared_ptr<MexStage> stage = MexStageFor((so_bytes + 255) & ~255u);
  if (!stage) return;
  // Stream-out pass: one record per index, no rasterization. The regular draw that follows rebinds all of this state.
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
  context->IASetIndexBuffer(mex_ib.Get(), DXGI_FORMAT_R32_UINT, 0);
  context->VSSetShader(vse->mex_vs.Get(), nullptr, 0);
  context->GSSetShader(vse->mex_gs.Get(), nullptr, 0);
  context->PSSetShader(nullptr, nullptr, 0);
  ID3D11Buffer* vcb[4] = {cb_vs.Get(), mex_cb_misc.Get(), cb_tex_vs.Get(), VfConsts(vfc)}; context->VSSetConstantBuffers(0, 4, vcb);
  BindShadowInvalidate();
  context->VSSetSamplers(0, 16, vs_smp);
  context->VSSetShaderResources(0, 32, vsrv);
  ID3D11Buffer* sob = mex_so.Get(); UINT soff = 0; context->SOSetTargets(1, &sob, &soff);
  context->DrawIndexed(count, 0, 0);
  ID3D11Buffer* nob = nullptr; context->SOSetTargets(1, &nob, &soff);
  context->GSSetShader(nullptr, nullptr, 0);
  D3D11_BOX box{0, 0, 0, so_bytes, 1, 1};
  uint32_t stoff = stage->used; stage->used += (so_bytes + 255) & ~255u;
  context->CopySubresourceRegion(stage->buf.Get(), 0, stoff, 0, 0, mex_so.Get(), 0, &box);
  if (own_stage) { MexStageClose(); context->Flush(); }
  { MexPending np; np.stage = stage; np.off = stoff; np.count = count; np.vs = shaders[0]; np.frame = g_frame;
    MexStreamRanges(vse, np); mex_pending.push_back(std::move(np)); }
  mex_pending.back().seq = ++mex_seq; ++perf.mex;
  mex_pending.back().cpu_recs = std::move(cpu_recs);
  // GPU-patchable pass (known destination, formats the compute shader packs): keep a GPU copy of the records so vertex
  // fetches of the results can be patched on the GPU instead of waiting for the readback. NX_NOMEXGPU=1 = always wait.
  static const bool nogpu = getenv("NX_NOMEXGPU") != nullptr;
  if (!nogpu && mex_gpu_cap[shaders[0]] == 1 && mex_range.count(shaders[0]) && MexPoolGet(so_bytes, mex_pending.back()))
    context->CopySubresourceRegion(mex_pending.back().gbuf.Get(), 0, 0, 0, 0, mex_so.Get(), 0, &box);
  // Results must reach guest memory before the game can observe this draw as done (it polls a fence written after it and
  // then reads the culling boxes / visibility flags on the CPU; a frame late = objects vanishing on camera cuts).
  // Default = ReX memexport_lazy_apply: applied before the next fence / interrupt / swap / CP idle (GraphicsMexPublish,
  // gpu_null.cpp) or when a later draw reads the range (MexGuard) - one GPU wait per batch instead of one per draw,
  // each of which drained the whole GPU queue. NX_MEXSYNC=1 = wait after every memexport draw; NX_MEXASYNC=1 = old
  // async (MexPoll, results up to 2 frames late).
  ++mex_vs_n[shaders[0]];
  mex_site = 6; if (MexMode() == 1) while (!mex_pending.empty()) MexFlushFront(true);
  static unsigned logged = 0;
  if (logged++ < 8) Log("nx: memexport draw vs=%016llX prim=%u count=%u queued", (unsigned long long)shaders[0], prim, count);
}
}  // namespace

// Environment flags never change while running: read each once per call site (getenv costs ~1 us; ~12 per draw).
#define NXENV(name) ([]() -> const char* { static const char* v = getenv(name); return v; }())
// F9 replay record (tools/f9_replay.cpp): ev_NNNN.drw = registers + shader hashes + the guest ranges and resolved textures
// the draw read; guest bytes go once per (addr, size, hash) to mem.bin, resolved textures to res_<addr>_g<gen>.raw.
// NX_GPUPROF=1: GPU time per shader pair from D3D11 timestamp queries, one frame in 16 (PERF8 line every 5 s).
// Key = VS hash << 32 | PS hash (upper halves); resolves (HandleCopy) = kGpCopy. "other" = frame total - keyed scopes.
namespace gpuprof {
constexpr uint64_t kGpCopy = 0xC0C0C0C0C0C0C0C0ull;
struct Rec { uint64_t key; ComPtr<ID3D11Query> a, b; };
struct Frame { ComPtr<ID3D11Query> disj, t0, t1; std::vector<Rec> recs; bool closed = false; };
static std::deque<Frame> pending; static Frame* cur = nullptr; static std::vector<ComPtr<ID3D11Query>> pool;
static std::unordered_map<uint64_t, std::pair<double, uint64_t>> acc; static double acc_total = 0; static uint64_t acc_frames = 0;
static bool On() { static const bool on = getenv("NX_GPUPROF") != nullptr; return on; }
static ComPtr<ID3D11Query> Q() {
  if (!pool.empty()) { auto q = pool.back(); pool.pop_back(); return q; }
  ComPtr<ID3D11Query> q; D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP, 0}; device->CreateQuery(&d, &q); return q;
}
static void FrameBegin(uint32_t frame) {
  if (!On() || cur || (frame & 15) || pending.size() > 8) return;
  pending.emplace_back(); cur = &pending.back();
  D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}; device->CreateQuery(&d, &cur->disj);
  cur->t0 = Q(); if (!cur->disj || !cur->t0) { pending.pop_back(); cur = nullptr; return; }
  context->Begin(cur->disj.Get()); context->End(cur->t0.Get());
}
struct Scope {
  uint64_t key = 0; ComPtr<ID3D11Query> a;
  explicit Scope(uint64_t k) { if (cur) { key = k; a = Q(); if (a) context->End(a.Get()); } }
  ~Scope() { if (cur && a) { auto b = Q(); if (b) { context->End(b.Get()); cur->recs.push_back({key, a, b}); } } }
};
static void Poll() {
  while (!pending.empty() && pending.front().closed) {
    Frame& f = pending.front(); D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (context->GetData(f.disj.Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) break;
    auto ts = [&](ID3D11Query* q, UINT64& v) { return context->GetData(q, &v, sizeof v, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK; };
    UINT64 a = 0, b = 0;
    if (!dj.Disjoint && dj.Frequency && ts(f.t0.Get(), a) && ts(f.t1.Get(), b)) {
      acc_total += (double)(b - a) * 1000.0 / dj.Frequency; ++acc_frames;
      for (auto& r : f.recs) { UINT64 x = 0, y = 0; if (ts(r.a.Get(), x) && ts(r.b.Get(), y) && y >= x) { auto& e = acc[r.key]; e.first += (double)(y - x) * 1000.0 / dj.Frequency; ++e.second; } }
    }
    pool.push_back(f.t0); pool.push_back(f.t1); for (auto& r : f.recs) { pool.push_back(r.a); pool.push_back(r.b); }
    pending.pop_front();
  }
}
static void FrameEnd() {
  if (cur) { cur->t1 = Q(); if (cur->t1) context->End(cur->t1.Get()); context->End(cur->disj.Get()); cur->closed = true; cur = nullptr; }
  Poll();
}
static void LogLine() {
  if (!On()) return;
  if (!acc_frames) { Log("nx: PERF8 gpu: no profiled frame completed"); return; }
  double nf = (double)acc_frames, keyed = 0; std::vector<std::pair<double, uint64_t>> v;
  for (auto& [k, e] : acc) { keyed += e.first; v.push_back({e.first, k}); }
  std::sort(v.rbegin(), v.rend()); char b[1400]; int o = 0;
  for (size_t i = 0; i < v.size() && i < 12 && o < 1300; ++i) {
    auto& e = acc[v[i].second];
    if (v[i].second == kGpCopy) o += snprintf(b + o, sizeof b - o, " COPY:%.2fms/%.0f", e.first / nf, e.second / nf);
    else o += snprintf(b + o, sizeof b - o, " %08X/%08X:%.2fms/%.0f", (uint32_t)(v[i].second >> 32), (uint32_t)v[i].second, e.first / nf, e.second / nf);
  }
  Log("nx: PERF8 gpu ms per frame (%llu profiled): total %.2f keyed %.2f other %.2f | top vs/ps:ms/n%s", (unsigned long long)acc_frames, acc_total / nf, keyed / nf, (acc_total - keyed) / nf, b);
  acc.clear(); acc_total = 0; acc_frames = 0;
}
}  // namespace gpuprof
static void EvVerifyDrawTextures(unsigned n);
static void EvRecordDraw(unsigned n, uint32_t initiator, uint32_t index_address, uint32_t index_info, const uint32_t* imm, uint32_t imm_dwords, ShaderEntry* vse, ShaderEntry* pse) {
  static std::set<std::tuple<uint32_t, uint32_t, uint64_t>> mem_done; static std::set<std::pair<uint32_t, uint32_t>> res_done; static std::filesystem::path dir;
  if (dir != ev_dir) { dir = ev_dir; mem_done.clear(); res_done.clear(); }
  std::ofstream mem(ev_dir / "mem.bin", std::ios::binary | std::ios::app);
  std::vector<uint32_t> out = {0x4E584452u, initiator, index_address, index_info, imm_dwords};
  for (uint32_t i = 0; i < imm_dwords; ++i) out.push_back(imm[i]);
  out.push_back((uint32_t)registers.size()); out.insert(out.end(), registers.begin(), registers.end());
  for (int k = 0; k < 2; ++k) { out.push_back((uint32_t)shaders[k]); out.push_back((uint32_t)(shaders[k] >> 32)); }
  // DMA indices: not seen by MexGuard when the index cache hits (the replay drew those meshes with zeroed indices).
  // Vertex fetch buffers: not seen by MexGuard when the page tracker skips their validation.
  if (vse) for (uint32_t c : vse->t.vfetch_slots) { uint32_t d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1], sz = ((d1 >> 2) & 0xFFFFFF) * 4;
    if ((d0 & 3) == 3 && sz && sz <= (64u << 20)) ev_ranges.push_back({((d0 >> 2) << 2) & 0x1FFFFFFF, sz}); }
  if (((initiator >> 6) & 3) == 0 && index_address && (initiator >> 16)) ev_ranges.push_back({index_address & 0x1FFFFFFF, (initiator >> 16) * (((initiator >> 11) & 1) ? 4u : 2u)});
  std::sort(ev_ranges.begin(), ev_ranges.end()); ev_ranges.erase(std::unique(ev_ranges.begin(), ev_ranges.end()), ev_ranges.end());
  out.push_back((uint32_t)ev_ranges.size());
  for (auto [a, sz] : ev_ranges) {
    sz = (std::min(sz, 64u << 20) + 3) & ~3u; uint64_t h = HashGuestDwords((const uint32_t*)Phys(a), sz / 4);
    out.push_back(a); out.push_back(sz); out.push_back((uint32_t)h); out.push_back((uint32_t)(h >> 32));
    if (mem_done.insert({a, sz, h}).second) { uint32_t hd[4] = {a, sz, (uint32_t)h, (uint32_t)(h >> 32)}; mem.write((const char*)hd, 16); mem.write((const char*)Phys(a), sz); }
  }
  std::vector<uint32_t> res;
  for (ShaderEntry* e : {vse, pse}) if (e) for (uint32_t c : e->t.tex_slots) {
    uint32_t a = (registers[0x4800 + c * 6 + 1] & 0xFFFFF000u) & 0x1FFFFFFF;
    auto it = resolved.find(a); if (it == resolved.end() || !it->second.tex) continue;
    uint32_t g = res_gen[a]; res.push_back(a); res.push_back(g);
    if (res_done.insert({a, g}).second) { char nm[64]; snprintf(nm, sizeof nm, "res_%08X_g%u.raw", a, g); DumpRawTex(it->second.tex.Get(), nm); }
  }
  out.push_back((uint32_t)res.size() / 2); out.insert(out.end(), res.begin(), res.end());
  char nm[32]; snprintf(nm, sizeof nm, "ev_%04u.drw", n);
  std::ofstream(ev_dir / nm, std::ios::binary).write((const char*)out.data(), out.size() * 4);
}
static void DrawGeometry(uint32_t initiator, uint32_t index_address, uint32_t index_info, const uint32_t* imm, uint32_t imm_dwords) {
  DrawProf(0);
  TexApplyCpuWrites();
  static unsigned stats_logged = 0;
  uint32_t prim = initiator & 63, src_select = (initiator >> 6) & 3, count = initiator >> 16;
  bool idx32 = (initiator >> 11) & 1;
  if (!count) return;
  static const char* tv = NXENV("NX_TRACE_VS");
  if (tv && trace_frame == ~0ull) { char h[24]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(shaders[0] >> 32)); if (strstr(tv, h)) { trace_frame = g_frame + (NXENV("NX_TRACE_DELAY") ? atoi(NXENV("NX_TRACE_DELAY")) : 30); Log("nx: TRACE_VS seen at frame %u, tracing frame %llu", g_frame, (unsigned long long)trace_frame); } }
  if (const char* tf = NXENV("NX_TRACE_FRAME")) if ((uint64_t)g_frame == (uint64_t)atoll(tf)) trace_frame = g_frame;
  bool trace = (uint64_t)g_frame == trace_frame;
  bool depth_only = (registers[kRB_MODECONTROL] & 7) == 5;
  auto* vse = GetShader(shaders[0], false);
  DrawProf(9); MexPoll(true); DrawProf(10);
  if (vse && vse->mex_gs) RunMemexport(vse, prim, src_select, count, idx32, index_address, index_info, imm, imm_dwords);
  DrawProf(11);
  auto* pse = GetShader(shaders[1], true);
  if (trace) Log("nx: TRACE draw prim=%u n=%u vs=%016llX(%s) ps=%016llX(%s) rtbase=%X pitch=%u msaa=%u blend=%X depth=%X vte=%X mask=%X dinfo=%X sref=%08X sbf=%08X", prim, count,
      (unsigned long long)shaders[0], vse ? "ok" : "FAIL", (unsigned long long)shaders[1], pse ? "ok" : "FAIL", registers[kRB_COLOR_INFO] & 0xFFF, registers[kRB_SURFACE_INFO] & 0x3FFF,
      (registers[kRB_SURFACE_INFO] >> 16) & 3, registers[kRB_BLENDCONTROL0], registers[kRB_DEPTHCONTROL], registers[kPA_CL_VTE_CNTL], registers[kRB_COLOR_MASK], registers[kRB_DEPTH_INFO], registers[0x210D], registers[0x210C]);
  if (!vse || (!pse && !depth_only)) return;
  if (const char* sk = NXENV("NX_SKIP")) { char h[24]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(shaders[1] >> 32)); if (strstr(sk, h)) return; }
  EnsureCommon();
  // Render target.
  uint32_t color = registers[kRB_COLOR_INFO], base = color & 0xFFF, pitch = registers[kRB_SURFACE_INFO] & 0x3FFF;
  uint32_t scr_br = registers[kPA_SC_WINDOW_SCISSOR_BR];
  // Clears are rect draws with an 8192x8192 scissor: clamp instead of dropping them.
  // NX_CLEARS=1 (experimental): clamp instead of dropping them; still under validation.
  static const bool clears = NXENV("NX_NOCLEARS") == nullptr;  // D3D Clear rects, as Xenia (on by default)
  uint32_t rw = pitch ? pitch : 1280, rh = std::max(720u, ((scr_br >> 16) & 0x7FFF));
  if (clears) rh = std::min(rh, kRtH);
  // MSAA surfaces cover the same EDRAM tiles as a 1x surface scaled by the sample layout
  // (2x: samples stacked vertically; 4x: 2x2). The host proxy is 1x, so scale pixel space.
  uint32_t msaa = (registers[kRB_SURFACE_INFO] >> 16) & 3;
  float sx = clears && msaa >= 2 ? 2.f : 1.f, sy = clears && msaa >= 1 ? 2.f : 1.f;
  if (trace && prim == 8) {  // clear rect diagnostics: surfaces + raw vertex data (7 floats per vertex: xyz rgba)
    uint32_t c = vse->t.vfetch_slots.empty() ? 0 : vse->t.vfetch_slots[0], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1];
    const uint32_t* g = (const uint32_t*)Phys((d0 >> 2) << 2); char b[600]; int o = 0;
    for (int k = 0; k < 21 && (uint32_t)k < ((d1 >> 2) & 0xFFFFFF); ++k) { uint32_t u = Swap32(g[k], d1 & 3); float f; memcpy(&f, &u, 4); o += snprintf(b + o, sizeof b - o, " %g", f); }
    Log("nx: TRACE   CLEAR color_info=%08X depth_info=%08X surf=%08X msaa=%u depthctl=%08X stencil=%08X cmask=%X scBR=%08X vtx:%s", registers[kRB_COLOR_INFO], registers[kRB_DEPTH_INFO], registers[kRB_SURFACE_INFO], msaa, registers[kRB_DEPTHCONTROL], registers[0x210D], registers[kRB_COLOR_MASK], scr_br, b);
  }
  if (rw > 1920 || rh > 1088) return;
  DXGI_FORMAT rt_format = GetColorTargetFormat(color);
  const float rsc = TargetScale(rt_format);
  HostTexture& rt = GetTexture(edram_targets, EdramKey(base, rt_format), Sz(kRtW, rsc), Sz(kRtH, rsc), rt_format);
  if (trace && prim != 1) Log("nx: TRACE   RT format=%u host=%u", (color >> 16) & 0xF, (uint32_t)rt_format);
  if (!rt.rtv) return;
  uint32_t depthctl = registers[kRB_DEPTHCONTROL];
  DepthTexture& dp = ScaledDepth(registers[kRB_DEPTH_INFO] & 0xFFF, rsc);
  ID3D11RenderTargetView* rtv = rt.rtv.Get();
  // Viewport and VS position transform.
  uint32_t vte = registers[kPA_CL_VTE_CNTL];
  D3D11_VIEWPORT vp{0, 0, (float)rw, (float)rh, 0, 1};
  float misc[16] = {1, 1, 0, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 0, 0};
  uint32_t param_pos = (registers[0x2181] >> 8) & 255;
  if ((registers[0x2180] & (1u << 18)) && param_pos < 16) misc[8] = (float)param_pos;
  misc[9] = prim == 1 ? 1.f : 0.f;
  { uint32_t cc = registers[0x2202]; if (cc & 8) { misc[10] = (float)((cc & 7) + 1); misc[11] = RegF(0x210E); }  // fixed-function alpha test
    if ((cc & 0x10) && !NXENV("NX_NOA2M")) misc[12] = (float)((cc >> 24) | 0x100); }  // alpha to mask (offsets + enable), as Xenia's system constant
  if (vte & 1) {
    float xs = RegF(kPA_CL_VPORT_XSCALE), xo = RegF(kPA_CL_VPORT_XSCALE + 1), ys = RegF(kPA_CL_VPORT_XSCALE + 2), yo = RegF(kPA_CL_VPORT_XSCALE + 3);
    if (xs != 0 && ys != 0) { vp.TopLeftX = xo - fabsf(xs); vp.Width = 2 * fabsf(xs); vp.TopLeftY = yo - fabsf(ys); vp.Height = 2 * fabsf(ys); }
    if (vte & 0x10) { misc[5] = RegF(kPA_CL_VPORT_XSCALE + 4); misc[6] = RegF(kPA_CL_VPORT_XSCALE + 5); }
    if (const char* zb = NXENV("NX_ZBIAS_PATCH")) if ((prim == 18 || NXENV("NX_ZBIAS_ALL")) && (registers[kRB_COLOR_MASK] & 0xF)) misc[6] += (float)atof(zb) * ((((depthctl >> 4) & 7) == 6 || ((depthctl >> 4) & 7) == 4) ? 1.f : -1.f);  // debug: nudge patch depth towards the camera  // z scale/offset applied in the vertex shader (D3D11 requires MinDepth <= MaxDepth)
  } else {
    misc[0] = 2.0f / rw; misc[1] = -2.0f / rh; misc[2] = -1; misc[3] = 1;
    if (vte & 0x100) misc[4] = 1;  // XY already divided by W
  }
  // FP16 is the shared EDRAM proxy, so emulate cfmt=2 packing for overwrites
  // without reallocating an aliased EDRAM target.
  uint32_t blend_ctl = registers[kRB_BLENDCONTROL0];
  bool blend_on = !((blend_ctl & 31) == 1 && ((blend_ctl >> 8) & 31) == 0 && ((blend_ctl >> 16) & 31) == 1 && ((blend_ctl >> 24) & 31) == 0 && ((blend_ctl >> 5) & 7) == 0 && ((blend_ctl >> 21) & 7) == 0);
  uint32_t target_cfmt = (color >> 16) & 0xF;
  if (prim != 18 && !blend_on && target_cfmt == 2) misc[7] = 2;
  // PA_SU_VTX_CNTL.pix_center == kD3DZero (D3D9 pixel centres at .0): Xenia adds half a pixel to the window offset.
  // Done as an NDC offset (misc.zw, scaled by w in the VS) so the viewport rectangle itself is unchanged.
  static const bool nohalf = NXENV("NX_NOHALFPIXEL") != nullptr;
  if (!nohalf && !(registers[0x2302] & 1) && vp.Width > 0 && vp.Height > 0) { misc[2] += 1.f / vp.Width; misc[3] -= 1.f / vp.Height; }
  // Window offset and scissor, as Xenia (draw_util GetHostViewportInfo / GetScissor). The lightmap tile-copy shader
  // must use the same window transform and clipping as ResolveRegion, or it draws neighbouring pixels into each bake.
  // Apply that rule only to this cfmt=5 copy pass; NX_WINOFS=1 remains the explicit global diagnostic override.
  static const bool winofs_on = NXENV("NX_WINOFS") != nullptr;
  static const bool bake_winofs = NXENV("NX_BAKEWINOFS") != nullptr;  // 2026-12-16: opt-in (flicker report on the 21:38 build)
  const bool bake_tile_copy = bake_winofs && target_cfmt == 5 && (uint32_t)(shaders[1] >> 32) == 0x3A4E8D32u;
  const bool use_window_clip = winofs_on || bake_tile_copy;
  const bool nowinofs = !use_window_clip, noscissor = !use_window_clip, vpclamp = !use_window_clip;
  const uint32_t wo = registers[0x2080]; const int32_t wox = ((int32_t)(wo << 17)) >> 17, woy = ((int32_t)((wo >> 16) << 17)) >> 17;
  if (!nowinofs && ((registers[kPA_SU_SC_MODE_CNTL] >> 16) & 1)) { vp.TopLeftX += (float)wox; vp.TopLeftY += (float)woy; }
  D3D11_RECT scissor{0, 0, 16384, 16384};
  if (!noscissor) {
    uint32_t tl = registers[kPA_SC_WINDOW_SCISSOR_TL], br = registers[kPA_SC_WINDOW_SCISSOR_BR], stl = registers[0x200E], sbr = registers[0x200F];
    auto s15 = [](uint32_t v) { return ((int32_t)(v << 17)) >> 17; };
    int32_t x0 = (int32_t)(tl & 0x7FFF), y0 = (int32_t)((tl >> 16) & 0x7FFF), x1 = (int32_t)(br & 0x7FFF), y1 = (int32_t)((br >> 16) & 0x7FFF);
    if (!(tl >> 31)) { x0 += wox; y0 += woy; x1 += wox; y1 += woy; }  // window_offset_disable clear
    x0 = std::max(x0, s15(stl)); y0 = std::max(y0, s15(stl >> 16)); x1 = std::min(x1, s15(sbr)); y1 = std::min(y1, s15(sbr >> 16));
    x0 = std::max(x0, 0); y0 = std::max(y0, 0);
    if (x1 <= x0 || y1 <= y0) return;  // empty scissor: nothing is drawn (Xenia skips the draw)
    scissor = {(LONG)(x0 * sx * rsc), (LONG)(y0 * sy * rsc), (LONG)(x1 * sx * rsc), (LONG)(y1 * sy * rsc)};
  }
  vp.TopLeftX *= sx * rsc; vp.Width *= sx * rsc; vp.TopLeftY *= sy * rsc; vp.Height *= sy * rsc;
  misc[13] = (float)rsc;  // xe_misc3.y: pixel position -> guest pixels
  // Temporal upscaler: full-screen fp16 targets of the scene phase get the motion-vector target in slot 4; their 3D
  // draws (viewport transform + depth test) are jittered, and the opaque depth-writing ones write motion vectors.
  const bool mv_bound = TemporalOn() && !g_post_phase && rt_format == DXGI_FORMAT_R16G16B16A16_FLOAT && rw * sx >= 1280.f && prim != 8;
  const bool jit = mv_bound && (depthctl & 2) && (vte & 1);
  const bool mvw = jit && (depthctl & 4) && !blend_on;
  HostTexture* mvt = nullptr;
  if (mv_bound) {
    mvt = &GetTexture(mv_tex, 0, Sz(kRtW, rsc), Sz(kRtH, rsc), DXGI_FORMAT_R16G16_FLOAT);
    if (g_mv_frame != g_frame) {  // first scene draw of the frame: clear, next jitter phase
      g_mv_frame = g_frame;
      if (mvt->rtv) { float z[4] = {}; context->ClearRenderTargetView(mvt->rtv.Get(), z); }
      const float ratio = ResScale() / RenderScale();
      const uint32_t phases = std::max(8u, (uint32_t)(8.f * ratio * ratio + 0.5f)), k = (uint32_t)(g_frame % phases) + 1;
      g_jit[0] = Halton(k, 2) - 0.5f; g_jit[1] = Halton(k, 3) - 0.5f;
    }
    if (!mvt->rtv) mvt = nullptr;
  }
  float mvc[4] = {mvw ? 1.f : 0.f, jit ? 2.f * g_jit[0] / vp.Width : 0.f, jit ? -2.f * g_jit[1] / vp.Height : 0.f, 0.f};
  if (vpclamp && vp.TopLeftX < 0) { vp.Width += vp.TopLeftX; vp.TopLeftX = 0; }
  if (vpclamp && vp.TopLeftY < 0) { vp.Height += vp.TopLeftY; vp.TopLeftY = 0; }
  vp.MinDepth = 0.f; vp.MaxDepth = 1.f;
  if (vp.Width < 1 || vp.Height < 1) return;
  DrawProf(1);  // setup: shaders, RT, depth, viewport
  // Constants.
  UploadConstants(cb_vs.Get(), kSQ_VS_CONST, vse->t.fc_count);
  // Lightmap PS F195DF3A with an all-zero lightmap-UV stream (vfetch const 94). Some globals_models.bnk meshes have no
  // lightmap UVs ON THE DISC (Tomb_Floor_BrokenEdge_V1: entry at globals_models.bnk.dat+0x55C2CE8 inflates to exactly
  // the bytes the loader copies, UV stream all zero; verified 2026-12-16). With UV 0 the shader samples the exact corner
  // of its atlas tile (fc54/fc53 .zw) and bilinear filtering takes 3/4 from the neighbouring tiles - here G-layer tiles,
  // pure green: the green floors. NX_NOLMUVFIX=1 disables (console-exact corner sample).
  uint32_t lm_fix_idx[2] = {0, 0}, lm_fix_save[4] = {};
  if (pse && (uint32_t)(shaders[1] >> 32) == 0xF195DF3Au) {
    static const bool nolmuv = getenv("NX_NOLMUVFIX") != nullptr;
    bool uses94 = false; for (uint32_t c : vse->t.vfetch_slots) uses94 |= c == 94;
    uint32_t d0 = registers[0x4800 + 94 * 2], d1 = registers[0x4800 + 94 * 2 + 1], sz = ((d1 >> 2) & 0xFFFFFF) * 4;
    if (!nolmuv && uses94 && (d0 & 3) == 3 && sz && sz <= (1u << 20)) {
      const uint8_t* m = Phys(d0 & 0x1FFFFFFC); uint32_t i = 0;
      while (i < sz && !m[i]) ++i;
      // Material key: the diffuse texture (fetch 0) base plus the atlas (fetch 7) base. Lightmapped draws of a material record their tile centres; a
      // UV-less mesh of the same material (Tomb_Floor_BrokenEdge next to the other AT_Floor_Block pieces) takes the
      // lighting of the latest one, i.e. of the floor around it.
      struct LmTile { float cz, cw, gz, gw; };
      static std::unordered_map<uint64_t, LmTile> lm_by_mat;
      uint64_t mat = (uint64_t)(registers[0x4800 + 0 * 6 + 1] & 0xFFFFF000u) << 32 | (registers[0x4800 + 7 * 6 + 1] & 0xFFFFF000u);
      uint32_t pbm = registers[kSQ_PS_CONST] & 0x1FF;
      if (i < sz && 0x4000 + (pbm + 54) * 4 + 3 < 0x4800) {
        uint32_t ic = 0x4000 + (pbm + 54) * 4, ig = 0x4000 + (pbm + 53) * 4;
        if (lm_by_mat.size() > 4096) lm_by_mat.clear();
        lm_by_mat[mat] = {RegF(ic + 2) + 0.5f * RegF(ic), RegF(ic + 3) + 0.5f * RegF(ic + 1), RegF(ig + 2) + 0.5f * RegF(ig), RegF(ig + 3) + 0.5f * RegF(ig + 1)};
      }
      if (i == sz) {
        uint32_t pb = registers[kSQ_PS_CONST] & 0x1FF;
        auto lmm = lm_by_mat.find(mat);
        static const bool nomat = getenv("NX_LMUVNOMAT") != nullptr;
        // The mesh's own tiles are constant (colour black, G 0: the baker had no texels), so its own tile centre renders
        // black. On the console the corner sample takes 3/4 of its value from the neighbouring tiles: borrow the nearest
        // neighbouring lightmap instead, keeping the types apart (colour data for fetch 7, G data for fetch 3, which is
        // what makes the corner sample green here). Tiles are classified from their centre DXT1 block in guest memory.
        // NX_LMUVOWN=1: own tile centre (black).
        static const bool own = getenv("NX_LMUVOWN") != nullptr;
        float sx = 0, sy = 0, cz = 0, cw = 0, gz = 0, gw = 0; bool borrowed = false; const char* lmsrc = "own tile centre";
        if (0x4000 + (pb + 54) * 4 + 3 < 0x4800) {
          uint32_t ic = 0x4000 + (pb + 54) * 4, ig = 0x4000 + (pb + 53) * 4;
          sx = RegF(ic); sy = RegF(ic + 1); cz = RegF(ic + 2); cw = RegF(ic + 3); gz = RegF(ig + 2); gw = RegF(ig + 3);
          const uint32_t* t = &registers[0x4800 + 7 * 6];
          uint32_t base = t[1] & 0xFFFFF000u, W = (t[2] & 0x1FFF) + 1, H = ((t[2] >> 13) & 0x1FFF) + 1, pitch = ((t[0] >> 22) & 0x1FF) * 32;
          bool tiled = (t[0] >> 31) & 1, dxt1 = (t[1] & 0x3F) == 18;
          int nx_t = sx > 0 ? (int)lrintf(1.f / sx) : 0, ny_t = sy > 0 ? (int)lrintf(1.f / sy) : 0;
          // Type of the DXT1 block at a normalized atlas point: 0 invalid/black, 1 colour, 2 G-only (R<=2, B=0).
          auto kind_at = [&](float u, float v) -> int {
            if (!dxt1 || !tiled || pitch < W || !(u >= 0.f && u < 1.f && v >= 0.f && v < 1.f)) return 0;
            uint32_t x = (uint32_t)(u * W) >> 2, y = (uint32_t)(v * H) >> 2, p = ((pitch >> 2) + 31) & ~31u;
            uint32_t macro = ((x >> 5) + (y >> 5) * (p >> 5)) << 10, micro = ((x & 7) + ((y & 0xE) << 2)) << 3;
            uint32_t off = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 1) << 4);
            uint32_t a = ((off & ~0x1FFu) << 3) + ((y & 16) << 7) + ((off & 0x1C0) << 2) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (off & 0x3F);
            const uint8_t* b = Phys(base + a);
            uint32_t c0 = (b[0] << 8) | b[1], c1 = (b[2] << 8) | b[3];
            if (!c0 && !c1) return 0;
            if (std::max(c0 >> 11, c1 >> 11) <= 2 && !(c0 & 31) && !(c1 & 31)) return (((c0 >> 5) & 63) | ((c1 >> 5) & 63)) ? 2 : 0;
            return 1;
          };
          auto valid = [&](const LmTile& t) { return kind_at(t.cz, t.cw) == 1 && kind_at(t.gz, t.gw) == 2; };
          // The choice is made once per mesh instance (its own colour/G tiles + atlas) and kept: "the latest draw of the
          // material" depends on the draw order, which changes with the camera, so re-choosing every draw flickered.
          static std::unordered_map<uint64_t, LmTile> lm_pick;
          uint32_t kb[4]; memcpy(&kb[0], &cz, 4); memcpy(&kb[1], &cw, 4); memcpy(&kb[2], &gz, 4); memcpy(&kb[3], &gw, 4);
          uint64_t ikey = ((uint64_t)(kb[0] ^ (kb[1] * 0x9E3779B1u)) << 32 | (kb[2] ^ (kb[3] * 0x85EBCA77u))) ^ ((uint64_t)base * 0xC2B2AE3D27D4EB4Full);
          auto pk = lm_pick.find(ikey);
          if (!own && pk != lm_pick.end() && !valid(pk->second)) { lm_pick.erase(pk); pk = lm_pick.end(); }  // tile reallocated since
          if (!own && pk != lm_pick.end()) { cz = pk->second.cz; cw = pk->second.cw; gz = pk->second.gz; gw = pk->second.gw; borrowed = true; lmsrc = "kept choice"; }
          if (!own && !borrowed && !nomat && lmm != lm_by_mat.end() && valid(lmm->second)) { cz = lmm->second.cz; cw = lmm->second.cw; gz = lmm->second.gz; gw = lmm->second.gw; borrowed = true; lmsrc = "lightmap of the same material"; }
          if (!own && !borrowed && dxt1 && tiled && nx_t >= 4 && ny_t >= 4 && nx_t <= 64 && ny_t <= 64 && pitch >= W) {
            int ts = (int)W / nx_t, tsy = (int)H / ny_t;
            int ctx_ = (int)lrintf(cz * nx_t), cty = (int)lrintf(cw * ny_t), dgx = (int)lrintf(gz * nx_t) - ctx_, dgy = (int)lrintf(gw * ny_t) - cty;
            auto kind = [&](int tx, int ty) -> int {  // 0 invalid/black, 1 colour, 2 G-only
              if (tx < 0 || ty < 0 || tx >= nx_t || ty >= ny_t) return 0;
              uint32_t x = (uint32_t)(tx * ts + ts / 2) >> 2, y = (uint32_t)(ty * tsy + tsy / 2) >> 2, p = ((pitch >> 2) + 31) & ~31u;
              uint32_t macro = ((x >> 5) + (y >> 5) * (p >> 5)) << 10, micro = ((x & 7) + ((y & 0xE) << 2)) << 3;
              uint32_t off = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 1) << 4);
              uint32_t a = ((off & ~0x1FFu) << 3) + ((y & 16) << 7) + ((off & 0x1C0) << 2) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (off & 0x3F);
              const uint8_t* b = Phys(base + a);
              uint32_t c0 = (b[0] << 8) | b[1], c1 = (b[2] << 8) | b[3];
              if (!c0 && !c1) return 0;
              if (std::max(c0 >> 11, c1 >> 11) <= 2 && !(c0 & 31) && !(c1 & 31)) return (((c0 >> 5) & 63) | ((c1 >> 5) & 63)) ? 2 : 0;
              return 1;
            };
            if (dgx || dgy) for (int r = 1; r <= 3 && !borrowed; ++r)
              for (int dy = -r; dy <= r && !borrowed; ++dy) for (int dx = -r; dx <= r && !borrowed; ++dx) {
                if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                int qx = ctx_ + dx, qy = cty + dy;
                if ((qx == ctx_ && qy == cty) || (qx == ctx_ + dgx && qy == cty + dgy)) continue;
                if (kind(qx, qy) == 1 && kind(qx + dgx, qy + dgy) == 2) {
                  cz = (qx + 0.5f) / nx_t; cw = (qy + 0.5f) / ny_t; gz = (qx + dgx + 0.5f) / nx_t; gw = (qy + dgy + 0.5f) / ny_t; borrowed = true; lmsrc = "nearest neighbouring atlas lightmap";
                }
              }
          }
          if (!borrowed) { cz += 0.5f * sx; cw += 0.5f * sy; gz += 0.5f * RegF(ig); gw += 0.5f * RegF(ig + 1); }
          else if (pk == lm_pick.end()) { if (lm_pick.size() > 4096) lm_pick.clear(); lm_pick[ikey] = {cz, cw, gz, gw}; }
          const uint32_t idxs[2] = {ig, ic}; const float zw[2][2] = {{gz, gw}, {cz, cw}};
          for (int k = 0; k < 2; ++k) {
            uint32_t idx = idxs[k];
            lm_fix_idx[k] = idx; lm_fix_save[k * 2] = registers[idx + 2]; lm_fix_save[k * 2 + 1] = registers[idx + 3];
            memcpy(&registers[idx + 2], &zw[k][0], 4); memcpy(&registers[idx + 3], &zw[k][1], 4);
          }
        }
        if (lm_fix_idx[0]) { ++const_gen[0]; ++const_gen[1]; }
        static uint32_t n_new = 0, n_kept = 0, n_last = 0, f_last = 0; (strcmp(lmsrc, "kept choice") ? n_new : n_kept)++;
        if ((uint32_t)g_frame - f_last >= 300) { if (n_new != n_last) Log("nx: lmuv frame=%u new choices=%u (total) kept draws=%u", (uint32_t)g_frame, n_new, n_kept); n_last = n_new; f_last = (uint32_t)g_frame; }
        static int logged = 0; if (strcmp(lmsrc, "kept choice") && logged++ < 16) Log("nx: lightmap UV stream %08X+%X is all zero: %s (colour %.4f,%.4f G %.4f,%.4f)", d0 & 0x1FFFFFFC, sz,
                                                     lmsrc, cz, cw, gz, gw);
      }
    }
  }
  UploadConstants(cb_ps.Get(), kSQ_PS_CONST, pse ? pse->t.fc_count : 0);
  if (lm_fix_idx[0]) {
    for (int k = 0; k < 2; ++k) if (lm_fix_idx[k]) { registers[lm_fix_idx[k] + 2] = lm_fix_save[k * 2]; registers[lm_fix_idx[k] + 3] = lm_fix_save[k * 2 + 1]; }
    ++const_gen[0]; ++const_gen[1];
  }
  if (trace && prim != 1) {
    Log("nx: TRACE   vp=%.1f,%.1f %.1fx%.1f z %.2f-%.2f misc=%.4f %.4f %.4f %.4f clip=%08X", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth, misc[0], misc[1], misc[2], misc[3], registers[0x2204]);
    { uint32_t b2 = Reg(kSQ_VS_CONST) & 0x1FF; auto C = [&](uint32_t k, uint32_t c) { return RegF(0x4000 + (b2 + k) * 4 + c); };
      Log("nx: TRACE   RAW c253=%08X %08X %08X %08X c254=%08X %08X %08X %08X c255=%08X %08X %08X %08X c256=%08X %08X", registers[0x4000+253*4], registers[0x4000+253*4+1], registers[0x4000+253*4+2], registers[0x4000+253*4+3], registers[0x4000+254*4], registers[0x4000+254*4+1], registers[0x4000+254*4+2], registers[0x4000+254*4+3], registers[0x4000+255*4], registers[0x4000+255*4+1], registers[0x4000+255*4+2], registers[0x4000+255*4+3], registers[0x4000+256*4], registers[0x4000+256*4+1]);
      Log("nx: TRACE   VSC c254=%g %g %g %g c11=%g %g %g %g c113=%g %g %g %g c114=%g %g %g %g", C(254,0), C(254,1), C(254,2), C(254,3), C(11,0), C(11,1), C(11,2), C(11,3), C(113,0), C(113,1), C(113,2), C(113,3), C(114,0), C(114,1), C(114,2), C(114,3));
      Log("nx: TRACE   SQ_VS_CONST=%08X SQ_PS_CONST=%08X c9=%g %g %g %g c28=%g %g %g %g c255=%g %g %g %g", Reg(kSQ_VS_CONST), Reg(kSQ_PS_CONST), C(9,0), C(9,1), C(9,2), C(9,3), C(28,0), C(28,1), C(28,2), C(28,3), C(255,0), C(255,1), C(255,2), C(255,3)); }
    Log("nx: TRACE   vport regs xs=%g xo=%g ys=%g yo=%g zs=%g zo=%g scTL=%08X scBR=%08X winoff=%08X sc=%08X vte=%08X", RegF(0x210F), RegF(0x2110), RegF(0x2111), RegF(0x2112), RegF(0x2113), RegF(0x2114), registers[0x2081], registers[0x2082], registers[0x2080], registers[0x2205], registers[0x2206]);
    { uint32_t pb = Reg(kSQ_PS_CONST) & 0x1FF; auto P = [&](uint32_t k, uint32_t c) { return RegF(0x4000 + (pb + k) * 4 + c); };
      Log("nx: TRACE   PSC c11=%g %g %g %g c19=%g %g %g %g c20=%g %g %g %g c22=%g %g %g %g c29=%g %g c32=%g c67=%g %g %g %g c68=%g %g %g c88=%g %g %g c253=%g %g %g %g c254=%g %g %g %g",
          P(11,0), P(11,1), P(11,2), P(11,3), P(19,0), P(19,1), P(19,2), P(19,3), P(20,0), P(20,1), P(20,2), P(20,3), P(22,0), P(22,1), P(22,2), P(22,3), P(29,0), P(29,1), P(32,0), P(67,0), P(67,1), P(67,2), P(67,3), P(68,0), P(68,1), P(68,2), P(88,0), P(88,1), P(88,2), P(253,0), P(253,1), P(253,2), P(253,3), P(254,0), P(254,1), P(254,2), P(254,3));
      Log("nx: TRACE   bool=%08X %08X %08X %08X %08X %08X %08X %08X ps c31=%g %g %g %g c47=%g %g c48=%g %g %g %g c255=%g %g %g %g", registers[0x4900], registers[0x4901], registers[0x4902], registers[0x4903], registers[0x4904], registers[0x4905], registers[0x4906], registers[0x4907], P(31,0), P(31,1), P(31,2), P(31,3), P(47,0), P(47,1), P(48,0), P(48,1), P(48,2), P(48,3), P(255,0), P(255,1), P(255,2), P(255,3)); }
    uint32_t vb = Reg(kSQ_VS_CONST) & 0x1FF; Log("nx: TRACE   vs const base=%u: c0=%g %g %g %g c1=%g %g %g %g c2=%g %g %g %g c3=%g %g %g %g", vb, RegF(0x4000+vb*4), RegF(0x4001+vb*4), RegF(0x4002+vb*4), RegF(0x4003+vb*4), RegF(0x4004+vb*4), RegF(0x4005+vb*4), RegF(0x4006+vb*4), RegF(0x4007+vb*4), RegF(0x4008+vb*4), RegF(0x4009+vb*4), RegF(0x400A+vb*4), RegF(0x400B+vb*4), RegF(0x400C+vb*4), RegF(0x400D+vb*4), RegF(0x400E+vb*4), RegF(0x400F+vb*4));
  }
  DrawProf(2);  // constants
  // Vertex fetch buffers.
  ID3D11ShaderResourceView* vsrv[32] = {};
  ID3D11SamplerState* vs_smp[16] = {}; uint32_t tsw_vs[32] = {}; TexScalesOne(tsw_vs);
  for (size_t i = 0; i < vse->t.tex_slots.size() && i < 16; ++i) {  // vertex texture fetch (heightmaps etc.)
    uint32_t c = vse->t.tex_slots[i], swz = 0;
    ID3D11ShaderResourceView* v = GetGuestTexture(c, swz);
    if (trace && prim != 1) Log("nx: TRACE   VTX tex slot=%zu idx=%u %s swz=%05X", i, c, v ? "ok" : "MISSING", swz);
    vsrv[16 + i] = v ? v : white_srv.Get();
    vs_smp[i] = v ? GetSampler(&registers[0x4800 + c * 6]) : sampler_linear.Get();
    tsw_vs[i] = v ? swz : ((0) | (1 << 3) | (2 << 6) | (3 << 9));
  }
  if (!cb_tex_vs) { D3D11_BUFFER_DESC d{}; d.ByteWidth = 128; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&d, nullptr, &cb_tex_vs); }
  WriteCb64(cb_tex_vs.Get(), tsw_vs, g_last_tsw_vs, g_have_tsw_vs);
  raw_keep.clear();  // NX_NOVBCACHE views of the previous draw (bound already: the context holds them)
  DrawProf(3);  // VS textures + vertex fetch
  // Pixel textures: placeholder until the texture cache exists.
  ID3D11ShaderResourceView* psrv[32] = {}; ID3D11SamplerState* ps_smp[16] = {};
  uint32_t tsw[32] = {}; TexScalesOne(tsw);
  bool missing = false;
  for (size_t i = 0; !depth_only && i < pse->t.tex_slots.size() && i < 16; ++i) {
    uint32_t c = pse->t.tex_slots[i], swz = 0;
    DrawProf(4); ID3D11ShaderResourceView* v = GetGuestTexture(c, swz); DrawProf(12);
    if (v && g_tex_scale != 1.f) memcpy(&tsw[16 + i], &g_tex_scale, 4);  // texel offsets / unnormalized coords in guest texels
    if (trace) { xe::xe_gpu_texture_fetch_t tf; memcpy(&tf, &registers[0x4800 + c * 6], 24); Log("nx: TRACE   tex slot=%zu idx=%u base=%08X fmt=%u dim=%u %s %ux%u mem=%08X %08X %08X %08X resolved=%d swz=%05X", i, c, (uint32_t)tf.base_address << 12, (uint32_t)tf.format, (uint32_t)tf.dimension, v ? "ok" : "MISSING", (uint32_t)tf.size_2d.width + 1, (uint32_t)tf.size_2d.height + 1, ((const uint32_t*)Phys((uint32_t)tf.base_address << 12))[0], ((const uint32_t*)Phys((uint32_t)tf.base_address << 12))[1], ((const uint32_t*)Phys((uint32_t)tf.base_address << 12))[2], ((const uint32_t*)Phys((uint32_t)tf.base_address << 12))[3], (int)resolved.count(((uint32_t)tf.base_address << 12) & 0x1FFFFFFF), swz); }
    if (!v) missing = true;
    psrv[i] = v ? v : white_srv.Get();
    ps_smp[i] = v ? GetSampler(&registers[0x4800 + c * 6]) : sampler_linear.Get();
    tsw[i] = v ? swz : 0xA00 | 0x688;  // default: pass-through xyzw (0,1,2,3 -> 0o3210)
    if (!v) tsw[i] = (0) | (1 << 3) | (2 << 6) | (3 << 9);
  }
  uint32_t cmask = registers[kRB_COLOR_MASK] & 0xF;
  if (missing && ((((depthctl >> 1) & 1) && ((depthctl >> 2) & 1)) || cmask == 0)) {
    static std::set<uint64_t> skipped; if (skipped.insert(shaders[1]).second) Log("nx: draw skipped (missing texture, writes depth/no color) ps=%016llX", (unsigned long long)shaders[1]);
    return;
  }
  if (!cb_tex) { D3D11_BUFFER_DESC d{}; d.ByteWidth = 128; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; device->CreateBuffer(&d, nullptr, &cb_tex); }
  WriteCb64(cb_tex.Get(), tsw, g_last_tsw_ps, g_have_tsw_ps);
  {
    float (&last_misc)[16] = g_last_misc; bool& have = g_have_misc;
    if (!have || memcmp(last_misc, misc, sizeof misc)) {
      D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(context->Map(cb_misc.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, misc, sizeof misc); context->Unmap(cb_misc.Get(), 0); memcpy(last_misc, misc, sizeof misc); have = true; }
    }
  }
  DrawProf(4);  // PS textures
  // State objects.
  uint32_t bc0 = registers[kRB_BLENDCONTROL0];
  if (depth_only) cmask = 0;
  uint64_t bkey = ((uint64_t)bc0 << 8) | cmask | ((uint64_t)(mvt != nullptr) << 62) | ((uint64_t)mvw << 61);
  auto& bs = blend_cache[bkey];
  if (!bs) {
    D3D11_BLEND_DESC bd{};
    auto& r0 = bd.RenderTarget[0];
    bool on = !((bc0 & 31) == 1 && ((bc0 >> 8) & 31) == 0 && ((bc0 >> 16) & 31) == 1 && ((bc0 >> 24) & 31) == 0 && ((bc0 >> 5) & 7) == 0 && ((bc0 >> 21) & 7) == 0);
    r0.BlendEnable = on; r0.SrcBlend = MapBlend(bc0 & 31, false); r0.DestBlend = MapBlend((bc0 >> 8) & 31, false); r0.BlendOp = MapBlendOp((bc0 >> 5) & 7);
    r0.SrcBlendAlpha = MapBlend((bc0 >> 16) & 31, true); r0.DestBlendAlpha = MapBlend((bc0 >> 24) & 31, true); r0.BlendOpAlpha = MapBlendOp((bc0 >> 21) & 7);
    if (NXENV("NX_NOBLEND")) r0.BlendEnable = FALSE;
    r0.RenderTargetWriteMask = (UINT8)cmask;
    if (bkey >> 62 & 1) { bd.IndependentBlendEnable = TRUE; bd.RenderTarget[4].RenderTargetWriteMask = (bkey >> 61 & 1) ? 0x3 : 0; }  // motion vectors: no blend
    device->CreateBlendState(&bd, &bs);
  }
  uint32_t stencil_masks = (registers[0x210D] >> 8) & 0xFFFF;
  bool nodvs = NXENV("NX_NODEPTH_VS") && strtoull(NXENV("NX_NODEPTH_VS"), nullptr, 16) == (shaders[0] >> 32);
  uint64_t dkey = depthctl | (uint64_t(stencil_masks) << 32) | (nodvs ? (1ull << 63) : 0);
  auto& ds = depth_cache[dkey];
  if (!ds) {
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = ((depthctl >> 1) & 1) && !NXENV("NX_NODEPTH") && !nodvs; dd.DepthWriteMask = ((depthctl >> 2) & 1) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = MapCmp((depthctl >> 4) & 7);
    dd.StencilEnable = depthctl & 1;
    dd.StencilReadMask = (UINT8)stencil_masks;
    dd.StencilWriteMask = (UINT8)(stencil_masks >> 8);
    dd.FrontFace = {MapStencil((depthctl >> 11) & 7), MapStencil((depthctl >> 17) & 7), MapStencil((depthctl >> 14) & 7), MapCmp((depthctl >> 8) & 7)};
    bool bf = (depthctl >> 7) & 1;
    dd.BackFace = bf ? D3D11_DEPTH_STENCILOP_DESC{MapStencil((depthctl >> 23) & 7), MapStencil((depthctl >> 29) & 7), MapStencil((depthctl >> 26) & 7), MapCmp((depthctl >> 20) & 7)} : dd.FrontFace;
    device->CreateDepthStencilState(&dd, &ds);
  }
  uint32_t sc = registers[kPA_SU_SC_MODE_CNTL];
  bool rect = prim == 8;
  bool polygonal = prim == 4 || prim == 5 || prim == 6 || prim == 13 || prim == 14;
  if (polygonal && (sc & 1) && (sc & 2)) return;  // cull front and back
  uint32_t clipc = registers[0x2204];
  uint64_t rkey = (sc & 7) | (rect ? 8 : 0) | ((uint64_t)((clipc >> 16) & 1) << 4);
  auto& rs = raster_cache[rkey];
  if (!rs) {
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.DepthClipEnable = ((clipc >> 16) & 1) ? FALSE : TRUE; rd.ScissorEnable = TRUE;  // rect set per draw (scissor)
    bool cull_front = sc & 1, cull_back = (sc >> 1) & 1;
    rd.CullMode = rect ? D3D11_CULL_NONE : (cull_front && cull_back ? D3D11_CULL_NONE : (cull_front ? D3D11_CULL_FRONT : (cull_back ? D3D11_CULL_BACK : D3D11_CULL_NONE)));
    rd.FrontCounterClockwise = ((sc >> 2) & 1) ? FALSE : TRUE;
    if (NXENV("NX_NOCULL")) rd.CullMode = D3D11_CULL_NONE;
    device->CreateRasterizerState(&rd, &rs);
  }
  DrawProf(5);  // state objects
  // Index buffer cache (DMA indices): the converted 32-bit indices of an unchanged guest range (pages still write-
  // protected, page_tracker.cpp) are reused from a host buffer; the index offset goes in BaseVertexLocation (D3D tests
  // the strip cut on the raw index, as before the offset). NX_NOIDXCACHE=1 disables.
  D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  ID3D11Buffer* use_ib = nullptr; UINT use_count = 0, use_start = 0; INT use_base = 0;
  uint32_t vmin = ~0u, vmax = 0; bool vrange = false;  // final vertex index range (SV_VertexID) of the draw
  struct IdxCacheEntry { ComPtr<ID3D11Buffer> buf; UINT count = 0; D3D11_PRIMITIVE_TOPOLOGY topo{}; uint32_t used = 0, checked = ~0u, vmin = ~0u, vmax = 0; uint64_t hash = 0, sample = 0;
                         uint32_t pep = 0; uint16_t stable = 0; uint8_t pflt = 0; };  // page tracker epoch, stable frames, write faults
  static std::unordered_map<uint64_t, IdxCacheEntry> idx_cache;
  static const bool noidxcache = NXENV("NX_NOIDXCACHE") != nullptr;
  const bool idx_auto = src_select == 2;  // auto-index: the indices depend only on the key (no guest memory)
  const bool idx_cacheable = !noidxcache && (src_select == 0 || idx_auto) && prim != 18 && !trace && count > 0 && count <= (16u << 20);
  uint64_t ikey = 0, ihash = 0, isample = 0; uint32_t ibytes = idx32 ? count * 4 : count * 2;
  if (idx_cacheable) {
    uint32_t mode = registers[kPA_SU_SC_MODE_CNTL];
    ikey = ((uint64_t)(idx_auto ? 0 : index_address) << 32) ^ ((uint64_t)count << 3) ^ (idx32 && !idx_auto ? 1 : 0) ^ ((uint64_t)(idx_auto ? 0 : index_info >> 30) << 1) ^ ((uint64_t)prim << 56)
         ^ (((mode >> 21) & 1) ? ((uint64_t)(registers[0x2103] & 0xFFFFFF) << 20) * 31 : 0) ^ (rect ? (1ull << 62) : 0)
         ^ (uint64_t)(registers[0x2102] & 0xFFFFFF) * 0x9E3779B97F4A7C15ull;  // index offset baked into the indices
    if (idx_auto) ikey ^= 0xA5A5ull << 40; else { mex_site = 3; MexGuard(index_address, ibytes); }
    auto it = idx_cache.find(ikey);
    // Validity: a hash of the raw guest indices (full on the first use in a frame, sampled re-check after that). Page
    // tracker: an entry whose hash matched for 30 frames is protected and re-hashed; while no page of it is written after
    // that epoch it needs no check (a write fault backs it off: 60/120/240 frames before the next protect).
    bool valid = false;
    if (it != idx_cache.end() && it->second.buf && idx_auto) valid = true;
    else if (it != idx_cache.end() && it->second.buf) {
      IdxCacheEntry& ce = it->second; const uint8_t* ip = Phys(index_address);
      if (ce.pep && PagesCleanSince(index_address, ibytes, ce.pep)) { valid = true; ++vb_stats.pt_idx_hit; }
      else {
        if (ce.pep) { ce.pep = 0; ce.stable = 0; if (ce.pflt < 3) ++ce.pflt; }
        if (ce.checked == g_frame) valid = SampleBytes(ip, ibytes) == ce.sample;
        else {
          ihash = HashBytes(ip, ibytes); isample = SampleBytes(ip, ibytes); valid = ihash == ce.hash;
          if (valid) {
            ce.checked = g_frame; ce.sample = isample;
            if (PagesEnabled() && ++ce.stable >= (30u << ce.pflt) && PtBudget()) {
              ce.stable = 0; uint32_t ep = PagesProtect(index_address, ibytes);
              if (ep && HashBytes(ip, ibytes) == ce.hash) { ce.pep = ep; ++vb_stats.pt_idx_new; }
            }
          }
        }
      }
    }
    if (valid) {
      vmin = it->second.vmin; vmax = it->second.vmax; vrange = vmin <= vmax;
      it->second.used = g_frame; topo = it->second.topo; use_ib = it->second.buf.Get(); use_count = it->second.count; use_start = 0;
    }
  }
  if (!use_ib) {
  // Primitive + indices.
  static std::vector<uint32_t> idx; idx.clear();  // generated indices (32-bit), logical order (reused: no per-draw allocation)
  bool indexed = false;
  uint32_t n = count;
  static std::vector<uint32_t> raw; raw.clear();  // raw guest indices
  if (src_select == 0) {  // DMA
    uint32_t endian = index_info >> 30, dwords = index_info & 0xFFFFFF;
    uint32_t bytes = idx32 ? n * 4 : n * 2;
    if (!bytes || bytes > 64 * 1024 * 1024) return;
    raw.resize(n);
    // e.g. adaptive tessellation edge factors written by a memexport pass; not needed when they are ignored (uniform max level)
    static const bool factors_used = NXENV("NX_ADAPTIVE_TESS") != nullptr;
    if (!idx_cacheable && !(prim == 18 && (registers[0x2285] & 3) == 2 && !factors_used)) { mex_site = 3; MexGuard(index_address, bytes); }
    const uint8_t* p = Phys(index_address);
    for (uint32_t i = 0; i < n; ++i) {
      if (idx32) { uint32_t v; memcpy(&v, p + i * 4, 4); raw[i] = Swap32(v, endian); }
      else { uint32_t w; memcpy(&w, p + (i & ~1u) * 2, 4); w = Swap32(w, endian); raw[i] = (i & 1) ? (w >> 16) : (w & 0xFFFF); }
    }
    (void)dwords;
    indexed = true;
  } else if (src_select == 1 && imm) {  // immediate indices (big-endian packed)
    raw.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      if (idx32) raw[i] = i < imm_dwords ? __builtin_bswap32(imm[i]) : 0;
      else { uint32_t w = (i >> 1) < imm_dwords ? __builtin_bswap32(imm[i >> 1]) : 0; raw[i] = (i & 1) ? (w & 0xFFFF) : (w >> 16); }
    }
    indexed = true;
  } else {
    raw.resize(n); for (uint32_t i = 0; i < n; ++i) raw[i] = i;
  }
  if (prim == 18) { static int pl = 0; if (pl++ < 12) { float mx, mn; memcpy(&mx, &registers[0x2286], 4); memcpy(&mn, &registers[0x2287], 4); Log("nx: PATCH quad n=%u src=%u hos=%08X max=%g min=%g idx32=%d index_info=%08X raw: %g %g %g %g (hex %08X %08X)", n, (unsigned)src_select, registers[0x2285], mx, mn, (int)idx32, index_info, raw.size() > 0 ? *(float*)&raw[0] : 0.f, raw.size() > 1 ? *(float*)&raw[1] : 0.f, raw.size() > 2 ? *(float*)&raw[2] : 0.f, raw.size() > 3 ? *(float*)&raw[3] : 0.f, raw.size() > 0 ? raw[0] : 0u, raw.size() > 1 ? raw[1] : 0u); } }
  // Primitive reset (PA_SU_SC_MODE_CNTL.multi_prim_ib_ena, index == VGT_MULTI_PRIM_IB_RESET_INDX), strip/fan/loop types
  // only, as Xenia's PrimitiveProcessor. Strips use the D3D11 strip cut (0xFFFFFFFF); fans/loops/quad strips are split.
  bool prim_reset = false; uint32_t reset_index = 0;
  if (indexed && !NXENV("NX_NOPRIMRESET") && ((registers[kPA_SU_SC_MODE_CNTL] >> 21) & 1) && (prim == 3 || prim == 5 || prim == 6 || prim == 12 || prim == 14 || prim == 15)) {
    reset_index = registers[0x2103] & 0xFFFFFF; prim_reset = idx32 || reset_index <= 0xFFFF;
  }
  auto segments = [&](auto&& fn) {  // calls fn(begin, end) for each run of raw[] between reset indices
    uint32_t b = 0;
    for (uint32_t i = 0; i <= n; ++i) if (i == n || (prim_reset && raw[i] == reset_index)) { if (i > b) fn(b, i); b = i + 1; }
  };
  switch (prim) {
    case 1: topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; idx = raw; break;
    case 2: topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; idx = raw; break;
    case 3: topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; idx = raw; if (prim_reset) for (auto& v : idx) if (v == reset_index) v = 0xFFFFFFFFu; break;
    case 4: case 8: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; idx = raw; if (rect) idx.resize(n / 3 * 3); break;
    case 6: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; idx = raw; if (prim_reset) for (auto& v : idx) if (v == reset_index) v = 0xFFFFFFFFu; break;
    case 5:  // fan -> list
      segments([&](uint32_t b, uint32_t e) { for (uint32_t i = b + 1; i + 1 < e; ++i) { idx.push_back(raw[b]); idx.push_back(raw[i]); idx.push_back(raw[i + 1]); } });
      break;
    case 13:  // quad list -> two triangles each
      for (uint32_t i = 0; i + 3 < n; i += 4) { idx.insert(idx.end(), {raw[i], raw[i + 1], raw[i + 2], raw[i], raw[i + 2], raw[i + 3]}); }
      break;
    case 14:  // quad strip
      segments([&](uint32_t b, uint32_t e) { for (uint32_t i = b; i + 3 < e; i += 2) { idx.insert(idx.end(), {raw[i], raw[i + 1], raw[i + 2], raw[i + 2], raw[i + 1], raw[i + 3]}); } });
      break;
    case 12:  // line loop -> strips, closed, cut between loops
      topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
      segments([&](uint32_t b, uint32_t e) { if (!idx.empty()) idx.push_back(0xFFFFFFFFu); idx.insert(idx.end(), raw.begin() + b, raw.begin() + e); idx.push_back(raw[b]); });
      break;
    case 18: {  // Quad patches: adaptive factors or non-adaptive patch indices.
      float fmin, fmax; memcpy(&fmin, &registers[0x2287], 4); memcpy(&fmax, &registers[0x2286], 4);
      bool adaptive = (registers[0x2285] & 3) == 2;
      uint32_t patches = adaptive ? n / 4 : n;
      // Adaptive patches are drawn at the maximum level by default: the passes layered on them (continuous, max+1) must
      // produce identical depth for GEQUAL, and a uniform grid cannot reproduce per-edge fractional factors anyway.
      // NX_ADAPTIVE_TESS=1 uses the (memexported) factors instead.
      static const bool use_factors = NXENV("NX_ADAPTIVE_TESS") != nullptr;
      // The generated grid indices depend only on the patch indices (or, adaptive with uniform level, the patch count),
      // the index offset and the levels: cached as immutable buffers (were rebuilt + uploaded per draw, ~8% of the CP).
      struct PatchIb { ComPtr<ID3D11Buffer> buf; UINT count = 0; uint32_t used = 0; };
      static std::unordered_map<uint64_t, PatchIb> patch_cache;
      const uint32_t kp[6] = {n, registers[0x2102] & 0xFFFFFF, registers[0x2286], registers[0x2287], registers[0x2285] & 3, use_factors ? 1u : 0u};
      uint64_t pkey = HashBytes((const uint8_t*)kp, sizeof kp);
      if (!adaptive || use_factors) pkey ^= HashBytes((const uint8_t*)raw.data(), raw.size() * 4) * 0x165667B19E3779F9ull;
      auto pit = patch_cache.find(pkey);
      if (pit != patch_cache.end() && pit->second.buf) { use_ib = pit->second.buf.Get(); use_count = pit->second.count; use_start = 0; use_base = 0; pit->second.used = g_frame; }
      else {
        for (uint32_t pi = 0; pi < patches; ++pi) {
          float mf = fmax + 1.0f;
          if (adaptive && use_factors) for (int e = 0; e < 4; ++e) { float f; memcpy(&f, &raw[pi * 4 + e], 4); f = std::clamp(f + 1.0f, fmin + 1.0f, fmax + 1.0f); mf = std::min(mf, f); }
          uint32_t L = (uint32_t)std::clamp(ceilf(mf), 1.f, 16.f);
          uint32_t p = ((adaptive ? pi : raw[pi]) + registers[0x2102]) & 0xFFFFFF, W = L + 1;
          auto V = [&](uint32_t gx, uint32_t gy) { return (p << 14) | (L << 9) | (gy * W + gx); };
          size_t o = idx.size(); idx.resize(o + (size_t)L * L * 6); uint32_t* q = idx.data() + o;
          for (uint32_t y = 0; y < L; ++y) for (uint32_t x = 0; x < L; ++x) { *q++ = V(x, y); *q++ = V(x + 1, y); *q++ = V(x, y + 1); *q++ = V(x + 1, y); *q++ = V(x + 1, y + 1); *q++ = V(x, y + 1); }
        }
        if (!idx.empty() && idx.size() <= (64u << 20) / 4) {
          D3D11_BUFFER_DESC d{}; d.ByteWidth = (UINT)idx.size() * 4; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_INDEX_BUFFER;
          D3D11_SUBRESOURCE_DATA sd{idx.data(), 0, 0}; PatchIb& pe = patch_cache[pkey];
          if (SUCCEEDED(device->CreateBuffer(&d, &sd, &pe.buf))) { pe.count = (UINT)idx.size(); pe.used = g_frame; use_ib = pe.buf.Get(); use_count = pe.count; use_start = 0; use_base = 0; }
          else patch_cache.erase(pkey);
        }
        static uint32_t last_sweep = 0;
        if (g_frame - last_sweep > 300) { last_sweep = g_frame; for (auto it = patch_cache.begin(); it != patch_cache.end();) { if (g_frame - it->second.used > 600) it = patch_cache.erase(it); else ++it; } }
      }
      misc[7] = 1;
      { D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(context->Map(cb_misc.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, misc, sizeof misc); context->Unmap(cb_misc.Get(), 0); } g_have_misc = false; }
      break;
    }
    default: return;
  }
  if (idx.empty() && !use_ib) return;
  bool idx_store = false;
  if (idx_cacheable) { IdxCacheEntry& ce = idx_cache[ikey]; ce.used = g_frame; idx_store = ce.buf || ce.count == ~0u - 1; if (!idx_store) ce.count = ~0u - 1; }  // build on the 2nd sighting; rebuild when dirty
  if (idx_store && !idx.empty()) {  // store the final indices (offset added as below: SV_VertexID excludes BaseVertexLocation)
    for (uint32_t& i : idx) {
      if ((topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP || topo == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP) && i == 0xFFFFFFFFu) continue;
      i = (i + registers[0x2102]) & 0xFFFFFF; vmin = std::min(vmin, i); vmax = std::max(vmax, i);
    }
    vrange = vmin <= vmax;
    D3D11_BUFFER_DESC d{}; d.ByteWidth = (UINT)idx.size() * 4; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA sd{idx.data(), 0, 0}; IdxCacheEntry& ce = idx_cache[ikey]; ce.buf.Reset();
    if (SUCCEEDED(device->CreateBuffer(&d, &sd, &ce.buf))) {
      ce.count = (UINT)idx.size(); ce.topo = topo; ce.used = g_frame; ce.vmin = vmin; ce.vmax = vmax; ce.pep = 0; ce.stable = 0;
      if (!idx_auto) { const uint8_t* ip = Phys(index_address); ce.hash = ihash ? ihash : HashBytes(ip, ibytes); ce.sample = isample ? isample : SampleBytes(ip, ibytes); ce.checked = g_frame; }
      use_ib = ce.buf.Get(); use_count = ce.count; use_start = 0;
    }
    static uint32_t last_sweep = 0;
    if (g_frame - last_sweep > 300) { last_sweep = g_frame; for (auto it = idx_cache.begin(); it != idx_cache.end();) { if (g_frame - it->second.used > 600) it = idx_cache.erase(it); else ++it; } }
  }
  if (!use_ib) {
  if (prim != 18) {
    for (uint32_t& i : idx) {
      // Strip cut, already 0xFFFFFFFF when primitive reset is on (a 16-bit 0xFFFF with reset off is a vertex, as Xenia).
      if ((topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP || topo == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP) && i == 0xFFFFFFFFu) continue;
      i = (i + registers[0x2102]) & 0xFFFFFF; vmin = std::min(vmin, i); vmax = std::max(vmax, i);
    }
    vrange = vmin <= vmax;
  }
  if (rect && !EnsureRectGS()) return;
  if (trace && prim != 1) Log("nx: TRACE   idx n=%zu: %u %u %u %u %u %u %u %u", idx.size(), idx[0], idx.size() > 1 ? idx[1] : 0, idx.size() > 2 ? idx[2] : 0, idx.size() > 3 ? idx[3] : 0, idx.size() > 4 ? idx[4] : 0, idx.size() > 5 ? idx[5] : 0, idx.size() > 6 ? idx[6] : 0, idx.size() > 7 ? idx[7] : 0);
  uint32_t bytes = (uint32_t)idx.size() * 4;
  // Ring buffer: append with NO_OVERWRITE, DISCARD only when full (a DISCARD per draw made the driver rename every time).
  static uint32_t ib_off = 0;
  if (!index_buffer || index_buffer_size < bytes) {
    D3D11_BUFFER_DESC d{}; d.ByteWidth = std::max(bytes * 2, 8u << 20); d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_INDEX_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    index_buffer.Reset(); device->CreateBuffer(&d, nullptr, &index_buffer); index_buffer_size = d.ByteWidth; ib_off = index_buffer_size;
  }
  D3D11_MAP map_type = D3D11_MAP_WRITE_NO_OVERWRITE;
  if (ib_off + bytes > index_buffer_size) { ib_off = 0; map_type = D3D11_MAP_WRITE_DISCARD; }
  uint32_t ib_start = ib_off / 4;
  { D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(index_buffer.Get(), 0, map_type, 0, &m))) return; memcpy((uint8_t*)m.pData + ib_off, idx.data(), bytes); context->Unmap(index_buffer.Get(), 0); }
  ib_off += (bytes + 15) & ~15u;
  use_ib = index_buffer.Get(); use_count = (UINT)idx.size(); use_start = ib_start; use_base = 0;
  }
  }
  if (rect && !EnsureRectGS()) return;
  DrawProf(6);  // indices
  // Vertex fetch buffers, limited to the dwords the used vertex index range reads (NX_NOVFRANGE=1: whole ranges).
  static const bool novfrange = NXENV("NX_NOVFRANGE") != nullptr;
  if (novfrange || prim == 18) vrange = false;
  uint32_t vfc[64] = {}; const bool shm = ShmOn();
  for (size_t i = 0; i < vse->t.vfetch_slots.size() && i < 32; ++i) {
    uint32_t c = vse->t.vfetch_slots[i], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1];
    uint32_t addr = (d0 >> 2) << 2, size = (d1 >> 2) & 0xFFFFFF;
    if (trace && prim != 1) {
      const uint32_t* g = (const uint32_t*)Phys(addr);
      Log("nx: TRACE   vfetch slot=%zu const=%u addr=%08X size=%u endian=%u data: %08X %08X %08X %08X %08X %08X %08X %08X", i, c, addr, size, d1 & 3,
          Swap32(g[0], d1 & 3), Swap32(g[1], d1 & 3), Swap32(g[2], d1 & 3), Swap32(g[3], d1 & 3), Swap32(g[4], d1 & 3), Swap32(g[5], d1 & 3), Swap32(g[6], d1 & 3), Swap32(g[7], d1 & 3));
    }
    if (trace && prim != 1) { const uint32_t* g = (const uint32_t*)Phys(addr); char b[400]; int o = 0; for (int k = 8; k < 18 && (uint32_t)k < size; ++k) o += snprintf(b + o, sizeof b - o, " %08X", Swap32(g[k], d1 & 3)); Log("nx: TRACE   vfetch dwords 8-17:%s", b); }
    uint32_t lo = 0, hi = ~0u;
    if (vrange && i < vse->t.vfetch_use.size() && vse->t.vfetch_use[i].direct && !vse->t.vfetch_use[i].stride.empty()) {
      const auto& u = vse->t.vfetch_use[i]; int64_t l = INT64_MAX, h = INT64_MIN;
      for (size_t k = 0; k < u.stride.size(); ++k) {
        l = std::min(l, (int64_t)vmin * u.stride[k] + u.lo[k]); h = std::max(h, (int64_t)vmax * u.stride[k] + u.hi[k]);
      }
      lo = (uint32_t)std::clamp<int64_t>(l, 0, 0xFFFFFFFF); hi = (uint32_t)std::clamp<int64_t>(h, 0, 0xFFFFFFFF);
    }
    vsrv[i] = MakeRawSRV(addr, size, d1 & 3, lo, hi);
    if (shm) { vfc[i] = addr & 0x1FFFFFFF; vfc[32 + i] = d1 & 3; }
  }
  { uint64_t tv = Qpc(); ShmFinishDraw(); vb_stats.all_t += Qpc() - tv; }
  DrawProf(8);  // vertex fetch
  // Bind & draw.
  ID3D11RenderTargetView* mvrtv = mvt ? mvt->rtv.Get() : nullptr;
  if (!bsh.rt_valid || bsh.rtv != rtv || bsh.dsv != dp.dsv.Get() || bsh.mv != mvrtv) {
    ID3D11RenderTargetView* rts[5] = {rtv, nullptr, nullptr, nullptr, mvrtv};
    context->OMSetRenderTargets(mvrtv ? 5 : 1, rts, dp.dsv.Get());
    bsh.valid = false; bsh.rt_valid = true; bsh.rtv = rtv; bsh.dsv = dp.dsv.Get(); bsh.mv = mvrtv;  // render target change unbinds SRVs of it
  }
  float blend_factor[4];
  memcpy(blend_factor, &registers[kRB_BLEND_RGBA], sizeof blend_factor);
  {  // D3D11 has no CONSTANT_ALPHA factor: if colour uses only constant alpha (14/15), replicate A (as Xenia does).
    uint32_t op = (bc0 >> 5) & 7, s = bc0 & 31, d = (bc0 >> 8) & 31;
    auto ca = [](uint32_t f) { return f == 14 || f == 15; }; auto cc = [](uint32_t f) { return f == 12 || f == 13; };
    if (op != 2 && op != 3 && (ca(s) || ca(d)) && !cc(s) && !cc(d)) blend_factor[0] = blend_factor[1] = blend_factor[2] = blend_factor[3];
  }
  static const bool nopsh = getenv("NX_NOBINDSHADOW") != nullptr;
  if (nopsh) psh.valid = false;
  const bool pv = psh.valid;
  if (!pv || psh.bs != bs.Get() || memcmp(psh.bf, blend_factor, sizeof blend_factor)) { context->OMSetBlendState(bs.Get(), blend_factor, 0xFFFFFFFF); psh.bs = bs.Get(); memcpy(psh.bf, blend_factor, sizeof blend_factor); }
  { UINT sref = registers[0x210D] & 0xFF; if (!pv || psh.ds != ds.Get() || psh.sref != sref) { context->OMSetDepthStencilState(ds.Get(), sref); psh.ds = ds.Get(); psh.sref = sref; } }
  if (!pv || psh.rs != rs.Get()) { context->RSSetState(rs.Get()); psh.rs = rs.Get(); }
  if (trace && prim != 1) Log("nx: TRACE   setting vp=%.1f,%.1f %.1fx%.1f", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
  if (!pv || memcmp(&psh.vp, &vp, sizeof vp)) { context->RSSetViewports(1, &vp); psh.vp = vp; }
  { static D3D11_RECT last_sc{-1, -1, -1, -1}; if (!pv || memcmp(&last_sc, &scissor, sizeof scissor)) { context->RSSetScissorRects(1, &scissor); last_sc = scissor; } }
  if (trace && prim != 1) { UINT n1 = 1; D3D11_VIEWPORT g1{}; context->RSGetViewports(&n1, &g1); Log("nx: TRACE   vp right after set: %.1fx%.1f (n=%u) from %.1fx%.1f", g1.Width, g1.Height, n1, vp.Width, vp.Height); }
  if (!pv) context->IASetInputLayout(nullptr);
  if (!pv || psh.topo != topo) { context->IASetPrimitiveTopology(topo); psh.topo = topo; }
  if (!pv || psh.ib != use_ib) { context->IASetIndexBuffer(use_ib, DXGI_FORMAT_R32_UINT, 0); psh.ib = use_ib; }
  if (!pv || psh.vs != vse->vs.Get()) { context->VSSetShader(vse->vs.Get(), nullptr, 0); psh.vs = vse->vs.Get(); }
  { ID3D11GeometryShader* gs = rect ? rect_gs.Get() : nullptr; if (!pv || psh.gs != gs) { context->GSSetShader(gs, nullptr, 0); psh.gs = gs; } }
  static ComPtr<ID3D11PixelShader> solid_ps;
  if (NXENV("NX_FORCEPS") && !solid_ps) { ComPtr<ID3DBlob> b; if (Compile("float4 main() : SV_Target0 { return float4(1,0,1,1); }", "ps_5_0", "solid", b)) device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &solid_ps); }
  bool force = false;
  if (const char* fp = NXENV("NX_FORCEPS")) { char h[32]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(shaders[0] >> 32)); force = strstr(fp, h) != nullptr; }
  bool force_tex = false;
  static ComPtr<ID3D11PixelShader> tex_ps;
  if (NXENV("NX_TEXPS") && !tex_ps) { ComPtr<ID3DBlob> b; if (Compile("Texture2D t0 : register(t0); SamplerState s0 : register(s0); float4 main(float4 p : SV_Position) : SV_Target0 { return float4(t0.Sample(s0, p.xy / float2(1280, 720)).rgb, 1); }", "ps_5_0", "texps", b)) device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &tex_ps); }
  if (NXENV("NX_TEXPS") && tex_ps && !depth_only && pse && !pse->t.tex_slots.empty() && strstr(NXENV("NX_TEXPS"), "") ) { char h[32]; snprintf(h, sizeof h, "%08llX", (unsigned long long)(shaders[1] >> 32)); if (strstr(NXENV("NX_TEXPS"), h)) force_tex = true; }
  { ID3D11PixelShader* ps = depth_only ? nullptr : (force_tex ? tex_ps.Get() : force && solid_ps ? solid_ps.Get() : pse->ps.Get());
    if (!pv || psh.ps != ps) { context->PSSetShader(ps, nullptr, 0); psh.ps = ps; } }
  static ComPtr<ID3D11Buffer> cb_vs_prev, cb_mv; static float last_mvc[4] = {-1, 0, 0, 0};
  if (!cb_mv) { D3D11_BUFFER_DESC d{}; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    d.ByteWidth = 4096; device->CreateBuffer(&d, nullptr, &cb_vs_prev); d.ByteWidth = 16; device->CreateBuffer(&d, nullptr, &cb_mv); }
  if (memcmp(last_mvc, mvc, sizeof mvc)) { D3D11_MAPPED_SUBRESOURCE m; if (SUCCEEDED(context->Map(cb_mv.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, mvc, 16); context->Unmap(cb_mv.Get(), 0); memcpy(last_mvc, mvc, sizeof mvc); } }
  if (mvw) {  // previous frame's VS constants of the same draw (key: VS, first vertex stream, index buffer, count, occurrence)
    static std::unordered_map<uint64_t, uint32_t> slot[2], occ; static std::vector<std::vector<uint32_t>> pool[2]; static uint32_t used[2] = {}; static uint64_t fr = ~0ull; static int cur = 0;
    if (fr != g_frame) { fr = g_frame; cur ^= 1; slot[cur].clear(); used[cur] = 0; occ.clear(); }
    uint32_t vf0 = vse->t.vfetch_slots.empty() ? 0 : registers[0x4800 + vse->t.vfetch_slots[0] * 2];
    uint64_t k0 = shaders[0] ^ ((uint64_t)vf0 * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)index_address << 20) ^ ((uint64_t)count << 1);
    uint64_t key = k0 + (uint64_t)(occ[k0]++) * 0xC2B2AE3D27D4EB4Full;
    uint32_t n = std::min(vse->t.fc_count, 256u), base = Reg(kSQ_VS_CONST) & 0x1FF;
    if (base + n > 512) n = 512 - base;
    const uint32_t* cur_c = &registers[0x4000 + base * 4];
    uint32_t idx = used[cur]++; if (pool[cur].size() <= idx) pool[cur].emplace_back();
    pool[cur][idx].assign(cur_c, cur_c + n * 4); slot[cur][key] = idx;
    auto it = slot[cur ^ 1].find(key);
    const uint32_t* pc = (it != slot[cur ^ 1].end() && pool[cur ^ 1][it->second].size() == n * 4) ? pool[cur ^ 1][it->second].data() : cur_c;
    D3D11_MAPPED_SUBRESOURCE m; if (n && SUCCEEDED(context->Map(cb_vs_prev.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, pc, n * 16); context->Unmap(cb_vs_prev.Get(), 0); }
  }
  ID3D11Buffer* vcb[6] = {cb_vs.Get(), cb_misc.Get(), cb_tex_vs.Get(), VfConsts(vfc), cb_vs_prev.Get(), cb_mv.Get()};
  if (!pv || memcmp(psh.vcb, vcb, sizeof vcb)) { context->VSSetConstantBuffers(0, 6, vcb); memcpy(psh.vcb, vcb, sizeof vcb); }
  ID3D11Buffer* pcb[3] = {cb_ps.Get(), cb_misc.Get(), cb_tex.Get()};
  if (!pv || memcmp(psh.pcb, pcb, sizeof pcb)) { context->PSSetConstantBuffers(0, 3, pcb); memcpy(psh.pcb, pcb, sizeof pcb); }
  psh.valid = true;
  ShadowSet(bsh.vss, vs_smp, [&](UINT f, UINT n, ID3D11SamplerState* const* a) { context->VSSetSamplers(f, n, a); });
  ShadowSet(bsh.vs, vsrv, [&](UINT f, UINT n, ID3D11ShaderResourceView* const* a) { context->VSSetShaderResources(f, n, a); });
  ShadowSet(bsh.ps, psrv, [&](UINT f, UINT n, ID3D11ShaderResourceView* const* a) { context->PSSetShaderResources(f, n, a); });
  ShadowSet(bsh.pss, ps_smp, [&](UINT f, UINT n, ID3D11SamplerState* const* a) { context->PSSetSamplers(f, n, a); });
  bsh.valid = true;
  if(trace && (shaders[1]>>32)==0x10511F91ull) for(size_t i=0;i<pse->t.tex_slots.size() && i<16;i++){char nm[32];snprintf(nm,sizeof nm,"composite-tex%zu",i);LogViewSamples(psrv[i],nm);}
  if (trace && prim != 1) { ID3D11RenderTargetView* r0 = nullptr; ID3D11DepthStencilView* d0 = nullptr; context->OMGetRenderTargets(1, &r0, &d0); D3D11_TEXTURE2D_DESC a{}, b{}; if (r0) { ID3D11Resource* rr = nullptr; r0->GetResource(&rr); ID3D11Texture2D* t2 = nullptr; rr->QueryInterface(IID_PPV_ARGS(&t2)); t2->GetDesc(&a); t2->Release(); rr->Release(); r0->Release(); } if (d0) { ID3D11Resource* rr = nullptr; d0->GetResource(&rr); ID3D11Texture2D* t2 = nullptr; rr->QueryInterface(IID_PPV_ARGS(&t2)); t2->GetDesc(&b); t2->Release(); rr->Release(); d0->Release(); } Log("nx: TRACE   om rtv %ux%u dsv %ux%u (host rt %ux%u)", a.Width, a.Height, b.Width, b.Height, rt.w, rt.h); }
  if (NXENV("NX_D3DDEBUG")) { ID3D11InfoQueue* iq = nullptr; if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq)))) { static unsigned nmsg = 0; UINT64 n = iq->GetNumStoredMessages(); for (UINT64 i = 0; i < n && nmsg < 60; ++i) { SIZE_T len = 0; iq->GetMessage(i, nullptr, &len); std::vector<uint8_t> buf(len); auto* m = (D3D11_MESSAGE*)buf.data(); if (SUCCEEDED(iq->GetMessage(i, m, &len))) { Log("nx: D3D11 msg[%d]: %.300s", (int)m->Severity, m->pDescription); ++nmsg; } } iq->ClearStoredMessages(); iq->Release(); } }
  if (trace && prim != 1) { UINT nvp = 1; D3D11_VIEWPORT g{}; context->RSGetViewports(&nvp, &g); UINT nsr = 1; D3D11_RECT sr{}; context->RSGetScissorRects(&nsr, &sr); ID3D11RasterizerState* cur = nullptr; context->RSGetState(&cur); D3D11_RASTERIZER_DESC rdd{}; if (cur) { cur->GetDesc(&rdd); cur->Release(); } Log("nx: TRACE   bound vp=%.1f,%.1f %.1fx%.1f scissor n=%u %d,%d,%d,%d scissorEn=%d cull=%d", g.TopLeftX, g.TopLeftY, g.Width, g.Height, nsr, (int)sr.left, (int)sr.top, (int)sr.right, (int)sr.bottom, (int)rdd.ScissorEnable, (int)rdd.CullMode); }
  { gpuprof::Scope gps(((shaders[0] >> 32) << 32) | (shaders[1] >> 32)); context->DrawIndexed(use_count, use_start, use_base); }
  ev_drawn = true;
  if (cmask && !depth_only) edram_content_cfmt[base] = (color >> 16) & 0xF;
  static const bool nodcc = NXENV("NX_NODEPTHCLEARCOLOR") != nullptr;
  if (!nodcc && rect && depth_only && (uint32_t)(shaders[0] >> 32) == 0x388157F6u && !(vte & 1)) MirrorDepthClearToColor(vse->t.vfetch_slots.empty() ? 0 : vse->t.vfetch_slots[0], sx, sy, misc[5], misc[6], (vte & 0x10) != 0);
  { static const bool lmt = NXENV("NX_LMTRACE") != nullptr; if (lmt && (uint32_t)(shaders[1] >> 32) == 0xF195DF3Au) LmTraceDraw(registers.data(), (uint32_t)g_frame); }
  if ((uint64_t)g_frame == evlog_frame) {
    unsigned n = evlog_n++;
    char tb[400]; int to = 0;
    for (size_t i = 0; !depth_only && i < pse->t.tex_slots.size() && i < 8; ++i) { xe::xe_gpu_texture_fetch_t tf; memcpy(&tf, &registers[0x4800 + pse->t.tex_slots[i] * 6], 24);
      to += snprintf(tb + to, sizeof tb - to, " t%zu=%08X/%u%s", i, (uint32_t)tf.base_address << 12, (uint32_t)tf.format, resolved.count(((uint32_t)tf.base_address << 12) & 0x1FFFFFFF) ? "R" : ""); }
    Log("nx: EV %04u DRAW prim=%u n=%u vs=%08X ps=%08X colinfo=%08X surf=%08X cmask=%X blend=%08X depth=%08X mode=%u cc=%08X vp=%.0f,%.0f %.0fx%.0f%s", n, prim, count, (uint32_t)(shaders[0] >> 32), (uint32_t)(shaders[1] >> 32),
        color, registers[kRB_SURFACE_INFO], cmask, bc0, depthctl, registers[kRB_MODECONTROL] & 7, registers[0x2202], vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, tb);
    if (!ev_dir.empty()) { EvRecordDraw(n, initiator, index_address, index_info, imm, imm_dwords, vse, pse); EvVerifyDrawTextures(n); }  // depth-only draws too (f9_replay)
    if (prim == 8) {  // clear rects: full register state + vertex data, for offline replay (tools/ng_replay.cpp)
      char nm[64]; snprintf(nm, sizeof nm, "ev_%04u_rect_regs.bin", n);
      std::ofstream f(CaptureDirectory() / nm, std::ios::binary); uint32_t hd[4] = {initiator, index_address, index_info, (uint32_t)registers.size()};
      f.write((const char*)hd, 16); f.write((const char*)registers.data(), registers.size() * 4);
      uint32_t c = vse->t.vfetch_slots.empty() ? 0 : vse->t.vfetch_slots[0], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1];
      uint32_t va = (d0 >> 2) << 2, vn = std::min<uint32_t>((d1 >> 2) & 0xFFFFFF, 64); f.write((const char*)&va, 4); f.write((const char*)&vn, 4); f.write((const char*)Phys(va), vn * 4);
      const uint32_t* g = (const uint32_t*)Phys(va); char b[400]; int o = 0;
      for (uint32_t k = 0; k < vn && k < 21; ++k) { uint32_t u = Swap32(g[k], d1 & 3); float fv; memcpy(&fv, &u, 4); o += snprintf(b + o, sizeof b - o, " %g", fv); }
      Log("nx: EV %04u   RECT vte=%08X scTL=%08X scBR=%08X winoff=%08X sc=%08X misc=%g %g %g %g vtx:%s", n, registers[kPA_CL_VTE_CNTL], registers[kPA_SC_WINDOW_SCISSOR_TL], scr_br, registers[0x2080], registers[kPA_SU_SC_MODE_CNTL], misc[0], misc[1], misc[2], misc[3], b);
    }
    // Capture the sea draws at full resolution immediately after each draw.
    // The older event dump below intentionally cropped to low-resolution passes,
    // which omitted the 1280-wide base-0 scene target needed to locate the black
    // ocean patches. These reads are limited to the known event window.
    if (!ev_dir.empty()) {  // F9 capture: thumbnail of the target after every colour draw
      if (cmask && !depth_only && rt.tex) { char nm[80]; snprintf(nm, sizeof nm, "ev_%04u_vs%08X_ps%08X.bmp", n, (uint32_t)(shaders[0] >> 32), (uint32_t)(shaders[1] >> 32)); DumpThumb(rt.tex.Get(), Sz(rw, CurScale()), Sz(rh, CurScale()), nm); }
      if (depthctl & 6) EvDepthGrid(n, registers[kRB_DEPTH_INFO] & 0xFFF, dp.tex.Get());
    } else if (n >= 320 && n <= 340 && base == 0 && cmask && rt.tex) {
      char nm[64]; snprintf(nm, sizeof nm, "ev_%04u_base0_after_draw_ps%08X.raw", n, (uint32_t)(shaders[1] >> 32));
      DumpRawTex(rt.tex.Get(), nm);
    }
    if (ev_dir.empty() && prim != 1 && cmask && pitch && pitch <= 640) {
      char nm[64]; snprintf(nm, sizeof nm, "ev_%04u_draw_ps%08X.raw", n, (uint32_t)(shaders[1] >> 32)); DumpRawTex(rt.tex.Get(), nm, pitch, pitch <= 320 ? 184 : 368);
      for (size_t i = 0; i < pse->t.tex_slots.size() && i < 8; ++i) if (psrv[i]) { ComPtr<ID3D11Resource> r; psrv[i]->GetResource(&r); D3D11_TEXTURE2D_DESC td{}; ComPtr<ID3D11Texture2D> t2; if (SUCCEEDED(r.As(&t2))) t2->GetDesc(&td);
        if (td.Width <= 640) { snprintf(nm, sizeof nm, "ev_%04u_in%zu.raw", n, i); DumpRawTex(r.Get(), nm); } }
    }
  }
  // One-shot capture of the final composite (PS 10511F91): its 7 inputs and its output, raw, ~600 composites after the
  // scene starts. Header: width, height, DXGI format, row bytes. Compared offline with ReX (tools/comp_test.cpp).
  static unsigned ncomp = 0;
  static bool bloom_dumped = false;
  uint32_t ps32 = (uint32_t)(shaders[1] >> 32);
  bool comp_now = ps32 == 0x10511F91u && ++ncomp == 600;
  if (comp_now && NXENV("NX_COMPDUMP")) { evlog_frame = g_frame + 1; evlog_n = 0; }
  bool bloom_now = ps32 == 0x4348684Fu && ncomp >= 599 && !bloom_dumped;
  if ((comp_now || bloom_now) && NXENV("NX_COMPDUMP")) {  // debug only: writes GBs (all resolves)
    const char* tag = comp_now ? "comp" : "bloom"; if (bloom_now) bloom_dumped = true;
    {
      auto dump = [&](ID3D11Resource* res, const char* name) {
        ComPtr<ID3D11Texture2D> t; if (!res || FAILED(res->QueryInterface(IID_PPV_ARGS(&t)))) return;
        D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; d.MipLevels = 1; d.ArraySize = 1;
        ComPtr<ID3D11Texture2D> st; if (FAILED(device->CreateTexture2D(&d, nullptr, &st))) return;
        context->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t.Get(), 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
        uint32_t rows = (d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC5_SNORM) ? (d.Height + 3) / 4 : d.Height;
        uint32_t hdr[4] = {d.Width, d.Height, (uint32_t)d.Format, m.RowPitch};
        std::ofstream f(CaptureDirectory() / name, std::ios::binary); f.write((const char*)hdr, 16);
        for (uint32_t y = 0; y < rows; ++y) f.write((const char*)m.pData + (size_t)y * m.RowPitch, m.RowPitch);
        context->Unmap(st.Get(), 0);
        Log("nx: COMPDUMP %s %ux%u fmt=%u", name, d.Width, d.Height, (uint32_t)d.Format);
      };
      for (size_t i = 0; i < pse->t.tex_slots.size() && i < 8; ++i) {
        if (!psrv[i]) continue; ComPtr<ID3D11Resource> r; psrv[i]->GetResource(&r);
        char nm[64]; snprintf(nm, sizeof nm, "%s_in%zu_slot%u_swz%05X.raw", tag, i, pse->t.tex_slots[i], tsw[i]); dump(r.Get(), nm);
      }
      { char nm[64]; snprintf(nm, sizeof nm, "%s_out.raw", tag); dump(rt.tex.Get(), nm); }
      { char nm[64]; snprintf(nm, sizeof nm, "%s_regs.bin", tag); std::ofstream f(CaptureDirectory() / nm, std::ios::binary); f.write((const char*)registers.data(), registers.size() * 4); }
      if (comp_now) for (auto& [addr, ht] : resolved) if (ht.tex && ht.w <= 1280 && ht.h <= 720) { char nm[64]; snprintf(nm, sizeof nm, "resolved_%08X.raw", addr); dump(ht.tex.Get(), nm); }
      Log("nx: COMPDUMP %s done at frame %u", tag, g_frame);
    }
  }
  if (trace && ((shaders[1] >> 32) == 0x10511F91ull || (shaders[1] >> 32) == 0x1039FA0Eull))
    LogTextureSamples(rt.tex.Get(), ((shaders[1] >> 32) == 0x10511F91ull) ? "composite-after-draw" : "copy-shader-after-draw");
  if (trace && rect && rt.tex) {  // clear diagnostics: read back the target right after the rect draw
    D3D11_TEXTURE2D_DESC d{}; rt.tex->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st; D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &st))) { context->CopyResource(st.Get(), rt.tex.Get());
      if (SUCCEEDED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        auto px = [&](int x, int y) { const uint16_t* p = (const uint16_t*)((const uint8_t*)m.pData + y * m.RowPitch + x * 8); return (uint64_t)p[0] | ((uint64_t)p[1] << 16) | ((uint64_t)p[2] << 32) | ((uint64_t)p[3] << 48); };
        Log("nx: TRACE   CLEAR-AFTER px(100,100)=%016llX px(1000,600)=%016llX px(600,355)=%016llX progcntl=%08X ctxmisc=%08X colorctl=%08X misc8-11=%g %g %g %g blendkey=%llX",
            (unsigned long long)px(100, 100), (unsigned long long)px(1000, 600), (unsigned long long)px(600, 355), registers[0x2180], registers[0x2181], registers[0x2202], misc[8], misc[9], misc[10], misc[11], (unsigned long long)bkey);
        context->Unmap(st.Get(), 0); } }
  }
  if (trace && dp.tex && (shaders[0] >> 32) == 0xB2DF7388ull) { static bool sdone = false; if (!sdone) { sdone = true; DumpTexture(dp.tex.Get(), "depth_after_sky.bmp"); DumpTexture(rt.tex.Get(), "color_after_sky.bmp"); } }
  if (trace && prim == 18 && (cmask != 0) && dp.tex) { static bool ddone = false; if (!ddone) { ddone = true; DumpTexture(dp.tex.Get(), "depth_before_terrain.bmp"); Log("nx: TRACE depth dump before first coloured patch draw vs=%08llX", (unsigned long long)(shaders[0] >> 32)); } }
  if (trace && prim != 1 && !depth_only) { static int tn = 0; static uint64_t pkey = 0; uint64_t ck = ((uint64_t)prim << 40) ^ (shaders[0] >> 32) ^ ((cmask != 0) ? 0x100000000000ull : 0); bool chg = ck != pkey; pkey = ck; static const int tskip = NXENV("NX_TRACE_SKIP") ? atoi(NXENV("NX_TRACE_SKIP")) : 0; static const char* dvs = NXENV("NX_TRACE_DUMPVS"); if (dvs) { char hv[16]; snprintf(hv, sizeof hv, "%08llX", (unsigned long long)(shaders[0] >> 32)); if (!strstr(dvs, hv) || tn >= 120) goto skip_dump; } else { if (!chg) goto skip_dump; if (tn < tskip) { ++tn; goto skip_dump; } if (tn >= tskip + 40) goto skip_dump; } char nm[64]; snprintf(nm, sizeof nm, "trace_%02d_vs%08llX_ps%08llX.bmp", tn++, (unsigned long long)(shaders[0] >> 32), (unsigned long long)(shaders[1] >> 32)); DumpTexture(rt.tex.Get(), nm); }
  skip_dump:
  static unsigned drawn = 0;
  if (drawn++ < 30) Log("nx: DRAW#%u prim=%u n=%u vs=%016llX ps=%016llX rt_base=%X %ux%u vp=%.0f,%.0f %.0fx%.0f blend=%X depth=%X",
      drawn, prim, count, (unsigned long long)shaders[0], (unsigned long long)shaders[1], base, rt.w, rt.h, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, bc0, depthctl);
  (void)stats_logged;
}

void GraphicsDraw(uint32_t initiator, uint32_t index_address, uint32_t index_info, const uint32_t* imm, uint32_t imm_dwords) {
  ++perf.draws;
  static const bool save_draws = getenv("NX_SAVEDRAWS") != nullptr;  // debug: registers of each new shader pair (was always on: file I/O on the CP thread)
  if (save_draws && saved_draws.insert({shaders[0], shaders[1]}).second) {
    char name[96]; snprintf(name, sizeof name, "draw_%016llx_%016llx.bin", (unsigned long long)shaders[0], (unsigned long long)shaders[1]);
    std::ofstream file(CaptureDirectory() / name, std::ios::binary);
    uint32_t header[] = {initiator, index_address, index_info, (uint32_t)registers.size()};
    file.write((char*)header, sizeof header);
    file.write((char*)registers.data(), registers.size() * 4);
  }
  if (!InitDevice()) return;
  uint32_t mode = registers[kRB_MODECONTROL] & 7;
  if ((uint64_t)g_frame == trace_frame) Log("nx: TRACE gd mode=%u init=%08X vs=%08llX ps=%08llX ctl=%08X dest=%08X colinfo=%08X surf=%08X", mode, initiator, (unsigned long long)(shaders[0] >> 32), (unsigned long long)(shaders[1] >> 32), registers[kRB_COPY_CONTROL], registers[kRB_COPY_DEST_BASE], registers[kRB_COLOR_INFO], registers[kRB_SURFACE_INFO]);
  if (mode == 6) { gpuprof::Scope gps(gpuprof::kGpCopy); HandleCopy(); }
  else if (mode == 4 || mode == 5) {
    ev_drawn = false; ev_rec = (uint64_t)g_frame == evlog_frame && !ev_dir.empty(); ev_ranges.clear(); g_ev_tex_rec = ev_rec; g_ev_texs.clear();
    g_bv_rec = mode == 4 && BakeVerifyOn() && ((registers[kRB_COLOR_INFO] >> 16) & 0xF) == 5; if (g_bv_rec) g_ev_tex_rec = true;
    DrawGeometry(initiator, index_address, index_info, imm, imm_dwords); DrawProf(7);  // 7: bind, draw and post-draw
    if (g_bv_rec && g_bv_draws.size() < 8) {  // what the game asked for: shaders, pixel centre, viewport, vertices, texture fetches
      char b[1400]; int o = 0; ShaderEntry* vs = GetShader(shaders[0], false); ShaderEntry* ps = GetShader(shaders[1], true);
      o += snprintf(b + o, sizeof b - o, "draw vs=%08X ps=%08X prim=%u n=%u vtxcntl=%08X vte=%08X sumode=%08X winoff=%08X wsc=%08X/%08X vp=", (uint32_t)(shaders[0] >> 32), (uint32_t)(shaders[1] >> 32),
                    initiator & 63, initiator >> 16, registers[0x2302], registers[kPA_CL_VTE_CNTL], registers[0x2205], registers[0x2080], registers[kPA_SC_WINDOW_SCISSOR_TL], registers[kPA_SC_WINDOW_SCISSOR_BR]);
      for (int k = 0; k < 6; ++k) o += snprintf(b + o, sizeof b - o, "%g%s", RegF(kPA_CL_VPORT_XSCALE + k), k < 5 ? "," : "");
      if (vs && !vs->t.vfetch_slots.empty()) { uint32_t c = vs->t.vfetch_slots[0], d0 = registers[0x4800 + c * 2], d1 = registers[0x4800 + c * 2 + 1], nd = std::min<uint32_t>((d1 >> 2) & 0xFFFFFF, 24);
        const uint32_t* g = (const uint32_t*)Phys((d0 >> 2) << 2); o += snprintf(b + o, sizeof b - o, " vb=%08X:", (d0 >> 2) << 2);
        for (uint32_t k = 0; k < nd && o < 1000; ++k) { uint32_t u = Swap32(g[k], d1 & 3); float f; memcpy(&f, &u, 4); o += snprintf(b + o, sizeof b - o, " %g", f); } }
      if (ps) for (uint32_t c : ps->t.tex_slots) { const uint32_t* t = &registers[0x4800 + c * 6]; uint32_t a = t[1] & 0x1FFFF000; bool r = resolved.count(a) && !resolved_to_memory.count(a);
        if (o < 1250) o += snprintf(b + o, sizeof b - o, " tf%u=%08X %08X %08X %08X %08X %08X%s", c, t[0], t[1], t[2], t[3], t[4], t[5], r ? "(host-resolved)" : ""); }
      { uint32_t pb = registers[kSQ_PS_CONST] & 0x1FF; auto pc = [&](uint32_t i, uint32_t k) { return RegF(0x4000 + (pb + i) * 4 + k); };
        if (o < 1340) o += snprintf(b + o, sizeof b - o, " c48=%g,%g,%g,%g c255x=%g colinfo=%08X", pc(48, 0), pc(48, 1), pc(48, 2), pc(48, 3), pc(255, 0), registers[kRB_COLOR_INFO]); }
      g_bv_draws.push_back(b);
    }
    if (g_bv_rec) { for (GuestTex* t : g_ev_texs) if (g_bv_srcs.size() < 16 && std::find(g_bv_srcs.begin(), g_bv_srcs.end(), t) == g_bv_srcs.end()) g_bv_srcs.push_back(t); g_bv_rec = false; g_ev_tex_rec = ev_rec; }
    ev_rec = false;
    if ((uint64_t)g_frame == evlog_frame && !ev_drawn)
      Log("nx: EV %04u SKIP prim=%u n=%u vs=%08X ps=%08X colinfo=%08X surf=%08X mode=%u vsok=%d psok=%d", evlog_n++, initiator & 63, initiator >> 16, (uint32_t)(shaders[0] >> 32), (uint32_t)(shaders[1] >> 32),
          registers[kRB_COLOR_INFO], registers[kRB_SURFACE_INFO], mode, GetShader(shaders[0], false) != nullptr, GetShader(shaders[1], true) != nullptr);
  }
}

// F9 capture: host copy of a guest texture compared block by block with guest memory, read exactly as the upload does
// (lay[], TiledOffset2D or linear rows, Swap32). Returns the differing blocks; *tot = blocks compared. Levels with
// differences get texverify_<addr>_L<n>.bmp (one pixel per block: white differs, grey same, black beyond the data).
static uint64_t EvVerifyGt(GuestTex& gt, uint64_t* tot, int* maps, char* lvs, size_t lvs_n) {
  *tot = 0; if (lvs_n) lvs[0] = 0;
  if (!gt.vmode || !gt.tex || !gt.nlev) return 0;
  D3D11_TEXTURE2D_DESC d{}; gt.tex->GetDesc(&d); if (d.ArraySize != 1) return 0;
  D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st; if (FAILED(device->CreateTexture2D(&sd, nullptr, &st))) return 0;
  context->CopyResource(st.Get(), gt.tex.Get());
  const uint32_t bl = gt.bpb_log2, bpb = 1u << bl; uint64_t diff = 0; int lo = 0;
  for (uint32_t i = 0; i < gt.nlev && i < d.MipLevels && i < 16; ++i) {
    const GuestTex::Lv& lv = gt.lay[i]; if (!lv.addr) continue;
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(context->Map(st.Get(), i, D3D11_MAP_READ, 0, &m))) continue;
    const uint8_t* sb = Phys(lv.addr); uint64_t ld = 0, lt = 0; std::vector<uint8_t> map((size_t)lv.bw * lv.bh, 0);
    for (uint32_t y = 0; y < lv.bh; ++y) for (uint32_t x = 0; x < lv.bw; ++x) {
      uint64_t off = gt.vmode == 1 ? (uint64_t)TiledOffset2D(x + lv.ox, y + lv.oy, lv.pitch, bl) : ((uint64_t)(y + lv.oy) * lv.pitch + x + lv.ox) << bl;
      if (off + bpb > lv.avail) continue;
      uint8_t g[16];
      if (bpb >= 4) { for (uint32_t b = 0; b < bpb; b += 4) { uint32_t wv; memcpy(&wv, sb + off + b, 4); wv = Swap32(wv, gt.endian); memcpy(g + b, &wv, 4); } }
      else if (gt.endian & 3) { uint32_t wv; memcpy(&wv, sb + (off & ~3ull), 4); wv = Swap32(wv, gt.endian); memcpy(g, (const uint8_t*)&wv + (off & 3), bpb); }
      else memcpy(g, sb + off, bpb);
      const uint8_t* h = (const uint8_t*)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpb;
      bool df = memcmp(g, h, bpb) != 0; ++lt; ld += df; map[(size_t)y * lv.bw + x] = df ? 255 : 96;
    }
    context->Unmap(st.Get(), i); *tot += lt; diff += ld;
    if (lvs_n && lo < (int)lvs_n - 40) lo += snprintf(lvs + lo, lvs_n - lo, " L%u:%llu/%llu", i, (unsigned long long)ld, (unsigned long long)lt);
    if (ld && maps && *maps < 24 && lv.bw * lv.bh <= (1u << 20)) {
      ++*maps; char nm[64]; snprintf(nm, sizeof nm, "texverify_%08X_L%u.bmp", gt.base, i);
      uint32_t ow = (lv.bw + 3) & ~3u; std::vector<uint8_t> bgr((size_t)ow * lv.bh * 3, 0);
      for (uint32_t y = 0; y < lv.bh; ++y) for (uint32_t x = 0; x < lv.bw; ++x) memset(&bgr[((size_t)(lv.bh - 1 - y) * ow + x) * 3], map[(size_t)y * lv.bw + x], 3);
      std::ofstream f(ev_dir / nm, std::ios::binary); uint32_t sz = 54 + (uint32_t)bgr.size(); uint8_t hdr[54] = {'B', 'M'}; memcpy(hdr + 2, &sz, 4); uint32_t of = 54, bi = 40, w = ow, hh = lv.bh; uint16_t pl = 1, bp = 24;
      memcpy(hdr + 10, &of, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &hh, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
      f.write((const char*)hdr, 54); f.write((const char*)bgr.data(), bgr.size());
    }
  }
  return diff;
}
// Per draw of the capture: the textures it fetched (g_ev_texs), each verified once per state (upload/patch/hash).
static std::set<std::tuple<GuestTex*, uint64_t, uint64_t, uint64_t>> ev_verified; static int ev_maps = 0; static uint64_t ev_vchecks = 0, ev_vbad = 0, ev_vskip = 0;
static void EvVerifyDrawTextures(unsigned n) {
  ResolveWbFlush(true);
  for (GuestTex* gt : g_ev_texs) {
    if (!gt->vmode) { ++ev_vskip; continue; }
    if (!ev_verified.insert({gt, gt->up_seq, gt->gpu_seq, gt->hash ^ gt->hash_f}).second) continue;
    uint64_t tot = 0; char lvs[256]; uint64_t df = EvVerifyGt(*gt, &tot, &ev_maps, lvs, sizeof lvs); ++ev_vchecks;
    D3D11_TEXTURE2D_DESC d{}; if (gt->tex) gt->tex->GetDesc(&d);
    bool scratch = gt->base < 0x125A0000u && gt->base + gt->extent > 0x12444000u;
    if (df || scratch) { ev_vbad += df != 0; Log("nx: EVTEX %04u %08X+%X %ux%u fmt=%u %s up_seq=%llu gpu_seq=%llu hash=%d differs=%llu/%llu%s", n, gt->base, gt->extent, d.Width, d.Height, (uint32_t)d.Format,
        gt->vmode == 1 ? "tiled" : "linear", (unsigned long long)gt->up_seq, (unsigned long long)gt->gpu_seq, gt->hash != 0, (unsigned long long)df, (unsigned long long)tot, lvs); }
  }
}
// End of the capture: every comparable texture used in the last 2 frames.
static void EvVerifyTextures() {
  int maps = 0; uint64_t tex_n = 0, bad_tex = 0, ctl_n = 0, ctl_bad = 0;
  ResolveWbFlush(true);  // pending bake write-backs: guest memory must hold them before comparing
  for (auto& [key, gt] : tex_cache) {
    if (!gt.vmode || !gt.tex || gt.used + 2 < g_frame) continue;
    uint64_t tot = 0; char lvs[256]; uint64_t diff = EvVerifyGt(gt, &tot, &maps, lvs, sizeof lvs);
    bool patched = gt.gpu_seq != 0; (patched ? tex_n : ctl_n)++; if (diff) (patched ? bad_tex : ctl_bad)++;
    D3D11_TEXTURE2D_DESC d{}; gt.tex->GetDesc(&d);
    if (diff || patched) Log("nx: TEXVERIFY %08X %ux%u fmt=%u %s %s gpu_seq=%llu up_seq=%llu bake_seq=%llu hash=%d differs=%llu/%llu%s", gt.base, d.Width, d.Height, (uint32_t)d.Format, patched ? "PATCHED" : "control",
        gt.vmode == 1 ? "tiled" : "linear", (unsigned long long)gt.gpu_seq, (unsigned long long)gt.up_seq, (unsigned long long)g_bake_seq, gt.hash != 0, (unsigned long long)diff, (unsigned long long)tot, lvs);
  }
  Log("nx: TEXVERIFY summary: patched textures %llu (with differences %llu), control %llu (with differences %llu); per-draw checks %llu, with differences %llu, not comparable %llu",
      (unsigned long long)tex_n, (unsigned long long)bad_tex, (unsigned long long)ctl_n, (unsigned long long)ctl_bad, (unsigned long long)ev_vchecks, (unsigned long long)ev_vbad, (unsigned long long)ev_vskip);
  ev_verified.clear(); ev_maps = 0; ev_vchecks = ev_vbad = ev_vskip = 0;
}
// Flip-model swapchain from the first game frame on (the startup "Compilando shaders" screen draws GDI text, which needs
// the blt model). The blt model (DXGI_SWAP_EFFECT_DISCARD) + Present(0) let DWM pick frames on its own clock: on the
// user's 165 Hz display 60 FPS showed as 2/3/3-refresh judder, and it disables FreeSync/VRR. Flip model + vsync'd Present
// gets VRR where the display has it (each frame shown when presented) and clean refresh alignment otherwise.
// NX_BLTMODEL=1 keeps the old swapchain.
static bool g_flip = false;
static void ResizeOutputIfNeeded() {
  if (!swapchain) return;
  uint32_t w, h; WindowOutputSize(w, h);
  D3D11_TEXTURE2D_DESC current{}; if (backbuffer) backbuffer->GetDesc(&current);
  if (backbuffer && current.Width == w && current.Height == h) return;
  ID3D11ShaderResourceView* empty_srvs[2] = {}; context->OMSetRenderTargets(0, nullptr, nullptr); context->PSSetShaderResources(0, 2, empty_srvs);
  target.Reset(); backbuffer.Reset(); context->Flush();
  HRESULT hr = swapchain->ResizeBuffers(g_flip ? 3 : 2, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
  if (FAILED(hr)) { Log("nx: output resize %ux%u failed %08X", w, h, (uint32_t)hr); return; }
  ComPtr<ID3D11Texture2D> buffer;
  if (SUCCEEDED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) && SUCCEEDED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target))) {
    backbuffer = buffer; Log("nx: output resized to %ux%u", w, h);
  }
}
static void SwitchToFlipModel() {
  static const bool blt = getenv("NX_BLTMODEL") != nullptr;
  if (blt || g_flip || !swapchain) return;
  ComPtr<IDXGIDevice> dd; ComPtr<IDXGIAdapter> ad; ComPtr<IDXGIFactory2> f2;
  if (FAILED(device.As(&dd)) || FAILED(dd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&f2)))) { Log("nx: flip model: no IDXGIFactory2"); return; }
  context->OMSetRenderTargets(0, nullptr, nullptr); context->Flush();
  target.Reset(); backbuffer.Reset(); swapchain.Reset(); context->Flush();
  uint32_t ow, oh; WindowOutputSize(ow, oh);
  DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = ow; d.Height = oh; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.Scaling = DXGI_SCALING_STRETCH;
  ComPtr<IDXGISwapChain1> sc1; HRESULT hr = f2->CreateSwapChainForHwnd(device.Get(), (HWND)WindowHandle(), &d, nullptr, nullptr, &sc1);
  if (SUCCEEDED(hr)) { sc1.As(&swapchain); g_flip = true; f2->MakeWindowAssociation((HWND)WindowHandle(), DXGI_MWA_NO_ALT_ENTER); }
  else {  // fall back to the old blt-model swapchain
    Log("nx: flip model swapchain failed %08X, back to blt model", (uint32_t)hr);
    DXGI_SWAP_CHAIN_DESC o{}; o.BufferDesc.Width = 1280; o.BufferDesc.Height = 720; o.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; o.SampleDesc.Count = 1;
    o.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; o.BufferCount = 2; o.OutputWindow = (HWND)WindowHandle(); o.Windowed = TRUE; o.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGIFactory> f1; ad->GetParent(IID_PPV_ARGS(&f1)); if (f1) f1->CreateSwapChain(device.Get(), &o, &swapchain);
  }
  if (!swapchain) return;
  ComPtr<ID3D11Texture2D> buffer;
  if (SUCCEEDED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) { device->CreateRenderTargetView(buffer.Get(), nullptr, &target); backbuffer = buffer; }
  if (ComPtr<IDXGIDevice1> d1; SUCCEEDED(device.As(&d1))) d1->SetMaximumFrameLatency(2);
  BindShadowInvalidate();
  Log("nx: swapchain: %s", g_flip ? "flip model (FLIP_DISCARD, 3 buffers, vsync present)" : "blt model");
}
void GraphicsPresent(uint32_t frontbuffer, uint32_t width, uint32_t height) {
  if (!InitDevice()) return;
  { static bool once = false; if (!once) { once = true; SwitchToFlipModel(); } }
  ResizeOutputIfNeeded();
  MexPoll();
  static unsigned logged = 0;
  auto it = resolved.find(frontbuffer & 0x1FFFFFFF);
  bool hit = it != resolved.end() && it->second.tex;
  if (logged++ < 20) Log("nx: present front=%08X %ux%u %s", frontbuffer, width, height, hit ? "HIT" : "miss");
  if (hit) {
    static ComPtr<ID3D11VertexShader> bvs; static ComPtr<ID3D11PixelShader> bps, bps_swap, gps[2][2]; static ComPtr<ID3D11RasterizerState> brs;
    static ComPtr<ID3D11SamplerState> present_sampler; static ComPtr<ID3D11Buffer> present_cb;
    static ComPtr<ID3D11Buffer> gbuf; static ComPtr<ID3D11ShaderResourceView> gsrv;
    if (!bvs) {
      ComPtr<ID3DBlob> b;
      if (Compile("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }", "vs_5_0", "present_vs", b)) device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &bvs);
      const char* present_common = "Texture2D<float4> t : register(t0); SamplerState s : register(s0); cbuffer P : register(b0) { float2 output_size; float2 pad; }; float4 main(float4 p : SV_Position) : SV_Target0 { float2 uv=p.xy/output_size; float3 c=saturate(t.SampleLevel(s,uv,0).rgb); return float4(c,1); }";
      if (Compile(present_common, "ps_5_0", "present_ps", b)) device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &bps);
      const char* present_swap = "Texture2D<float4> t : register(t0); SamplerState s : register(s0); cbuffer P : register(b0) { float2 output_size; float2 pad; }; float4 main(float4 p : SV_Position) : SV_Target0 { float2 uv=p.xy/output_size; return float4(saturate(t.SampleLevel(s,uv,0).bgr),1); }";
      if (Compile(present_swap, "ps_5_0", "present_ps_swap", b)) device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &bps_swap);
      D3D11_SAMPLER_DESC sm{}; sm.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR; sm.AddressU=sm.AddressV=sm.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD=D3D11_FLOAT32_MAX; device->CreateSamplerState(&sm,&present_sampler);
      D3D11_BUFFER_DESC cbd{}; cbd.ByteWidth=16;cbd.Usage=D3D11_USAGE_DEFAULT;cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;device->CreateBuffer(&cbd,nullptr,&present_cb);
      D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; device->CreateRasterizerState(&rd, &brs);
      // Gamma ramp present shaders (Xenia apply_gamma_pwl / apply_gamma_table): [pwl][bgr swap].
      for (int pwl = 0; pwl < 2; ++pwl) for (int sw = 0; sw < 2; ++sw) {
        std::string src = std::string("Texture2D<float4> t : register(t0); Buffer<uint> r : register(t1);\n"
          "float Pwl(uint i, uint e) { return saturate((float(e & 0xFFFFu) + float((i & 7u) * (e >> 16)) * 0.125) * (1.0 / (64.0 * 1023.0))); }\n"
          "SamplerState s : register(s0); cbuffer P : register(b0) { float2 output_size; float rcas_sharpness; float pad; }; float4 main(float4 p : SV_Position) : SV_Target0 { float2 uv=p.xy/output_size; float3 c = saturate(t.SampleLevel(s,uv,0).") + (sw ? "bgr" : "rgb") + ");\n" +
          (pwl ? "uint3 i = uint3(c * 1023.0 + 0.5); return float4(Pwl(i.r, r[256 + (i.r >> 3) * 3]), Pwl(i.g, r[256 + (i.g >> 3) * 3 + 1]), Pwl(i.b, r[256 + (i.b >> 3) * 3 + 2]), 1); }"
               : "uint3 i = uint3(c * 255.0 + 0.5); return float4(float((r[i.r] >> 20) & 1023u), float((r[i.g] >> 10) & 1023u), float(r[i.b] & 1023u), 1023.0) * (1.0 / 1023.0); }");
        char nm[32]; snprintf(nm, sizeof nm, "present_gamma_%d%d", pwl, sw);
        if (Compile(src.c_str(), "ps_5_0", nm, b)) device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &gps[pwl][sw]);

      }
      D3D11_BUFFER_DESC gd{}; gd.ByteWidth = sizeof gamma_ramp; gd.Usage = D3D11_USAGE_DEFAULT; gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (SUCCEEDED(device->CreateBuffer(&gd, nullptr, &gbuf))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = DXGI_FORMAT_R32_UINT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 256 + 128 * 3;
        device->CreateShaderResourceView(gbuf.Get(), &sd, &gsrv);
      }
    }
    static const bool no_gamma = getenv("NX_NOGAMMA") != nullptr;
    if (gbuf && gamma_dirty) { context->UpdateSubresource(gbuf.Get(), 0, nullptr, gamma_ramp, 0, 0); gamma_dirty = false; }
    if (bvs && bps) {
      BindShadowInvalidate(); ID3D11RenderTargetView* rtv = target.Get(); context->OMSetRenderTargets(1, &rtv, nullptr);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); context->OMSetDepthStencilState(nullptr, 0); context->RSSetState(brs.Get());
      D3D11_TEXTURE2D_DESC out_desc{}; backbuffer->GetDesc(&out_desc);
      float present_info[4]={(float)out_desc.Width,(float)out_desc.Height,0,0}; if(present_cb)context->UpdateSubresource(present_cb.Get(),0,nullptr,present_info,0,0);
      ID3D11Buffer* pcb_present=present_cb.Get();context->PSSetConstantBuffers(0,1,&pcb_present);
      D3D11_VIEWPORT vp{0, 0, (float)out_desc.Width, (float)out_desc.Height, 0, 1}; context->RSSetViewports(1, &vp);
      context->IASetInputLayout(nullptr); context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->GSSetShader(nullptr, nullptr, 0); context->VSSetShader(bvs.Get(), nullptr, 0);
      bool sw = swapped_resolves.count(frontbuffer & 0x1FFFFFFF) && bps_swap;
      uint32_t ffmt = registers[0x4801] & 0x3F;  // VdSwap wrote the frontbuffer fetch constant to slot 0 just before SWAP
      int pwl = (ffmt == 7 || ffmt == 54) ? 1 : 0;
      { static int lastp = -1; static unsigned sw_n = 0; if (lastp >= 0 && lastp != pwl && sw_n++ < 40) Log("nx: gamma mode switch -> %s fmt=%u front=%08X frame=%u", pwl ? "pwl" : "table", ffmt, frontbuffer, (unsigned)g_frame); lastp = pwl; }
      ID3D11PixelShader* ps = (!no_gamma && gsrv && gps[pwl][sw]) ? gps[pwl][sw].Get() : (sw ? bps_swap.Get() : bps.Get());
      { static int glog = 0; static bool last_written = false;
        if (glog < 8 && (glog == 0 || gamma_written != last_written)) { ++glog; last_written = gamma_written;
          Log("nx: gamma present fmt=%u mode=%s written=%d tbl[128]=%08X pwl[64]=%08X %08X %08X", ffmt, pwl ? "pwl" : "table", (int)gamma_written,
              gamma_ramp[128], gamma_ramp[256 + 64 * 3], gamma_ramp[256 + 64 * 3 + 1], gamma_ramp[256 + 64 * 3 + 2]); } }
      context->PSSetShader(ps, nullptr, 0); context->PSSetSamplers(0,1,&present_sampler);
      BindShadowInvalidate(); ID3D11ShaderResourceView* sv[2] = {it->second.srv.Get(), gsrv.Get()}; context->PSSetShaderResources(0, 2, sv);
      context->Draw(3, 0); ID3D11ShaderResourceView* nsv[2] = {}; context->PSSetShaderResources(0, 2, nsv);
    }
  } else {
    float c[4] = {0.0f, 0.0f, 0.25f, 1}; context->ClearRenderTargetView(target.Get(), c);
    static unsigned miss_log = 0; if (miss_log++ < 60) Log("nx: present MISS front=%08X frame=%u", frontbuffer, (unsigned)g_frame);
  }
  static const bool flickwatch = getenv("NX_FLICKWATCH") != nullptr;
  if (flickwatch) {  // debug: log whole-screen brightness jumps between consecutive presents
    static ComPtr<ID3D11Texture2D> st; static float prev = -1; static unsigned nlog = 0;
    D3D11_TEXTURE2D_DESC d{}; backbuffer->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    if (!st) device->CreateTexture2D(&d, nullptr, &st);
    D3D11_MAPPED_SUBRESOURCE m;
    if (st) { context->CopyResource(st.Get(), backbuffer.Get());
      if (SUCCEEDED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        uint64_t sum = 0, n = 0;
        for (uint32_t y = 0; y < d.Height; y += 16) for (uint32_t x = 0; x < d.Width; x += 16) { const uint8_t* q = (const uint8_t*)m.pData + y * m.RowPitch + x * 4; sum += q[0] + q[1] + q[2]; n += 3; }
        context->Unmap(st.Get(), 0);
        float mean = n ? (float)sum / n : 0;
        if (prev >= 0 && fabsf(mean - prev) > 12 && nlog++ < 400) Log("nx: FLICK frame=%u mean %.1f -> %.1f front=%08X hit=%d swap=%d fmt=%u", (unsigned)g_frame, prev, mean, frontbuffer, (int)hit, (int)swapped_resolves.count(frontbuffer & 0x1FFFFFFF), registers[0x4801] & 0x3F);
        prev = mean;
      } }
  }
  if ((uint64_t)g_frame == evlog_frame && !ev_dir.empty()) {  // F9 capture: the presented frame, full size
    DumpTexture(backbuffer.Get(), "final.bmp");
  }
  static unsigned frame = 0; ++frame; ++g_frame; ++g_present_count;
  g_post_phase = false;
  RefreshScaleCfg();
  if ((uint64_t)g_frame == evlog_frame + 1 && !ev_dir.empty()) { EvVerifyTextures(); Log("nx: F9 capture done (%u events) -> %s", evlog_n, ev_dir.string().c_str()); ev_dir.clear(); }
  {  // F9: capture the next frame (draw list in the log + a thumbnail after every draw), for offline diagnosis
    // Developer tool (hundreds of MB per capture): only with NX_F9CAPTURE=1 (nx_env.txt).
    static const bool f9key = getenv("NX_F9CAPTURE") != nullptr;
    static bool f9_prev = false; bool f9 = f9key && (GetAsyncKeyState(VK_F9) & 0x8000) != 0 && GetForegroundWindow() == (HWND)WindowHandle();
    // NX_F9BAKE=1: automatic capture of the frame after a lightmap bake (at most 3, >= 600 frames apart).
    static const bool f9bake = getenv("NX_F9BAKE") != nullptr; static int bake_caps = 0; static uint32_t bake_cap_frame = 0;
    bool auto_bake = (f9bake && ev_bake_seen && bake_caps < 3 && (bake_caps == 0 || g_frame >= bake_cap_frame + 600)) || g_green_trigger;
    g_green_trigger = false;
    ev_bake_seen = false;
    if (auto_bake && ev_dir.empty()) { ++bake_caps; bake_cap_frame = g_frame; Log("nx: F9BAKE: lightmap bake seen in frame %u, capturing the next one", g_frame); }
    if (((f9 && !f9_prev) || auto_bake) && ev_dir.empty()) {
      char nm[64]; snprintf(nm, sizeof nm, "capture_f9_%u", g_frame + 1); std::error_code ec;
      ev_dir = ShaderCacheDir().parent_path() / nm; std::filesystem::create_directories(ev_dir, ec);
      evlog_frame = g_frame + 1; evlog_n = 0; Log("nx: F9 capture of frame %llu -> %s", (unsigned long long)evlog_frame, ev_dir.string().c_str());
    }
    f9_prev = f9;
  }
  static const bool framedump = getenv("NX_FRAMEDUMP") != nullptr;
  // NX_FRAMESEQ=<offset>: dump 8 consecutive frames, starting <offset> frames after the first frame with >= 200 draws.
  static const char* seq_env = getenv("NX_FRAMESEQ"); static uint32_t seq_a = 0; static uint64_t seq_prev_draws = 0;
  if (seq_env && !seq_a && seq_env[0] == '@') seq_a = (uint32_t)atoi(seq_env + 1);  // @N: absolute frame
  if (seq_env && !seq_a && perf.draws - seq_prev_draws >= 200 && perf.draws >= seq_prev_draws) seq_a = frame + (uint32_t)atoi(seq_env);
  g_frame_draws_v.store((uint32_t)(perf.draws >= seq_prev_draws ? perf.draws - seq_prev_draws : perf.draws), std::memory_order_relaxed);
  seq_prev_draws = perf.draws;
  if (static const bool aw = getenv("NX_ATLASWATCH") != nullptr; aw) {  // diagnostic: atlas tiles (8 KB each) turning all-zero / back
    static uint8_t zs[512]; static bool init = false;
    for (int t = 0; t < 512; ++t) {
      uint32_t a = (t < 256 ? 0x0C3AF000u : 0x0C64F000u) + (uint32_t)(t & 255) * 0x2000u;
      const uint64_t* q = (const uint64_t*)Phys(a); uint64_t o = 0; for (int i = 0; i < 1024 && !o; ++i) o |= q[i];
      uint8_t z = o == 0;
      if (init && z != zs[t]) Log("nx: ATLASZERO tile %08X (%d,%d) %s frame=%u draws=%u", a, t & 15, (t & 255) >> 4, z ? "became ZERO" : "nonzero again", (unsigned)g_frame, g_frame_draws_v.load());
      zs[t] = z;
    }
    if (!init) { int nz = 0; for (int t = 0; t < 512; ++t) nz += zs[t]; Log("nx: ATLASZERO start frame=%u zero tiles=%d", (unsigned)g_frame, nz); }
    init = true;
  }
  bool seqdump = seq_a && frame >= seq_a && frame < seq_a + 8;
  if ((framedump && frame % 200 == 0 && frame / 200 <= 60) || seqdump) {  // debug (NX_FRAMEDUMP=1): dump the presented frame as BMP
    D3D11_TEXTURE2D_DESC d{}; backbuffer->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st; D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &st))) {
      context->CopyResource(st.Get(), backbuffer.Get());
      if (SUCCEEDED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> bgr(d.Width * d.Height * 3);
        for (uint32_t y = 0; y < d.Height; ++y) for (uint32_t x = 0; x < d.Width; ++x) {
          const uint8_t* p = (const uint8_t*)m.pData + y * m.RowPitch + x * 4; uint8_t* o = &bgr[((d.Height - 1 - y) * d.Width + x) * 3];
          o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; }
        context->Unmap(st.Get(), 0);
        char name[64]; snprintf(name, sizeof name, seqdump ? "seq_%u.bmp" : "frame_%u.bmp", seqdump ? frame - seq_a : frame);
        std::ofstream f(CaptureDirectory() / name, std::ios::binary);
        uint32_t sz = 54 + (uint32_t)bgr.size(); uint8_t hdr[54] = {'B','M'}; memcpy(hdr + 2, &sz, 4); uint32_t off = 54, bi = 40, w = d.Width, h = d.Height; uint16_t pl = 1, bp = 24;
        memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
        f.write((char*)hdr, 54); f.write((char*)bgr.data(), bgr.size());
      }
    }
  }
  {  // NX_FLICKERPROBE=1: mean colour of every presented frame (staging ring, read 3 frames late: no stall); a frame that
     // differs from both neighbours by > 12 levels is logged as FLICKER and dumped with its neighbours (flick_<frame>_k.bmp).
    static const bool fp = getenv("NX_FLICKERPROBE") != nullptr, f9green = getenv("NX_F9GREEN") != nullptr;
    if (fp || f9green) {
      constexpr int R = 4; static ComPtr<ID3D11Texture2D> ring[R]; static uint32_t ring_f[R]; static float hist[3][3]; static uint32_t hist_f[3]; static int hn = 0;
      static std::vector<uint8_t> keep[3]; static uint32_t kw = 0, kh = 0; static int dumped = 0;
      D3D11_TEXTURE2D_DESC d{}; backbuffer->GetDesc(&d);
      int slot = (int)(frame % R);
      if (!ring[slot]) { D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0; device->CreateTexture2D(&sd, nullptr, &ring[slot]); }
      int rs = (int)((frame + 1) % R);  // oldest slot (written R-1 frames ago)
      if (ring[rs] && ring_f[rs] && frame >= R) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(context->Map(ring[rs].Get(), 0, D3D11_MAP_READ, 0, &m))) {
          double c[3] = {0, 0, 0}; int n = 0, ng = 0, gn = 0;
          for (uint32_t y = 8; y < d.Height; y += 16) for (uint32_t x = 8; x < d.Width; x += 16) { const uint8_t* q = (const uint8_t*)m.pData + y * m.RowPitch + x * 4; c[0] += q[0]; c[1] += q[1]; c[2] += q[2]; ++n;
            if (y > d.Height / 3) { ++gn; if (q[1] >= 28 && q[1] > 1.45 * q[0] && q[1] > 1.45 * q[2]) ++ng; } }  // BGRA: q[1] = G
          if (f9green) {  // NX_F9GREEN=1: "lightmap green" on > 2% of the lower 2/3 -> F9 capture (max 3, >= 600 frames apart)
            static int caps = 0; static uint32_t capf = 0;
            if (gn && ng * 80 > gn && caps < 3 && (caps == 0 || frame >= capf + 600) && g_frame_draws_v.load() >= 900) { ++caps; capf = frame; g_green_trigger = true;
              Log("nx: F9GREEN: frame %u has %.1f%% green pixels, capturing", ring_f[rs], 100.0 * ng / gn); }
          }
          if (!fp) { context->Unmap(ring[rs].Get(), 0); goto probe_copy; }
          int k = hn % 3; for (int i = 0; i < 3; ++i) hist[k][i] = (float)(c[i] / n); hist_f[k] = ring_f[rs];
          std::vector<uint8_t>& kv = keep[k]; kv.resize((size_t)d.Width * d.Height * 3); kw = d.Width; kh = d.Height;
          for (uint32_t y = 0; y < d.Height; ++y) for (uint32_t x = 0; x < d.Width; ++x) { const uint8_t* q = (const uint8_t*)m.pData + y * m.RowPitch + x * 4; uint8_t* o = &kv[((d.Height - 1 - y) * d.Width + x) * 3]; o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; }
          context->Unmap(ring[rs].Get(), 0); ++hn;
          if (hn >= 3) {
            int a0 = (hn - 3) % 3, a1 = (hn - 2) % 3, a2 = (hn - 1) % 3;  // middle frame a1 vs neighbours
            auto dist = [&](int u, int v) { float m2 = 0; for (int i = 0; i < 3; ++i) m2 = std::max(m2, std::fabs(hist[u][i] - hist[v][i])); return m2; };
            float d01 = dist(a1, a0), d12 = dist(a1, a2), d02 = dist(a0, a2);
            static uint64_t nflick = 0;
            if (d01 > 12 && d12 > 12 && d02 < 6) {
              ++nflick; Log("nx: FLICKER frame %u: rgb %.0f,%.0f,%.0f vs neighbours %.0f,%.0f,%.0f / %.0f,%.0f,%.0f (draws/f %u)", hist_f[a1], hist[a1][2], hist[a1][1], hist[a1][0],
                  hist[a0][2], hist[a0][1], hist[a0][0], hist[a2][2], hist[a2][1], hist[a2][0], g_frame_draws_v.load());
              if (dumped < 6) { ++dumped; int ids[3] = {a0, a1, a2};
                for (int j = 0; j < 3; ++j) { char name[64]; snprintf(name, sizeof name, "flick_%u_%d.bmp", hist_f[a1], j); std::ofstream f(CaptureDirectory() / name, std::ios::binary);
                  uint32_t sz = 54 + (uint32_t)keep[ids[j]].size(); uint8_t hdr[54] = {'B','M'}; memcpy(hdr + 2, &sz, 4); uint32_t off = 54, bi = 40; uint16_t pl = 1, bp = 24;
                  memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &bi, 4); memcpy(hdr + 18, &kw, 4); memcpy(hdr + 22, &kh, 4); memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bp, 2);
                  f.write((char*)hdr, 54); f.write((char*)keep[ids[j]].data(), keep[ids[j]].size()); } }
            }
            static uint32_t lastrep = 0; if (frame - lastrep >= 600) { lastrep = frame; Log("nx: FLICKERPROBE frames %u, flicker events %llu", frame, (unsigned long long)nflick); }
          }
        }
      }
      probe_copy:
      if (ring[slot]) { context->CopyResource(ring[slot].Get(), backbuffer.Get()); ring_f[slot] = frame; }
    }
  }
  ShaderNoticeOverlay();
  if (backbuffer && target) { D3D11_TEXTURE2D_DESC bd{}; backbuffer->GetDesc(&bd); VideoMenuRender(device.Get(), context.Get(), target.Get(), bd.Width, bd.Height, g_present_count); BindShadowInvalidate();
    static const bool menutest = getenv("NX_MENUTEST") != nullptr;  // test aid: snapshot of the frame with the menu
    if (menutest && (g_frame == 900 || g_frame == 3000)) { char nm[48]; snprintf(nm, sizeof nm, "menutest_%u.bmp", (unsigned)g_frame); DumpTexture(backbuffer.Get(), nm); } }
  uint64_t pt0 = PerfNowUs();
  gpuprof::FrameEnd();
  // Pace capped frames with QPC. VSync is left to Present only in uncapped mode,
  // so the driver's refresh wait cannot silently defeat the selected cap.
  { static LARGE_INTEGER qf = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }(); static int64_t last_q = 0;
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    int fps_limit=WindowFpsLimit();
    if (last_q && fps_limit>0) {
      int64_t due = last_q + qf.QuadPart / fps_limit;
      if (c.QuadPart < due) {
        for (;;) { QueryPerformanceCounter(&c); int64_t left = due - c.QuadPart; if (left <= 0) break; if (left > qf.QuadPart / 500) Sleep(1); else _mm_pause(); }
      }
      if (c.QuadPart < due) c.QuadPart=due;
    }
    last_q = c.QuadPart; }
  static uint64_t g_present_only_us = 0, g_pace_us = 0;  // SLOWF: Present call alone / pacer sleep
  g_pace_us += PerfNowUs() - pt0;
  HRESULT hr; { CpWhere cw("Present"); uint64_t pq = PerfNowUs(); hr = swapchain->Present(WindowVsyncEnabled() && WindowFpsLimit()==0 ? 1 : 0, 0); g_present_only_us += PerfNowUs() - pq; }
  gpuprof::FrameBegin(g_frame + 1);
  perf.present_us += PerfNowUs() - pt0; ++perf.frames;
  GpuLatPoll(true);
  static uint64_t worst_us = 0, slow_n = 0; static uint32_t pace_h[7] = {};  // present-to-present: <8 8-12 12-15 15-18.5 18.5-25 25-40 >40 ms
  { static uint64_t prev = 0; uint64_t t = PerfNowUs(); if (prev) { uint64_t dt = t - prev; worst_us = std::max(worst_us, dt); if (dt > 40000) ++slow_n;
      static const uint64_t edges[6] = {8000, 12000, 15000, 18500, 25000, 40000}; int b = 0; while (b < 6 && dt >= edges[b]) ++b; ++pace_h[b]; }
    // SLOWF: per frame, CP busy = interval - waitreg - idle; slow (>18.5 ms) vs normal frames, every 5 s
    { static uint64_t pw = 0, pi = 0; static double acc[2][4]; static uint64_t mx[2]; static uint64_t lastl = 0;
      uint64_t w = perf.cp_waitreg_us.load(), id = perf.cp_idle_us.load(); uint64_t dw = w >= pw ? w - pw : w, di = id >= pi ? id - pi : id; pw = w; pi = id;
      if (prev) { uint64_t dt = t - prev; int k = dt > 18500; uint64_t busy = dt > dw + di ? dt - dw - di : 0;
        acc[k][0] += 1; acc[k][1] += busy; acc[k][2] += dw; acc[k][3] += di; mx[k] = std::max(mx[k], busy);
        { static uint64_t pc[24]; static double sx[2][24];  // what the slow frames have more of (per-frame deltas)
          ULONG64 cyc = 0; QueryThreadCycleTime(GetCurrentThread(), &cyc);  // CP thread CPU time (vs wall busy: preemption)
          uint64_t setup = draw_prof[1] + draw_prof[9] + draw_prof[10] + draw_prof[11] + draw_prof[13] + draw_prof[14];
          uint64_t cur[24] = {perf.draws, perf.tex_up, perf.tex_up_us, perf.mex_cpu_us, vb_stats.up_bytes, vb_stats.tex_full_n, vb_stats.tex_full_t, g_rwbp.px, vb_stats.hash_t, draw_prof[12],
                              (uint64_t)cyc, perf.present_us, perf.mex_block_us, draw_prof[13],
                              g_present_only_us, g_pace_us, setup, draw_prof[2], draw_prof[4] + draw_prof[12], draw_prof[5], draw_prof[6], draw_prof[7], draw_prof[8], draw_prof[3]};
          for (int i = 0; i < 24; ++i) { sx[k][i] += (double)(cur[i] >= pc[i] ? cur[i] - pc[i] : cur[i]); pc[i] = cur[i]; }
          if (t - lastl >= 5000000 && lastl) {
            double tk = 1000.0 / TscPerSec();
            for (int c = 1; c >= 0; --c) { double n = acc[c][0] ? acc[c][0] : 1;
              Log("nx: SLOWF %s per frame: draws %.0f texup %.2f (%.2f ms) cpuvs %.2f ms vbup %.0f KB fullhash %.1f (%.2f ms) rwb px %.0f vbhash %.2f ms gettex %.2f ms", c ? "slow  " : "normal",
                  sx[c][0] / n, sx[c][1] / n, sx[c][2] / n / 1000, sx[c][3] / n / 1000, sx[c][4] / n / 1024, sx[c][5] / n, sx[c][6] / n * tk, sx[c][7] / n, sx[c][8] / n * tk, sx[c][9] / n * tk);
              Log("nx: SLOWF %s per frame: CP thread cpu %.2f ms (wall busy above) present+pace %.2f ms mexblock %.2f ms wbflush %.2f ms", c ? "slow  " : "normal",
                  sx[c][10] / n * tk, sx[c][11] / n / 1000, sx[c][12] / n / 1000, sx[c][13] / n * tk);
              Log("nx: SLOWF %s per frame: Present call %.2f ms pacer %.2f ms | draw ms: setup %.2f const %.2f ps %.2f state %.2f idx %.2f draw %.2f vf %.2f vs %.2f", c ? "slow  " : "normal",
                  sx[c][14] / n / 1000, sx[c][15] / n / 1000, sx[c][16] / n * tk, sx[c][17] / n * tk, sx[c][18] / n * tk, sx[c][19] / n * tk, sx[c][20] / n * tk, sx[c][21] / n * tk, sx[c][22] / n * tk, sx[c][23] / n * tk); }
            memset(sx, 0, sizeof sx); } }
        if (!lastl) lastl = t;
        if (t - lastl >= 5000000) { lastl = t;
          Log("nx: SLOWF slow(>18.5) n=%.0f busy %.2f waitreg %.2f idle %.2f max busy %.2f | normal n=%.0f busy %.2f waitreg %.2f idle %.2f max busy %.2f ms",
              acc[1][0], acc[1][0] ? acc[1][1] / acc[1][0] / 1000 : 0, acc[1][0] ? acc[1][2] / acc[1][0] / 1000 : 0, acc[1][0] ? acc[1][3] / acc[1][0] / 1000 : 0, mx[1] / 1000.0,
              acc[0][0], acc[0][0] ? acc[0][1] / acc[0][0] / 1000 : 0, acc[0][0] ? acc[0][2] / acc[0][0] / 1000 : 0, acc[0][0] ? acc[0][3] / acc[0][0] / 1000 : 0, mx[0] / 1000.0);
          memset(acc, 0, sizeof acc); mx[0] = mx[1] = 0; } } }
    prev = t; }
  { static uint64_t lastp = PerfNowUs(); uint64_t nowp = PerfNowUs();
    if (nowp - lastp >= 5000000) { lastp = nowp;
      static DWORD hz = [] { DEVMODEW dm{}; dm.dmSize = sizeof dm; return EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmDisplayFrequency : 0ul; }();
      Log("nx: PACE monitor %luHz present intervals ms: <8 %u | 8-12 %u | 12-15 %u | 15-18.5 %u | 18.5-25 %u | 25-40 %u | >40 %u", hz, pace_h[0], pace_h[1], pace_h[2], pace_h[3], pace_h[4], pace_h[5], pace_h[6]);
      memset(pace_h, 0, sizeof pace_h); } }
  { static uint64_t last = PerfNowUs(); uint64_t now = PerfNowUs();
    if (now - last >= 5000000) {
      double f = perf.frames ? (double)perf.frames : 1.0;
      Log("nx: PERF %.1fs frames=%llu worst=%.1fms slow(>40ms)=%llu draws/f=%.0f mex/f=%.1f mexwait/f=%.1f (%.2f ms/f) texup/f=%.1f (%.2f ms/f) shaderwait=%.0f ms present=%.2f ms/f cpuvs/f=%.1f (%.2f ms/f)",
          (now - last) / 1e6, (unsigned long long)perf.frames, worst_us / 1000.0, (unsigned long long)slow_n, perf.draws / f, perf.mex / f, perf.mex_block / f, perf.mex_block_us / 1000.0 / f,
          perf.tex_up / f, perf.tex_up_us / 1000.0 / f, perf.shader_wait_us / 1000.0, perf.present_us / 1000.0 / f, perf.mex_cpu / f, perf.mex_cpu_us / 1000.0 / f);
      Log("nx: PERF6 gpu latency %.2f ms (end of frame submission -> GPU done, %llu frames)", gpu_lat_n ? gpu_lat_us / 1000.0 / gpu_lat_n : 0.0, (unsigned long long)gpu_lat_n);
      gpu_lat_us = gpu_lat_n = 0;
      gpuprof::LogLine();
      { double k = 1000.0 / TscPerSec() / f;
        Log("nx: PERF2 pagefaults=%llu cp_idle=%.2f waitreg=%.2f ms/f | draw sections ms/f: setup=%.2f const=%.2f vs=%.2f ps=%.2f state=%.2f idx=%.2f draw=%.2f vf=%.2f | setup = vsget %.2f + mexpoll %.2f + memexport %.2f + rest %.2f, ps = gettex %.2f + rest %.2f",
            (unsigned long long)PagesFaults(), perf.cp_idle_us.load() / 1000.0 / f, perf.cp_waitreg_us.load() / 1000.0 / f,
            (draw_prof[1] + draw_prof[9] + draw_prof[10] + draw_prof[11] + draw_prof[13] + draw_prof[14]) * k, draw_prof[2] * k, draw_prof[3] * k, (draw_prof[4] + draw_prof[12]) * k, draw_prof[5] * k, draw_prof[6] * k, draw_prof[7] * k, draw_prof[8] * k,
            draw_prof[9] * k, draw_prof[10] * k + draw_prof[13] * k + draw_prof[14] * k, draw_prof[11] * k, draw_prof[1] * k, draw_prof[12] * k, draw_prof[4] * k);
        Log("nx: PERF2 mexpoll split ms/f: wbflush %.2f (frames with a write-back Map in it %.2f/f) | close+latpoll %.2f | memexport readback %.2f (attempts %.2f/f)",
            draw_prof[13] * k, g_poll_rwb_maps / f, draw_prof[14] * k, draw_prof[10] * k, g_poll_mex_maps / f);
        g_poll_rwb_maps = g_poll_mex_maps = 0;
        Log("nx: PERF2 write-back detail per f: Map %.2f ms (%.2f Maps) finish %.2f ms | entries %.1f (bakes %.1f) pixels %.0f",
            g_rwbp.map_us / 1000.0 / f, g_rwbp.maps / f, g_rwbp.fin_us / 1000.0 / f, g_rwbp.n / f, g_rwbp.bakes / f, g_rwbp.px / f);
        g_rwbp = {};
        memset(draw_prof, 0, sizeof draw_prof);
        { double ms = 1000.0 / TscPerSec() / f;
        Log("nx: PERF3 vfetch/f calls=%.0f new=%.0f MB=%.2f allocMB=%.2f live=%zu pool=%.0fMB | all=%.2f hash=%.2f guard=%.2f look=%.2f patch=%.2f ms/f up=%.0f upMB=%.2f", vb_stats.calls / f, vb_stats.uniq / f, vb_stats.bytes / 1048576.0 / f, vb_stats.uniq_bytes / 1048576.0 / f, raw_cache.size(), raw_free_bytes / 1048576.0,
            vb_stats.all_t * ms, vb_stats.hash_t * ms, vb_stats.guard_t * ms, vb_stats.look_t * ms, vb_stats.patch_t * ms, vb_stats.up / f, vb_stats.up_bytes / 1048576.0 / f);
        Log("nx: PERF4 upload=%.2f ms/f | mex blocks n/ms per f: vfetch %.1f/%.2f tex %.1f/%.2f mexidx %.1f/%.2f idx %.1f/%.2f cpusync %.1f/%.2f publish %.1f/%.2f perdraw %.1f/%.2f gpupatch %.1f | rwbflush %.2f/%.2f ms",
            vb_stats.up_t * ms, mex_site_n[0] / f, mex_site_us[0] / 1000.0 / f, mex_site_n[1] / f, mex_site_us[1] / 1000.0 / f, mex_site_n[2] / f, mex_site_us[2] / 1000.0 / f,
            mex_site_n[3] / f, mex_site_us[3] / 1000.0 / f, mex_site_n[4] / f, mex_site_us[4] / 1000.0 / f, mex_site_n[5] / f, mex_site_us[5] / 1000.0 / f, mex_site_n[6] / f, mex_site_us[6] / 1000.0 / f, mex_site_n[7] / f, rwb_flush_n / f, rwb_flush_us / 1000.0 / f);
        rwb_flush_n = rwb_flush_us = 0;
        { static uint64_t lf = 0, lp = 0, lc = 0; uint64_t pf = PagesFaults(), pp = PagesProtectedPages(), pc = PagesProtectCalls();
          Log("nx: PERF7 page tracker %s per f: faults %.1f protect %.1f pages/%.1f calls | clean-skip/new: shm pages %.0f/%.1f idx %.0f/%.1f tex %.0f/%.1f",
              PagesEnabled() ? "on" : "OFF", (pf - lf) / f, (pp - lp) / f, (pc - lc) / f, vb_stats.pt_hit / f, vb_stats.pt_new / f, vb_stats.pt_idx_hit / f, vb_stats.pt_idx_new / f, vb_stats.pt_tex_hit / f, vb_stats.pt_tex_new / f);
          lf = pf; lp = pp; lc = pc;
          Log("nx: PERF7 exact texture check: %.0f full hashes/f (%.2f ms/f), sampled-hash misses %.2f/f (total TEXMISS lines above)", vb_stats.tex_full_n / f, vb_stats.tex_full_t * ms, vb_stats.tex_miss / f);
          Log("nx: PERF7 lightmap cpu-write notes %llu, same-frame re-checks %llu, re-checks with new content (stale avoided) %llu (totals)", (unsigned long long)g_cpuw_notes, (unsigned long long)g_cpuw_rechecks, (unsigned long long)g_cpuw_changed);
          Log("nx: PERF7 lightmap snapshots %llu, uploads from snapshot %llu (live memory already rewritten in %llu), unchanged reuse %llu (totals)", (unsigned long long)g_lmsnap_n, (unsigned long long)g_lmsnap_up, (unsigned long long)g_lmsnap_memdiff, (unsigned long long)g_lmsnap_reuse);
          if (g_bv_n) Log("nx: PERF7 bake verify: %llu bakes, exact copy of a source %llu, partial %llu, no match %llu, no source recorded %llu", (unsigned long long)g_bv_n, (unsigned long long)g_bv_exact, (unsigned long long)g_bv_part, (unsigned long long)g_bv_none, (unsigned long long)g_bv_nosrc); }
        { char b[512]; int o = 0; for (auto& [vs, n] : mex_vs_n) if (o < 480) o += snprintf(b + o, sizeof b - o, " %08X:%.1f", (uint32_t)(vs >> 32), n / f); Log("nx: PERF4 mex per vs/f:%s", b); }
        memset(mex_site_n, 0, sizeof mex_site_n); memset(mex_site_us, 0, sizeof mex_site_us); mex_vs_n.clear(); }
        vb_stats = {}; }
      perf.draws = perf.mex = perf.mex_cpu = perf.mex_cpu_us = perf.mex_block = perf.mex_block_us = perf.tex_up = perf.tex_up_us = perf.shader_wait_us = perf.present_us = perf.frames = 0;
      perf.cp_idle_us = 0; perf.cp_waitreg_us = 0; last = now; worst_us = 0; slow_n = 0;
    } }
  {  // HITCH: what a slow frame (>70 ms between presents) spent its time on; always on, capped
    static uint64_t hprev = 0, snap[8] = {}; static unsigned hn = 0;
    uint64_t t = PerfNowUs(), cur[8] = {perf.tex_up, perf.tex_up_us, perf.mex_block, perf.mex_block_us, perf.shader_wait_us, perf.draws, vb_stats.up, perf.cp_idle_us.load()};
    uint64_t d[8]; for (int i = 0; i < 8; ++i) d[i] = cur[i] >= snap[i] ? cur[i] - snap[i] : cur[i];
    if (hprev && t - hprev > 70000 && hn < 400) { ++hn;
      Log("nx: HITCH %.1f ms: texup %llu (%.1f ms) mexwait %llu (%.1f ms) shaderwait %.1f ms cp_idle %.1f ms draws %llu vbup %llu texcache %zu",
          (t - hprev) / 1000.0, (unsigned long long)d[0], d[1] / 1000.0, (unsigned long long)d[2], d[3] / 1000.0, d[4] / 1000.0, d[7] / 1000.0,
          (unsigned long long)d[5], (unsigned long long)d[6], tex_cache.size());
      char b[640]; int o = 0; uint32_t nn = 0, ni = 0, nc = 0;
      for (auto& r : tex_up_recs) if (o < 600) o += snprintf(b + o, sizeof b - o, " %c:%08X %ux%u f%u L%u %uKB %.1fms;", r.why, r.addr, r.w, r.h, r.fmt, r.levels, r.kb, r.us / 1000.0);
      (void)nn; (void)ni; (void)nc;
      Log("nx: HITCH   deferred so far %llu | slowest uploads:%s", (unsigned long long)tex_deferred, o ? b : " none"); }
    tex_up_recs.clear();
    hprev = t; memcpy(snap, cur, sizeof snap);
  }
  {  // tex_cache eviction: guest textures unused for ~30 s (streamed out; the cache otherwise only grows)
    static uint32_t last_sweep = 0;
    static const bool noevict = getenv("NX_NOTEXEVICT") != nullptr;
    if (!noevict && g_frame - last_sweep >= 300) {
      last_sweep = g_frame; size_t n0 = tex_cache.size();
      for (auto it = tex_cache.begin(); it != tex_cache.end();) { if (g_frame - it->second.used > 900) it = tex_cache.erase(it); else ++it; }
      if (tex_cache.size() != n0) { tex_memo.clear(); g_last_guest_tex = nullptr; static unsigned ln = 0; if (ln++ < 20) Log("nx: texture cache: evicted %zu, %zu left", n0 - tex_cache.size(), tex_cache.size()); }
    }
  }
  if (FAILED(hr)) Log("nx: native present failed %08X", (uint32_t)hr);
}

// Occlusion/visibility sync (port of the ReX fable3_hook_consume_occlusion_readback): the game polls the GPU fence,
// then reads the flags a memexport pass wrote. The fence passes as soon as the CP executed the packets, but memexport
// results are applied asynchronously (MexPoll), so the CPU could read the previous frame's flags -> scenery flicker.
static std::mutex mreq_mu; static std::condition_variable mreq_cv;
static std::atomic<uint64_t> mreq_seq{0}, mreq_done{0}; static uint32_t mreq_lo = ~0u, mreq_hi = 0;
uint32_t GraphicsFrameCount() { return g_frame; }
uint32_t GraphicsLastFrameDraws() { return g_frame_draws_v.load(std::memory_order_relaxed); }  // NX_AUTOPLAY: menu vs world
void GraphicsMexPublish() {  // CP thread: guest-observable point (fence, interrupt, swap, idle)
  ResolveWbFlush(false);
  if (MexMode() == 2) return;
  // Only results the guest CPU reads must be in memory now: not the passes that only the GPU consumes (vertex fetches
  // get them via MexPatchGpu/MexGuard; ReX memexport_readback_shaders) nor the occlusion flags (synced at their CPU
  // consumer, GraphicsMexSync). Flush up to the last pending pass that may be read by the CPU. NX_MEXPUBLISHALL=1 = all.
  static const bool all = getenv("NX_MEXPUBLISHALL") != nullptr;
  static const bool occl_sync = getenv("NX_NOOCCLSYNC") == nullptr;
  auto cpu_read = [&](uint64_t vs) {
    if (vs == 0xAB61BD3744527A46ull || vs == 0xF7517CD40EC1A2CEull) return false;  // ReX 4ACD4C68.., F8EE0BE5..: GPU-only
    if (vs == 0x597113F410C6755Bull && occl_sync) return false;                     // occlusion (ReX A2B89404..)
    return true;
  };
  size_t last = SIZE_MAX;
  for (size_t i = 0; i < mex_pending.size(); ++i) if (all || cpu_read(mex_pending[i].vs)) last = i;
  if (last == SIZE_MAX) return;
  uint64_t target = mex_pending[last].seq;
  mex_site = 5; while (!mex_pending.empty() && mex_pending.front().seq <= target) MexFlushFront(true);
}
bool GraphicsMexRequestPending() { return mreq_done.load() < mreq_seq.load(); }
// may_defer (CP inside a command buffer): do not block on the GPU; the CP keeps executing packets and retries on
// the next one (the guest thread waits either way). The passes waited for are those queued when the request was
// first seen, as the blocking path would. Idle CP: blocking (nothing else would retry). NX_NOMEXDEFER=1: always block.
void GraphicsServiceMex(bool may_defer) {
  if (!GraphicsMexRequestPending()) return;
  static const bool nodefer = getenv("NX_NOMEXDEFER") != nullptr;
  static uint64_t svc_sq = 0, svc_limit = 0;
  if (may_defer && !nodefer) {  // the same request is retried at most every 50 us (this runs once per packet)
    static uint64_t next_try = 0; static const uint64_t gap = (uint64_t)(TscPerSec() / 20000);
    uint64_t now = Tsc();
    if (svc_sq == mreq_seq.load() && now < next_try) return;
    next_try = now + gap;
  }
  uint64_t sq; uint32_t lo, hi;
  { std::lock_guard lk(mreq_mu); sq = mreq_seq; lo = mreq_lo; hi = mreq_hi; }
  if (svc_sq != sq) { svc_sq = sq; svc_limit = mex_seq; }
  bool done = true;
  mex_site = 4; mex_guard_union = true;
  if (hi > lo) {
    if (may_defer && !nodefer) done = MexGuardTry(lo, hi - lo, svc_limit);
    else MexGuard(lo, hi - lo);
  }
  mex_guard_union = false;
  if (!done) return;
  { std::lock_guard lk(mreq_mu); if (mreq_seq == sq) { mreq_lo = ~0u; mreq_hi = 0; } mreq_done = std::max(mreq_done.load(), sq); }
  mreq_cv.notify_all();
}
bool GraphicsMexSync(uint32_t phys, uint32_t size, uint32_t timeout_ms) {
  uint64_t sq;
  { std::lock_guard lk(mreq_mu); mreq_lo = std::min(mreq_lo, phys & 0x1FFFFFFF); mreq_hi = std::max(mreq_hi, (phys & 0x1FFFFFFF) + size); sq = ++mreq_seq; }
  GpuWakeCp();
  std::unique_lock lk(mreq_mu);
  return mreq_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return mreq_done.load() >= sq; });
}
void PerfAddCp(uint64_t idle_us, uint64_t waitreg_us) { PerfAddCpImpl(idle_us, waitreg_us); }
}

