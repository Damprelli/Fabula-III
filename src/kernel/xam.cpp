// Native runtime: XAM / xbox system imports (input, user, notify, system queries).
#define NOMINMAX
#include "kernel.h"
#include "../runtime/window.h"
#include <windows.h>
#include <xinput.h>
#include <shlobj.h>
#include <vector>
#include <deque>
#include <map>
#include <mutex>

using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

namespace {
constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED_X = 0x48F, ERROR_SUCCESS_X = 0;
constexpr uint64_t kXuid = 0xB13EBABEBABEBABEull;  // Xenia/ReX default profile: saves are shared with Fable3-ReX

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
XInputGetStateFn g_get = nullptr; XInputSetStateFn g_set = nullptr; bool g_xi_init = false;
void XInputInit() {
  if (g_xi_init) return; g_xi_init = true;
  HMODULE m = LoadLibraryW(L"xinput1_4.dll"); if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
  if (m) { g_get = (XInputGetStateFn)GetProcAddress(m, "XInputGetState"); g_set = (XInputSetStateFn)GetProcAddress(m, "XInputSetState"); }
}
}  // namespace

NX_IMPORT(XamInputGetState) {   // (user_index, flags, state_ptr)
  { static int n = 0; if (n++ < 3) Log("nx: XamInputGetState user=%u", A(3).u32); }
  XInputInit();
  uint32_t user = A(3).u32, out = A(5).u32;
  XINPUT_STATE st{};
  if (user != 0 && user != 0xFF) { ret(ctx, ERROR_DEVICE_NOT_CONNECTED_X); return; }
  // Automation must win over a connected physical pad too; otherwise NX_AUTOPLAY silently falls through to live input.
  static bool automation = _wgetenv(L"NX_AUTOPRESS") != nullptr || _wgetenv(L"NX_AUTOPLAY") != nullptr;
  DWORD physical_input = (g_get && !automation) ? g_get(0, &st) : ERROR_DEVICE_NOT_CONNECTED_X;
  if (automation) {
    WindowInput(st.Gamepad.wButtons, st.Gamepad.sThumbLX, st.Gamepad.sThumbLY,
        st.Gamepad.sThumbRX, st.Gamepad.sThumbRY, st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger);
    st.dwPacketNumber = GetTickCount();
  } else {
    // Keyboard/mouse pad (fable3_input.ini): always "connected"; merged with a real controller when enabled.
    const bool pad = physical_input == ERROR_SUCCESS;
    if (!pad) st = {};
    WindowKeyboardMerge(st.Gamepad.wButtons, st.Gamepad.sThumbLX, st.Gamepad.sThumbLY,
        st.Gamepad.sThumbRX, st.Gamepad.sThumbRY, st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger, pad);
    st.dwPacketNumber = GetTickCount();
  }
  wr32(out, st.dwPacketNumber);
  wr16(out + 4, st.Gamepad.wButtons); wr8(out + 6, st.Gamepad.bLeftTrigger); wr8(out + 7, st.Gamepad.bRightTrigger);
  wr16(out + 8, (uint16_t)st.Gamepad.sThumbLX); wr16(out + 10, (uint16_t)st.Gamepad.sThumbLY);
  wr16(out + 12, (uint16_t)st.Gamepad.sThumbRX); wr16(out + 14, (uint16_t)st.Gamepad.sThumbRY);
  ret(ctx, ERROR_SUCCESS_X);
}
NX_IMPORT(XamInputGetCapabilities) {   // (user_index, flags, caps_ptr)
  { static int n = 0; if (n++ < 3) Log("nx: XamInputGetCapabilities user=%u", A(3).u32); }
  XInputInit();
  uint32_t user = A(3).u32, out = A(5).u32;
  XINPUT_STATE st{};
  if (user != 0 && user != 0xFF) { ret(ctx, ERROR_DEVICE_NOT_CONNECTED_X); return; }
  memset(host(out), 0, 20);
  wr8(out, 1); wr8(out + 1, 1); wr16(out + 2, 0);
  wr16(out + 4, 0xF3FF); wr8(out + 6, 0xFF); wr8(out + 7, 0xFF);
  wr16(out + 8, 0xFFFF); wr16(out + 10, 0xFFFF); wr16(out + 12, 0xFFFF); wr16(out + 14, 0xFFFF);
  wr16(out + 16, 0xFFFF); wr16(out + 18, 0xFFFF);
  ret(ctx, ERROR_SUCCESS_X);
}
NX_IMPORT(XamInputSetState) {   // (user_index, flags, vibration_ptr)
  XInputInit();
  if (g_set && (A(3).u32 == 0)) {
    XINPUT_VIBRATION v{}; v.wLeftMotorSpeed = rd16(A(5).u32); v.wRightMotorSpeed = rd16(A(5).u32 + 2);
    g_set(0, &v); ret(ctx, 0);
  } else ret(ctx, ERROR_DEVICE_NOT_CONNECTED_X);
}

