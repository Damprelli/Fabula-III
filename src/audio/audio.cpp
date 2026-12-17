// Native runtime: audio. XAudio render-driver clients (the game's XAudio2 mixes 256-sample 5.1 frames and submits them
// from its driver callback) + XMA contexts (decoded by xma_decoder/xma_context). Output goes to the host through
// Windows XAudio2 (5.1 folded to stereo). Same pacing as the ReXGlue/Xenia AudioSystem: each client has a semaphore
// counting free frame slots; the worker runs the guest callback once per free slot.
#include <windows.h>
#include <xaudio2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include "../kernel/kernel.h"
#include "xma/decoder.h"
#include "conversion.h"
#include "downmix.h"

using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

namespace {
constexpr int kMaxClients = 8;
constexpr uint32_t kQueuedFrames = 8;          // SDK default audio_maxqframes
constexpr uint32_t kChannelSamples = 256, kFrameSamples = kChannelSamples * 6;

struct Output;
struct Client {
  bool in_use = false;
  uint32_t callback = 0, callback_arg = 0, wrapped_arg = 0;
  HANDLE sem = nullptr;
  Output* out = nullptr;
};

// One host voice per client: frames are converted to interleaved stereo and queued; OnBufferEnd frees a slot.
struct Output : IXAudio2VoiceCallback {
  HANDLE sem;
  IXAudio2SourceVoice* voice = nullptr;
  std::array<std::vector<float>, kQueuedFrames + 2> bufs;
  uint32_t next = 0;
  std::thread clock;              // fallback when there is no audio device: release slots at the playback rate
  std::atomic<bool> clock_run{false};
  explicit Output(HANDLE s) : sem(s) { for (auto& b : bufs) b.resize(kChannelSamples * 2); }
  void STDMETHODCALLTYPE OnBufferEnd(void*) override { ReleaseSemaphore(sem, 1, nullptr); }
  void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
  void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
  void STDMETHODCALLTYPE OnStreamEnd() override {}
  void STDMETHODCALLTYPE OnBufferStart(void*) override {}
  void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
  void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) override {}
};

std::mutex g_mu;
Client g_clients[kMaxClients];
HANDLE g_wake = nullptr;                       // signaled when a client is (un)registered
IXAudio2* g_xa = nullptr;
IXAudio2MasteringVoice* g_master = nullptr;
std::once_flag g_init_once;
rex::audio::XmaDecoder* g_xma = nullptr;

void HostInit() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(XAudio2Create(&g_xa, 0, XAUDIO2_DEFAULT_PROCESSOR))) { g_xa = nullptr; Log("nx: audio: XAudio2Create failed (silent)"); return; }
  if (FAILED(g_xa->CreateMasteringVoice(&g_master, 2, 48000))) { g_xa->Release(); g_xa = nullptr; Log("nx: audio: no output device (silent)"); return; }
  Log("nx: audio: XAudio2 output 48 kHz stereo");
}

Output* CreateOutput(HANDLE sem) {
  auto* o = new Output(sem);
  if (g_xa) {
    WAVEFORMATEX wf{}; wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; wf.nChannels = 2; wf.nSamplesPerSec = 48000;
    wf.wBitsPerSample = 32; wf.nBlockAlign = 8; wf.nAvgBytesPerSec = 48000 * 8;
    if (SUCCEEDED(g_xa->CreateSourceVoice(&o->voice, &wf, XAUDIO2_VOICE_NOPITCH, 1.0f, o))) { o->voice->Start(); return o; }
    o->voice = nullptr;
  }
  o->clock_run = true;
  o->clock = std::thread([o] {
    auto t = std::chrono::steady_clock::now();
    const auto period = std::chrono::microseconds(kChannelSamples * 1000000 / 48000);
    while (o->clock_run) { t += period; std::this_thread::sleep_until(t); ReleaseSemaphore(o->sem, 1, nullptr); }
  });
  return o;
}
void DestroyOutput(Output* o) {
  if (!o) return;
  if (o->voice) { o->voice->Stop(); o->voice->FlushSourceBuffers(); o->voice->DestroyVoice(); }
  if (o->clock.joinable()) { o->clock_run = false; o->clock.join(); }
  delete o;
}
void SubmitFrame(Output* o, const float* frame) {
  if (!o->voice) return;   // clocked fallback releases slots by itself
  auto& b = o->bufs[o->next]; o->next = (o->next + 1) % o->bufs.size();
  rex::audio::conversion::sequential_6_BE_to_interleaved_2_LE(b.data(), frame, kChannelSamples, rex::audio::GetStereoFold(),
                                                             rex::audio::GetOutputGain());
  {  // diagnostics: peak level every ~10 s
    static uint32_t frames = 0; static float peak = 0;
    for (float v : b) peak = std::max(peak, std::fabs(v));
    if (++frames % 1875 == 0) { Log("nx: audio peak %.3f over %u frames", peak, frames); peak = 0; }
  }
  XAUDIO2_BUFFER xb{}; xb.AudioBytes = kChannelSamples * 2 * sizeof(float); xb.pAudioData = (const BYTE*)b.data();
  if (FAILED(o->voice->SubmitSourceBuffer(&xb))) ReleaseSemaphore(o->sem, 1, nullptr);
}

