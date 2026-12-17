// Temporal upscaler bridge: D3D11 renderer -> D3D12 queue (same adapter) -> FSR 3.1 (FidelityFX API, signed AMD DLLs
// loaded at runtime). Interop as experiments/d3d12_bridge (Codex prototype, validated on the RX 6600): NT-handle shared
// textures opened in D3D12 and one shared fence, waited on GPU-side by both APIs (no CPU stall).
#include "upscaler.h"
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <filesystem>
#include <string>
#define _WINDOWS
#include "ffx_api.h"
#include "ffx_api_loader.h"
#include "ffx_upscale.h"
#include "dx12/ffx_api_dx12.h"
#include "xess/xess_d3d12.h"

namespace nx { void Log(const char* fmt, ...); }

namespace nx::up {
namespace {
using Microsoft::WRL::ComPtr;

struct Shared { ComPtr<ID3D11Texture2D> t11; ComPtr<ID3D12Resource> t12; };

struct State {
  bool ok = false, failed = false;
  int mode = 0;
  uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
  ComPtr<ID3D11Device5> dev11; ComPtr<ID3D11DeviceContext4> ctx11;
  ComPtr<ID3D12Device> dev12; ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> fence12; ComPtr<ID3D11Fence> fence11; uint64_t fence_value = 0;
  static constexpr int kFrames = 3;
  ComPtr<ID3D12CommandAllocator> alloc[kFrames]; uint64_t alloc_fence[kFrames] = {}; int frame = 0;
  ComPtr<ID3D12GraphicsCommandList> list;
  Shared color, depth, motion, output;
  HMODULE ffx_dll = nullptr; ffxFunctions ffx{}; ffxContext ctx = nullptr;
  HMODULE xess_dll = nullptr; xess_context_handle_t xess = nullptr;
  decltype(&xessD3D12Execute) xexec = nullptr;
} g;

HRESULT OpenShared(ID3D11Texture2D* t, ComPtr<ID3D12Resource>& out) {
  ComPtr<IDXGIResource1> r; HRESULT hr = t->QueryInterface(IID_PPV_ARGS(&r)); if (FAILED(hr)) return hr;
  HANDLE h = nullptr; hr = r->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h); if (FAILED(hr)) return hr;
  hr = g.dev12->OpenSharedHandle(h, IID_PPV_ARGS(&out)); CloseHandle(h); return hr;
}
HRESULT MakeShared(uint32_t w, uint32_t h, DXGI_FORMAT f, UINT bind, Shared& s) {
  D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
  d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind; d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  HRESULT hr = g.dev11->CreateTexture2D(&d, nullptr, &s.t11); if (FAILED(hr)) return hr;
  return OpenShared(s.t11.Get(), s.t12);
}
void FfxMessage(uint32_t type, const wchar_t* msg) {
  char b[512]; WideCharToMultiByte(CP_UTF8, 0, msg, -1, b, sizeof b, nullptr, nullptr); nx::Log("nx: FSR message %u: %s", type, b);
}
bool InitFsr() {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::filesystem::path dir = std::filesystem::path(exe).parent_path();
  if (!g.ffx_dll) g.ffx_dll = LoadLibraryW((dir / L"amd_fidelityfx_loader_dx12.dll").c_str());
  if (!g.ffx_dll) { nx::Log("nx: FSR: amd_fidelityfx_loader_dx12.dll not found next to the exe"); return false; }
  ffxLoadFunctions(&g.ffx, g.ffx_dll);
  if (!g.ffx.CreateContext || !g.ffx.Dispatch) { nx::Log("nx: FSR: loader exports missing"); return false; }
  ffxCreateBackendDX12Desc be{}; be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; be.device = g.dev12.Get();
  ffxCreateContextDescUpscale cd{}; cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; cd.header.pNext = &be.header;
  cd.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
  if (getenv("NX_FSRDEBUG")) cd.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
  cd.maxRenderSize = {g.rw, g.rh}; cd.maxUpscaleSize = {g.ow, g.oh}; cd.fpMessage = FfxMessage;
  ffxReturnCode_t rc = g.ffx.CreateContext(&g.ctx, &cd.header, nullptr);
  if (rc != FFX_API_RETURN_OK) { nx::Log("nx: FSR: ffxCreateContext failed (%u)", rc); g.ctx = nullptr; return false; }
  return true;
}
bool InitXess() {
  wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::filesystem::path dir = std::filesystem::path(exe).parent_path();
  if (!g.xess_dll) g.xess_dll = LoadLibraryW((dir / L"libxess.dll").c_str());
  if (!g.xess_dll) { nx::Log("nx: XeSS: libxess.dll not found next to the exe"); return false; }
  auto create = (decltype(&xessD3D12CreateContext))GetProcAddress(g.xess_dll, "xessD3D12CreateContext");
  auto init = (decltype(&xessD3D12Init))GetProcAddress(g.xess_dll, "xessD3D12Init");
  auto vscale = (decltype(&xessSetVelocityScale))GetProcAddress(g.xess_dll, "xessSetVelocityScale");
  g.xexec = (decltype(&xessD3D12Execute))GetProcAddress(g.xess_dll, "xessD3D12Execute");
  if (!create || !init || !vscale || !g.xexec) { nx::Log("nx: XeSS: exports missing"); return false; }
  xess_result_t r = create(g.dev12.Get(), &g.xess);
  if (r != XESS_RESULT_SUCCESS) { nx::Log("nx: XeSS: create context failed (%d)", (int)r); return false; }
  const float ratio = (float)g.ow / (float)g.rw;
  xess_d3d12_init_params_t ip{}; ip.outputResolution = {g.ow, g.oh};
  ip.qualitySetting = ratio >= 2.5f ? XESS_QUALITY_SETTING_ULTRA_PERFORMANCE : ratio >= 1.85f ? XESS_QUALITY_SETTING_PERFORMANCE : ratio >= 1.6f ? XESS_QUALITY_SETTING_BALANCED
                    : ratio >= 1.4f ? XESS_QUALITY_SETTING_QUALITY : ratio >= 1.15f ? XESS_QUALITY_SETTING_ULTRA_QUALITY : XESS_QUALITY_SETTING_AA;
  ip.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
  r = init(g.xess, &ip);
  if (r != XESS_RESULT_SUCCESS) { nx::Log("nx: XeSS: init failed (%d)", (int)r); return false; }
  vscale(g.xess, (float)g.rw, (float)g.rh);  // motion vectors in UV units -> pixels
  return true;
}
}  // namespace