NX_IMPORT(XamAlloc) { ret(ctx, SystemAlloc(A(4).u32)); }   // (flags, size)
NX_IMPORT(XamFree) { SystemFree(A(3).u32); }
NX_IMPORT(XamGetSystemVersion) { ret(ctx, 0x20000000 | 17559); }
NX_IMPORT(XamTaskSchedule) { ret(ctx, 0); }
NX_IMPORT(XamLoaderTerminateTitle) { Log("nx: XamLoaderTerminateTitle"); ExitProcess(0); }
NX_IMPORT(XGetLanguage) { ret(ctx, 1); }       // English
NX_IMPORT(XGetGameRegion) { ret(ctx, 0x00FF); }
NX_IMPORT(XGetAVPack) { ret(ctx, 6); }          // HDMI
NX_IMPORT(XGetVideoMode) {
  uint32_t p = A(3).u32; memset(host(p), 0, 0x30);
  wr32(p, 1280); wr32(p + 4, 720); wr32(p + 12, 1); wr32(p + 16, 1);
  float rr = 60.0f; uint32_t b; memcpy(&b, &rr, 4); wr32(p + 20, b); wr32(p + 24, 1);
}

// Notification listeners (as Xenia XNotifyListener / KernelState::BroadcastNotification): the handle is a manual-reset
// event, signaled while its queue is not empty.
namespace {
struct NotifyListener { std::shared_ptr<KEvent> ev; uint64_t mask; uint32_t max_version; std::deque<std::pair<uint32_t, uint32_t>> q; };
std::mutex g_notify_mu; std::map<uint32_t, NotifyListener> g_listeners; bool g_notified_startup = false, g_notified_live = false;
void NotifyEnqueue(NotifyListener& l, uint32_t id, uint32_t data) {   // g_notify_mu held
  if (!(l.mask & (1ull << ((id >> 25) & 0x3F))) || ((id >> 16) & 0x1FF) > l.max_version) return;
  l.q.emplace_back(id, data); SetEvent(l.ev.get());
}
}  // namespace
namespace nx {
void BroadcastNotification(uint32_t id, uint32_t data) {
  std::lock_guard lk(g_notify_mu);
  for (auto& [h, l] : g_listeners) NotifyEnqueue(l, id, data);
}
}  // namespace nx
NX_IMPORT(XamNotifyCreateListener) {   // (mask(64), max_version)
  auto e = std::make_shared<KEvent>(true, false);
  uint32_t h = AddHandle(e);
  std::lock_guard lk(g_notify_mu);
  auto& l = g_listeners[h]; l.ev = e; l.mask = ctx.r3.u64; l.max_version = std::min<uint32_t>(A(4).u32, 10);
  // Games expect a few notifications on startup, only for the first listener (Xenia RegisterNotifyListener).
  if (!g_notified_startup && (l.mask & 1)) { g_notified_startup = true; NotifyEnqueue(l, 0x9, 0); NotifyEnqueue(l, 0xA, 1); }
  if (!g_notified_live && (l.mask & 2)) { g_notified_live = true; NotifyEnqueue(l, 0x02000001, 0x001510F1); NotifyEnqueue(l, 0x02000003, 0); }
  ret(ctx, h);
}
NX_IMPORT(XNotifyGetNext) {   // (handle, match_id, id_ptr, param_ptr)
  uint32_t h = A(3).u32, match = A(4).u32, idp = A(5).u32, pp = A(6).u32;
  if (pp) wr32(pp, 0);
  if (!idp) { ret(ctx, 0); return; }
  wr32(idp, 0);
  std::lock_guard lk(g_notify_mu);
  auto it = g_listeners.find(h);
  if (it == g_listeners.end()) { ret(ctx, 0); return; }
  auto& q = it->second.q;
  auto e = q.begin();
  if (match) while (e != q.end() && e->first != match) ++e;
  if (e == q.end()) { ret(ctx, 0); return; }
  wr32(idp, e->first); if (pp) wr32(pp, e->second);
  { static int n = 0; if (n++ < 20) Log("nx: XNotifyGetNext -> %08X (%08X)", e->first, e->second); }
  q.erase(e);
  if (q.empty()) ResetEvent(it->second.ev.get());
  ret(ctx, 1);
}
NX_IMPORT(XNotifyPositionUI) {}