// Guest worker (Xenia AudioSystem::WorkerThreadMain): runs each client's driver callback once per free frame slot.
void WorkerMain(PPCContext& c) {
  for (;;) {
    HANDLE hs[kMaxClients + 1]; int idx[kMaxClients]; DWORD n = 0;
    {
      std::lock_guard lk(g_mu);
      for (int i = 0; i < kMaxClients; i++) if (g_clients[i].in_use) { idx[n] = i; hs[n++] = g_clients[i].sem; }
    }
    hs[n] = g_wake;
    DWORD r = WaitForMultipleObjects(n + 1, hs, FALSE, 500);
    if (r >= WAIT_OBJECT_0 + n) continue;   // wake (client list changed) or timeout
    uint32_t cb = 0, arg = 0;
    { std::lock_guard lk(g_mu); auto& cl = g_clients[idx[r - WAIT_OBJECT_0]]; if (cl.in_use) { cb = cl.callback; arg = cl.wrapped_arg; } }
    if (!cb) continue;
    c.r3.u64 = arg;
    CallGuest(c, cb);
  }
}

void EnsureStarted() {
  std::call_once(g_init_once, [] {
    HostInit();
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto t = StartHostGuestThread(WorkerMain, 0x20000);
    if (t) t->name = "Audio Worker";
  });
}
rex::audio::XmaDecoder* Xma() {
  static std::once_flag once;
  std::call_once(once, [] { g_xma = new rex::audio::XmaDecoder(); g_xma->Setup(); });
  return g_xma;
}
}  // namespace

namespace nx {
// MMIO 0x7FEA0000..0x7FEAFFFF (APU / XMA registers), from the runtime's MMIO handler.
bool AudioMmioRead(uint32_t addr, uint32_t* v) { if ((addr & 0xFFFF0000u) != 0x7FEA0000u) return false; *v = Xma()->ReadRegister(addr); return true; }
bool AudioMmioWrite(uint32_t addr, uint32_t v) { if ((addr & 0xFFFF0000u) != 0x7FEA0000u) return false; Xma()->WriteRegister(addr, v); return true; }
}  // namespace nx

NX_IMPORT(XAudioGetSpeakerConfig) { if (A(3).u32) wr32(A(3).u32, 0x00010001); ret(ctx, 0); }
NX_IMPORT(XAudioGetVoiceCategoryVolume) {   // (unk, float* out)
  float one = 1.0f; uint32_t b; memcpy(&b, &one, 4); if (A(4).u32) wr32(A(4).u32, b); ret(ctx, 0);
}
NX_IMPORT(XAudioRegisterRenderDriverClient) {   // (callback_ptr -> {callback, arg}, driver_ptr)
  uint32_t cp = A(3).u32, dp = A(4).u32;
  if (!cp || !rd32(cp)) { ret(ctx, 0x80070057); return; }
  EnsureStarted();
  Xma();
  std::lock_guard lk(g_mu);
  int i = 0; while (i < kMaxClients && g_clients[i].in_use) i++;
  if (i == kMaxClients) { ret(ctx, 0x80070057); return; }
  auto& cl = g_clients[i];
  if (!cl.sem) cl.sem = CreateSemaphoreW(nullptr, 0, kQueuedFrames, nullptr);
  ReleaseSemaphore(cl.sem, kQueuedFrames, nullptr);
  cl.callback = rd32(cp); cl.callback_arg = rd32(cp + 4);
  cl.wrapped_arg = SystemAlloc(4); wr32(cl.wrapped_arg, cl.callback_arg);
  cl.out = CreateOutput(cl.sem);
  cl.in_use = true;
  if (dp) wr32(dp, 0x41550000u | (uint32_t)i);
  Log("nx: XAudioRegisterRenderDriverClient callback=%08X arg=%08X -> client %d", cl.callback, cl.callback_arg, i);
  SetEvent(g_wake);
  ret(ctx, 0);
}
NX_IMPORT(XAudioUnregisterRenderDriverClient) {   // (driver)
  uint32_t i = A(3).u32 & 0xFFFF;
  Output* o = nullptr;
  {
    std::lock_guard lk(g_mu);
    if (i >= kMaxClients || !g_clients[i].in_use) { ret(ctx, 0); return; }
    auto& cl = g_clients[i];
    o = cl.out; cl.out = nullptr; cl.in_use = false; cl.callback = 0;
    if (cl.wrapped_arg) SystemFree(cl.wrapped_arg); cl.wrapped_arg = 0;
  }
  DestroyOutput(o);
  while (WaitForSingleObject(g_clients[i].sem, 0) == WAIT_OBJECT_0) {}
  SetEvent(g_wake);
  ret(ctx, 0);
}
NX_IMPORT(XAudioSubmitRenderDriverFrame) {   // (driver, samples_ptr)
  uint32_t i = A(3).u32 & 0xFFFF, p = A(4).u32;
  Output* o = nullptr;
  { std::lock_guard lk(g_mu); if (i < kMaxClients && g_clients[i].in_use) o = g_clients[i].out; }
  if (o && p) SubmitFrame(o, reinterpret_cast<const float*>(host(p)));
  { static int n = 0; if (n++ < 3) Log("nx: XAudioSubmitRenderDriverFrame client %u samples %08X", i, p); }
  ret(ctx, 0);
}
NX_IMPORT(XMACreateContext) {   // (context_out_ptr)
  uint32_t p = Xma()->AllocateContext();
  if (A(3).u32) wr32(A(3).u32, p);
  { static int n = 0; if (n++ < 5) Log("nx: XMACreateContext -> %08X", p); }
  ret(ctx, p ? 0 : 0xC0000017);
}
NX_IMPORT(XMAReleaseContext) { Xma()->ReleaseContext(A(3).u32); ret(ctx, 0); }