// Waits for the D3D12 queue, then frees the effect context and the shared textures (device, queue and fence stay).
static void Release() {
  if (g.queue && g.fence12) {
    const uint64_t v = ++g.fence_value; g.queue->Signal(g.fence12.Get(), v);
    if (g.fence12->GetCompletedValue() < v) { HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); g.fence12->SetEventOnCompletion(v, e); WaitForSingleObject(e, 2000); CloseHandle(e); }
  }
  if (g.ctx && g.ffx.DestroyContext) g.ffx.DestroyContext(&g.ctx, nullptr);
  g.ctx = nullptr;
  if (g.xess && g.xess_dll) { auto destroy = (decltype(&xessDestroyContext))GetProcAddress(g.xess_dll, "xessDestroyContext"); if (destroy) destroy(g.xess); }
  g.xess = nullptr;
  g.color = {}; g.depth = {}; g.motion = {}; g.output = {};
  g.ok = false;
}
static bool InitDevice(ID3D11Device* device, ID3D11DeviceContext* context) {
  if (g.dev12) return true;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&g.dev11))) || FAILED(context->QueryInterface(IID_PPV_ARGS(&g.ctx11)))) { nx::Log("nx: upscaler: D3D11.4 interfaces unavailable"); return false; }
  ComPtr<IDXGIDevice> dx; ComPtr<IDXGIAdapter> ad;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dx))) || FAILED(dx->GetAdapter(&ad))) return false;
  HRESULT hr = D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev12));
  if (FAILED(hr)) { nx::Log("nx: upscaler: D3D12CreateDevice failed %08X", (unsigned)hr); return false; }
  D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(g.dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)))) return false;
  if (FAILED(g.dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g.fence12)))) return false;
  { HANDLE h = nullptr; if (FAILED(g.dev12->CreateSharedHandle(g.fence12.Get(), nullptr, GENERIC_ALL, nullptr, &h))) return false;
    hr = g.dev11->OpenSharedFence(h, IID_PPV_ARGS(&g.fence11)); CloseHandle(h); if (FAILED(hr)) { nx::Log("nx: upscaler: OpenSharedFence failed %08X", (unsigned)hr); return false; } }
  for (auto& a : g.alloc) if (FAILED(g.dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
  if (FAILED(g.dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g.list)))) return false;
  g.list->Close();
  return true;
}