NX_IMPORT(XamUserGetSigninState) { { static int n = 0; if (n++ < 5) Log("nx: XamUserGetSigninState user=%u", A(3).u32); } ret(ctx, A(3).u32 == 0 || A(3).u32 == 0xFE ? 1 : 0); }   // signed in locally
NX_IMPORT(XamUserGetXUID) {   // (user, flags, xuid_ptr)
  if (A(3).u32 != 0 && A(3).u32 != 0xFE) { ret(ctx, 0x80070525); return; }   // ERROR_NO_SUCH_USER
  wr64(A(5).u32, kXuid); ret(ctx, 0);
}
NX_IMPORT(XamUserGetName) {   // (user, buffer, buffer_len)
  uint32_t buf = A(4).u32, len = A(5).u32;
  const char* n = "Player"; uint32_t k = 0;
  for (; n[k] && k + 1 < len; k++) wr8(buf + k, n[k]);
  wr8(buf + k, 0); ret(ctx, 0);
}
NX_IMPORT(XamUserCheckPrivilege) { wr32(A(5).u32, 1); ret(ctx, 0); }   // (user, priv, result_ptr)
NX_IMPORT(XamUserGetSigninInfo) {   // (user, flags, info_ptr)
  uint32_t p = A(5).u32; memset(host(p), 0, 0x20);
  wr64(p, kXuid); wr32(p + 8, 0); wr32(p + 12, 1);
  memcpy(host(p + 16), "Player", 7);
  ret(ctx, A(3).u32 == 0 ? 0 : 0x80070525);
}
// Title-specific profile settings (binary), persisted as Xenia/ReX do: Documents\fable_3\4D5308D6\profile\User\<id hex>.
// NX_PROFILEDIR=<dir> overrides the folder (test runs).
static std::wstring ProfileDir() {
  static std::wstring d = [] {
    if (const wchar_t* e = _wgetenv(L"NX_PROFILEDIR")) return std::wstring(e);
    wchar_t docs[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs))) return std::wstring(L"profile");
    return std::wstring(docs) + L"\\fable_3\\4D5308D6\\profile\\User";
  }();
  return d;
}
static std::wstring ProfileBlobPath(uint32_t sid) { wchar_t n[16]; swprintf(n, 16, L"%08X", sid); return ProfileDir() + L"\\" + n; }
std::vector<uint8_t> ProfileBlobRead(uint32_t sid) {
  std::vector<uint8_t> d; HANDLE h = CreateFileW(ProfileBlobPath(sid).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return d;
  DWORD sz = GetFileSize(h, nullptr); if (sz != INVALID_FILE_SIZE && sz <= 0x10000) { d.resize(sz); DWORD r = 0; ReadFile(h, d.data(), sz, &r, nullptr); d.resize(r); }
  CloseHandle(h); return d;
}
static void ProfileBlobWrite(uint32_t sid, const uint8_t* p, uint32_t n) {
  std::wstring dir = ProfileDir();
  for (size_t i = 3; i < dir.size(); i++) if (dir[i] == L'\\') CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
  CreateDirectoryW(dir.c_str(), nullptr);
  HANDLE h = CreateFileW(ProfileBlobPath(sid).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (h != INVALID_HANDLE_VALUE) { DWORD w = 0; if (n) WriteFile(h, p, n, &w, nullptr); CloseHandle(h); }
}
static void OvComplete(uint32_t ov, uint32_t result) {
  wr32(ov + 0, result); wr32(ov + 4, 0); wr32(ov + 0x18, result ? (0x80070000u | (result & 0xFFFF)) : 0);
  uint32_t ev = rd32(ov + 0xC);
  if (ev) { auto o = LookupHandle(ev); if (o && o->type == KType::Event) SetEvent(static_cast<KEvent*>(o.get())); }
}
NX_IMPORT(XamUserWriteProfileSettings) {   // (title_id, user_index, setting_count, settings, overlapped)
  uint32_t count = A(5).u32, st = A(6).u32, ov = A(7).u32;
  if (!count || !st) { ret(ctx, 87); return; }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t e = st + i * 40, sid = rd32(e + 16);
    if ((sid >> 28) != 6 || rd8(e + 24) != 6) continue;  // binary (title-specific) settings are persisted
    uint32_t n = std::min<uint32_t>(rd32(e + 32), (sid >> 16) & 0xFFF), p = rd32(e + 36);
    if (n && !p) continue;
    ProfileBlobWrite(sid, n ? host(p) : nullptr, n);
    { static int k = 0; if (k++ < 40) Log("nx: XamUserWriteProfileSettings %08X: %u bytes", sid, n); }
  }
  BroadcastNotification(0xE, 1);   // kXNotificationSystemProfileSettingChanged, user 0 bit (as Xenia)
  if (ov) { OvComplete(ov, 0); ret(ctx, 0x3E5); } else ret(ctx, 0);
}
NX_IMPORT(XamUserReadProfileSettings) {
  // title, user, xuid_count, xuids, setting_count, ids, size_ptr, buffer, overlapped
  uint32_t user = A(4).u32, xcount = A(5).u32, xuids = A(6).u32;
  uint32_t count = A(7).u32, ids = A(8).u32, size_ptr = A(9).u32, out = A(10).u32;
  uint32_t ov = rd32(ctx.r1.u32 + 0x54);
  if (!size_ptr || !ids || count < 1 || count > 32 || xcount > 1 || (xcount && !xuids)) { ret(ctx, 87); return; }
  uint32_t needed = 8 + count * 40;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = rd32(ids + i * 4), type = id >> 28;
    if (type == 4 || type == 6) needed += (id >> 16) & 0xFFF;
  }
  uint32_t supplied = rd32(size_ptr);
  if (!out || supplied < needed) {
    wr32(size_ptr, needed);
    static unsigned logged = 0;
    if (logged++ < 8) Log("nx: profile size query user=%u count=%u required=%u", user, count, needed);
    ret(ctx, 122); return;
  }
  // Read synchronously; with an overlapped it is completed at once (as Xenia). User 0xFF/0xFE = any signed-in user.
  if (!xcount && user >= 0xFE) user = 0;
  if ((!xcount && user != 0) || (xcount && rd64(xuids) != kXuid)) { if (ov) { OvComplete(ov, 1317); ret(ctx, 0x3E5); } else ret(ctx, 1317); return; }
  std::vector<uint32_t> values;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = rd32(ids + i * 4), value = 0;
    switch (id) {
      case 0x10040003: value = 3; break;  // controller vibration
      case 0x1004000E: value = 100; break;  // voice volume
      case 0x10040002: case 0x10040004: case 0x10040005:
      case 0x1004000C: case 0x1004000D: case 0x10040013:
      case 0x10040015: case 0x10040018: break;
      default:
        if ((id >> 28) == 6) { value = 0; break; }   // title-specific binary blob: not yet written -> empty
        Log("nx: unsupported profile setting %08X", id); ret(ctx, 87); return;
    }
    values.push_back(value);
  }
  memset(host(out), 0, needed);
  wr32(out, count); wr32(out + 4, out + 8);
  uint32_t ext = out + 8 + count * 40;  // binary settings: data after the array, max size each (Xenia WriteToGuest)
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t entry = out + 8 + i * 40;
    uint32_t sid = rd32(ids + i * 4);
    bool blob = (sid >> 28) == 6;
    if (xcount) wr64(entry + 8, kXuid); else wr32(entry + 8, user);
    wr32(entry + 16, sid);
    if (blob) {  // title-specific data saved by XamUserWriteProfileSettings (same files as Xenia/ReX)
      uint32_t maxsz = (sid >> 16) & 0xFFF; std::vector<uint8_t> d = ProfileBlobRead(sid);
      if (d.size() > maxsz) d.resize(maxsz);
      wr32(entry, d.empty() ? 0 : 2);  // 0 = not set, 2 = title
      wr8(entry + 24, 6);
      if (!d.empty()) { memcpy(host(ext), d.data(), d.size()); wr32(entry + 32, (uint32_t)d.size()); wr32(entry + 36, ext); }
      ext += maxsz;
    }
    else { wr32(entry, 1); wr8(entry + 24, 1); wr32(entry + 32, values[i]); }  // XUSER_DATA INT32, default
  }
  { static int n = 0; if (n++ < 20) Log("nx: XamUserReadProfileSettings user=%u count=%u first=%08X ov=%08X", user, count, rd32(ids), ov); }
  wr32(size_ptr, needed);
  if (ov) { OvComplete(ov, 0); ret(ctx, 0x3E5); } else ret(ctx, 0);
}
NX_IMPORT(XamGetExecutionId) {   // (out_ptr)
  uint32_t p = rd32(A(3).u32); (void)p;
  // XEX_EXECUTION_ID: media_id, version, base_version, title_id(4D5308D6), platform, exe_type, disc_number, disc_count, savegame_id
  uint32_t out = SystemAlloc(0x18);
  wr32(out + 0, 0xD99E18E7); wr32(out + 4, 3); wr32(out + 8, 3); wr32(out + 12, 0x4D5308D6);
  wr8(out + 16, 0); wr8(out + 17, 0x1); wr8(out + 18, 1); wr8(out + 19, 1);
  wr32(A(3).u32, out); ret(ctx, 0);
}
NX_IMPORT(XexCheckExecutablePrivilege) { ret(ctx, 0); }
NX_IMPORT(XeCryptSha) {}

// ------------------------------------------------------------------ Xex module imports (no loadable modules yet)
NX_IMPORT(XexLoadImage) {   // (name, flags, version, out_handle_ptr)
  Log("nx: XexLoadImage('%s', flags=%08X) -> not found", GuestString(A(3).u32).c_str(), A(4).u32);
  ret(ctx, X_STATUS_NO_SUCH_FILE);
}
// xam.xex: a module handle whose exports are the host functions nx::XamExportAddress provides (others are not found).
namespace nx { uint32_t XamExportAddress(uint32_t ordinal); }
constexpr uint32_t kXamModuleHandle = 0xF0D00001;
NX_IMPORT(XexGetModuleHandle) {   // (name, out_handle_ptr)
  std::string name = A(3).u32 ? GuestString(A(3).u32) : "(null)";
  static bool noxam = _wgetenv(L"NX_NOXAMMOD") != nullptr;
  if (!noxam && _stricmp(name.c_str(), "xam.xex") == 0) { if (A(4).u32) wr32(A(4).u32, kXamModuleHandle); ret(ctx, 0); return; }
  Log("nx: XexGetModuleHandle('%s') -> not found", name.c_str());
  ret(ctx, X_STATUS_NO_SUCH_FILE);
}
NX_IMPORT(XexGetProcedureAddress) {   // (handle, ordinal, out_ptr)
  uint32_t addr = A(3).u32 == kXamModuleHandle ? XamExportAddress(A(4).u32) : 0;
  { static int n = 0; if (n++ < 40) Log("nx: XexGetProcedureAddress(handle %08X, ordinal %u) -> %08X", A(3).u32, A(4).u32, addr); }
  if (!addr) { ret(ctx, X_STATUS_NOT_FOUND); return; }
  if (A(5).u32) wr32(A(5).u32, addr);
  ret(ctx, 0);
}
NX_IMPORT(NetDll_XNetGetTitleXnAddr) {   // (caller, XNADDR* out): offline -> XNET_GET_XNADDR_NONE (1); 0 would mean "pending" and the game polls forever
  if (A(4).u32) memset(host(A(4).u32), 0, 36);
  ret(ctx, 1);
}
NX_IMPORT(XexUnloadImage) { ret(ctx, 0); }