bool Init(ID3D11Device* device, ID3D11DeviceContext* context, int mode, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
  const bool same = g.mode == mode && g.rw == rw && g.rh == rh && g.ow == ow && g.oh == oh;
  if (g.ok && same) return true;
  if (g.failed && same) return false;  // retried only when the settings change
  if (g.ok) Release();
  g.failed = true;  // until everything below succeeds
  g.mode = mode; g.rw = rw; g.rh = rh; g.ow = ow; g.oh = oh;
  if (!InitDevice(device, context)) { g.dev12.Reset(); return false; }
  if (FAILED(MakeShared(rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, g.color)) ||
      FAILED(MakeShared(rw, rh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, g.depth)) ||
      FAILED(MakeShared(rw, rh, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, g.motion)) ||
      FAILED(MakeShared(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, g.output))) {
    nx::Log("nx: upscaler: shared textures failed"); return false;
  }
  bool ok = false;
  if (mode == 1) ok = InitFsr();
  else if (mode == 2) ok = InitXess();
  else nx::Log("nx: upscaler mode %d unknown", mode);
  if (!ok) { Release(); g.failed = true; return false; }
  g.ok = true; g.failed = false;
  nx::Log("nx: upscaler %s ready: %ux%u -> %ux%u", Name(), rw, rh, ow, oh);
  return true;
}

ID3D11Texture2D* InColor() { return g.color.t11.Get(); }
ID3D11Texture2D* InDepth() { return g.depth.t11.Get(); }
ID3D11Texture2D* InMotion() { return g.motion.t11.Get(); }
ID3D11Texture2D* Output() { return g.output.t11.Get(); }
const char* Name() { return g.mode == 1 ? "FSR 3.1" : g.mode == 2 ? "XeSS" : "none"; }

bool Run(float jx, float jy, bool reset, float frame_ms) {
  if (!g.ok) return false;
  // D3D11 inputs written -> D3D12 queue waits for them.
  const uint64_t in_ready = ++g.fence_value;
  if (FAILED(g.ctx11->Signal(g.fence11.Get(), in_ready))) return false;
  g.ctx11->Flush();
  if (FAILED(g.queue->Wait(g.fence12.Get(), in_ready))) return false;
  // Recycle the oldest allocator (GPU done with it).
  int f = g.frame++ % State::kFrames;
  if (g.fence12->GetCompletedValue() < g.alloc_fence[f]) {
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); g.fence12->SetEventOnCompletion(g.alloc_fence[f], e); WaitForSingleObject(e, 1000); CloseHandle(e);
  }
  g.alloc[f]->Reset(); g.list->Reset(g.alloc[f].Get(), nullptr);
  bool ok = false;
  if (g.mode == 1 && g.ctx) {
    ffxDispatchDescUpscale dd{}; dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = g.list.Get();
    dd.color = ffxApiGetResourceDX12(g.color.t12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dd.depth = ffxApiGetResourceDX12(g.depth.t12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dd.motionVectors = ffxApiGetResourceDX12(g.motion.t12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dd.output = ffxApiGetResourceDX12(g.output.t12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dd.jitterOffset = {jx, jy};
    dd.motionVectorScale = {(float)g.rw, (float)g.rh};
    dd.renderSize = {g.rw, g.rh}; dd.upscaleSize = {g.ow, g.oh};
    dd.enableSharpening = true; dd.sharpness = 0.3f;
    dd.frameTimeDelta = frame_ms; dd.preExposure = 1.0f; dd.reset = reset;
    dd.cameraNear = 0.1f; dd.cameraFar = 1000.0f; dd.cameraFovAngleVertical = 1.0f; dd.viewSpaceToMetersFactor = 1.0f;
    ffxReturnCode_t rc = g.ffx.Dispatch(&g.ctx, &dd.header);
    ok = rc == FFX_API_RETURN_OK;
    static int errs = 0; if (!ok && errs++ < 8) nx::Log("nx: FSR dispatch failed (%u)", rc);
  }
  if (g.mode == 2 && g.xess) {
    xess_d3d12_execute_params_t ep{};
    ep.pColorTexture = g.color.t12.Get(); ep.pVelocityTexture = g.motion.t12.Get(); ep.pDepthTexture = g.depth.t12.Get(); ep.pOutputTexture = g.output.t12.Get();
    ep.jitterOffsetX = jx; ep.jitterOffsetY = jy; ep.exposureScale = 1.0f; ep.resetHistory = reset ? 1u : 0u;
    ep.inputWidth = g.rw; ep.inputHeight = g.rh;
    xess_result_t r = g.xexec(g.xess, g.list.Get(), &ep);
    ok = r == XESS_RESULT_SUCCESS;
    static int errs = 0; if (!ok && errs++ < 8) nx::Log("nx: XeSS execute failed (%d)", (int)r);
  }
  g.list->Close();
  ID3D12CommandList* lists[] = {g.list.Get()};
  g.queue->ExecuteCommandLists(1, lists);
  // D3D12 output written -> D3D11 context waits for it.
  const uint64_t out_ready = ++g.fence_value;
  g.queue->Signal(g.fence12.Get(), out_ready);
  g.alloc_fence[f] = out_ready;
  g.ctx11->Wait(g.fence11.Get(), out_ready);
  return ok;
}
}  // namespace nx::up
