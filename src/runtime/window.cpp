#define NOMINMAX
#include "window.h"
#include "../kernel/kernel.h"
#include <windows.h>
#include <xinput.h>
#include <atomic>
#include <string>
#include <cwchar>
#include <fstream>
#include <filesystem>
#include <vector>
#include <algorithm>
#include <cctype>

#include <cmath>
namespace nx { uint32_t GraphicsLastFrameDraws(); }
namespace nx {
uint32_t g_present_count = 0;
namespace {
HWND window = nullptr;
bool closing = false;
std::atomic<bool> menu_open{false};
std::atomic<int> display_mode{0};
std::atomic<bool> vsync_enabled{true};
std::atomic<int> fps_limit{30};
std::atomic<bool> show_fps{false};
std::atomic<int> res_scale{1};
std::atomic<int> upscaler{0};  // 0 off, 1 FSR 3.1, 2 XeSS
std::atomic<int> up_quality{1};  // 0 native AA, 1 quality, 2 balanced, 3 performance, 4 ultra performance  // internal resolution scale, read by the renderer at startup
std::atomic<int> menu_selection{0};
bool key_down(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }
std::filesystem::path settings_path;
std::atomic<int> g_mouse_dx{0}, g_mouse_dy{0};   // raw mouse motion since the last pad poll (WM_INPUT)
std::atomic<bool> g_pad_connected{false};        // a physical controller answered the last pad poll
std::atomic<bool> g_mouse_captured{false};       // cursor hidden and held in the window for the mouse camera
void LoadInputConfig();
bool MouseCameraWanted();
void LoadSettings() {
  wchar_t exe[MAX_PATH]{};
  DWORD n=GetModuleFileNameW(nullptr,exe,MAX_PATH);
  if(n && n<MAX_PATH) { settings_path=exe; settings_path.replace_extension(L".ini"); }
  if(settings_path.empty()) return;
  std::ifstream in(settings_path); std::string key; int value;
  while(in>>key>>value) {
    if(key=="display") display_mode.store(value==1?1:0);
    else if(key=="vsync") vsync_enabled.store(value!=0);
    else if(key=="fps" && (value==0||value==30||value==60)) fps_limit.store(value);
    else if(key=="showfps") show_fps.store(value!=0);
    else if(key=="resscale" && value>=1 && value<=3) res_scale.store(value);
    else if(key=="upscaler" && value>=0 && value<=2) upscaler.store(value);
    else if(key=="upquality" && value>=0 && value<=4) up_quality.store(value);
  }
}
void SaveSettings() {
  if(settings_path.empty()) return;
  std::ofstream out(settings_path,std::ios::trunc);
  if(out) out<<"display "<<display_mode.load()<<"\nvsync "<<vsync_enabled.load()<<"\nfps "<<fps_limit.load()<<"\nshowfps "<<show_fps.load()<<"\nresscale "<<res_scale.load()<<"\nupscaler "<<upscaler.load()<<"\nupquality "<<up_quality.load()<<"\n";
}
void ApplyWindowMode() {
  if (!window) return;
  int mode = display_mode.load(std::memory_order_relaxed);
  LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
  MONITORINFO mi{sizeof(mi)}; GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi);
  if (mode == 1) {
    SetWindowLongPtrW(window, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    SetWindowPos(window, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
      mi.rcMonitor.right-mi.rcMonitor.left, mi.rcMonitor.bottom-mi.rcMonitor.top, SWP_FRAMECHANGED|SWP_NOOWNERZORDER);
  } else {
    SetWindowLongPtrW(window, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
    RECT rc{0,0,1280,720}; AdjustWindowRect(&rc,WS_OVERLAPPEDWINDOW,FALSE);
    int x=mi.rcWork.left+((mi.rcWork.right-mi.rcWork.left)-(rc.right-rc.left))/2;
    int y=mi.rcWork.top+((mi.rcWork.bottom-mi.rcWork.top)-(rc.bottom-rc.top))/2;
    SetWindowPos(window,HWND_NOTOPMOST,x,y,rc.right-rc.left,rc.bottom-rc.top,SWP_FRAMECHANGED|SWP_NOOWNERZORDER);
  }
}
LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
  if (message == WM_CLOSE) { closing = true; DestroyWindow(hwnd); return 0; }
  if (message == WM_DESTROY) { closing = true; return 0; }
  if (message == WM_INPUT) {
    RAWINPUT ri; UINT size = sizeof ri;
    if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
        ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
      g_mouse_dx.fetch_add(ri.data.mouse.lLastX); g_mouse_dy.fetch_add(ri.data.mouse.lLastY);
    }
  }
  if (message == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && g_mouse_captured.load()) { SetCursor(nullptr); return TRUE; }
  return DefWindowProcW(hwnd, message, wp, lp);
}
}
bool WindowInit() {
  if (GetEnvironmentVariableW(L"NX_60FPS", nullptr, 0)) fps_limit.store(60);
  LoadSettings();
  LoadInputConfig();
  if (GetEnvironmentVariableW(L"NX_MENUTEST", nullptr, 0)) { menu_open.store(true); show_fps.store(true); }  // test aid (not saved)
  WNDCLASSW wc{}; wc.lpfnWndProc = WindowProc; wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"Fable3Native"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  RECT rect{0, 0, 1280, 720}; AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  window = CreateWindowW(wc.lpszClassName, L"Fable III — Native", WS_OVERLAPPEDWINDOW,
      CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
      nullptr, nullptr, wc.hInstance, nullptr);
  if (!window) return false;
  if (!GetEnvironmentVariableW(L"NX_HEADLESS", nullptr, 0)) ShowWindow(window, SW_SHOW);
  Log("nx: native window created 1280x720");
  RAWINPUTDEVICE rid{0x01, 0x02, 0, window};   // generic desktop / mouse: motion for the mouse camera
  RegisterRawInputDevices(&rid, 1, sizeof rid);
  return true;
}
wchar_t status_text[128] = {};
void WindowSetStatus(const wchar_t* text) {
  wcsncpy_s(status_text, text ? text : L"", _TRUNCATE);
  if (window) SetWindowTextW(window, text ? (std::wstring(L"Fable III \x2014 Native  |  ") + text).c_str() : L"Fable III \x2014 Native");
}
bool WindowPump() {
  static int applied_window_mode = -1;
  int want_mode=display_mode.load();
  if(want_mode!=applied_window_mode) {
    ApplyWindowMode(); applied_window_mode=want_mode;
  }
  if (window && GetForegroundWindow() == window) {
    static bool f2_prev = false, up_prev = false, down_prev = false, left_prev = false, right_prev = false,
                enter_prev = false, esc_prev = false, mouse_prev = false;
    bool f2 = key_down(VK_F2), up = key_down(VK_UP), down = key_down(VK_DOWN);
    bool left = key_down(VK_LEFT), right = key_down(VK_RIGHT), enter = key_down(VK_RETURN), esc = key_down(VK_ESCAPE);
    if (f2 && !f2_prev) menu_open.store(!menu_open.load());
    // The menu itself (mouse) is drawn and handled by the ImGui overlay (src/gpu/video_menu.cpp); F2 / Esc here.
    if (menu_open.load() && esc && !esc_prev) menu_open.store(false);
    f2_prev = f2; up_prev = up; down_prev = down; left_prev = left; right_prev = right; enter_prev = enter; esc_prev = esc;
  }
  {  // mouse camera: hide the cursor and keep it in the window while playing (not in the F2 menu or another window)
    bool want = window && GetForegroundWindow() == window && !menu_open.load() && MouseCameraWanted();
    if (want != g_mouse_captured.load()) {
      g_mouse_captured.store(want);
      if (want) { RECT rc; GetClientRect(window, &rc); POINT c{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
                  ClientToScreen(window, &c); RECT clip{c.x - 1, c.y - 1, c.x + 1, c.y + 1}; ClipCursor(&clip); SetCursor(nullptr); }
      else { ClipCursor(nullptr); SetCursor(LoadCursor(nullptr, IDC_ARROW)); }
    }
  }
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message); DispatchMessageW(&message);
  }
  return !closing;
}
bool WindowMenuOpen() { return menu_open.load(std::memory_order_relaxed); }
int WindowMenuSelection() { return menu_selection.load(std::memory_order_relaxed); }
int WindowDisplayMode() { return display_mode.load(std::memory_order_relaxed); }
void WindowSetDisplayMode(int mode) { display_mode.store(mode<0?0:(mode>1?1:mode),std::memory_order_relaxed); SaveSettings(); }
void WindowSetVsync(bool on) { vsync_enabled.store(on); SaveSettings(); }
void WindowSetFpsLimit(int fps) { fps_limit.store(fps==30||fps==60?fps:0); SaveSettings(); }
int WindowUpQuality() { return up_quality.load(std::memory_order_relaxed); }
void WindowSetUpQuality(int q) { up_quality.store(q<0?0:(q>4?4:q)); SaveSettings(); }
int WindowUpscaler() { return upscaler.load(std::memory_order_relaxed); }
void WindowSetUpscaler(int u) { upscaler.store(u<0?0:(u>2?2:u)); SaveSettings(); }
int WindowResScale() { return res_scale.load(std::memory_order_relaxed); }
void WindowSetResScale(int s) { res_scale.store(s<1?1:(s>3?3:s)); SaveSettings(); }
bool WindowShowFps() { return show_fps.load(std::memory_order_relaxed); }
void WindowSetShowFps(bool on) { show_fps.store(on); SaveSettings(); }
void WindowCloseMenu() { menu_open.store(false); }
bool WindowVsyncEnabled() { return vsync_enabled.load(std::memory_order_relaxed); }
int WindowFpsLimit() { return fps_limit.load(std::memory_order_relaxed); }
void WindowOutputSize(uint32_t& width, uint32_t& height) {
  if (display_mode.load(std::memory_order_relaxed)==1 && window) {
    MONITORINFO mi{sizeof(mi)};
    if(GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&mi)) {
      width=(uint32_t)(mi.rcMonitor.right-mi.rcMonitor.left);
      height=(uint32_t)(mi.rcMonitor.bottom-mi.rcMonitor.top);
      return;
    }
  }
  width=1280; height=720;
}
void* WindowHandle() { return window; }
bool WindowInput(uint16_t& buttons, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry,
                 uint8_t& lt, uint8_t& rt) {
  static bool autopress = GetEnvironmentVariableW(L"NX_AUTOPRESS", nullptr, 0) != 0;
  if (autopress) {  // test aid: tap A/Start every few seconds
    ULONGLONG t = GetTickCount64() / 1000;
    static bool hold = GetEnvironmentVariableW(L"NX_AUTOHOLD", nullptr, 0) != 0;  // skipping needs a long hold
    buttons = (hold ? (t % 7 != 6) : (t % 4 == 0)) ? (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_START) : 0;
    lx = ly = rx = ry = 0; lt = rt = 0;
    return true;
  }
  static bool autoplay = GetEnvironmentVariableW(L"NX_AUTOPLAY", nullptr, 0) != 0;
  if (autoplay) {  // test aid: A through the menus until the world renders, then walk + turn the camera (never Start)
    static ULONGLONG t0 = GetTickCount64(), world_since = 0; static bool in_world = false; static int last_logged = -1;
    ULONGLONG now = GetTickCount64(); uint32_t draws = GraphicsLastFrameDraws();
    if (!in_world) {
      if (draws >= 900) { if (!world_since) world_since = now; if (now - world_since > 4000) { in_world = true; Log("nx: AUTOPLAY world reached at %.1f s (draws/f %u)", (now - t0) / 1000.0, draws); } }
      else world_since = 0;
    }
    buttons = 0; lx = ly = rx = ry = 0; lt = rt = 0;
    if (!in_world) {
      ULONGLONG ms = now - t0;
      if (ms > 6000 && draws < 900 && !world_since && ms % 2500 < 150) buttons = ((ms / 2500) & 1) ? XINPUT_GAMEPAD_START : XINPUT_GAMEPAD_A;   // title (Start) / Continue (A)
    } else {
      ULONGLONG ms = now - world_since; ULONGLONG c = ms % 24000;   // 24 s cycle: forward, curve, turn around, forward
      ly = 32767;
      if (c < 9000) rx = (int16_t)(sin(ms / 1500.0) * 9000);
      else if (c < 11000) rx = 32767;                    // camera swing right
      else if (c < 19000) { lx = 12000; rx = (int16_t)(sin(ms / 1100.0) * 7000); }
      else if (c < 21500) rx = -32767;                   // camera swing left
      int sec = (int)(ms / 1000); if (sec / 30 != last_logged) { last_logged = sec / 30; Log("nx: AUTOPLAY walking %d s", sec); }
    }
    return true;
  }
  buttons = 0; lx = ly = rx = ry = 0; lt = rt = 0;
  WindowKeyboardMerge(buttons, lx, ly, rx, ry, lt, rt, false);
  return true;
}

// ---- Keyboard and mouse as a controller -------------------------------------------------------------------------
// fable3_input.ini next to the exe (written by Fable3Launcher): "mnk 0|1", "mouse_camera 0|1", "sensitivity <x>",
// then "<input> <keys>" per controller input with comma-separated launcher key names ("E,Space", "LMB", "None").
// mnk 1 merges the keyboard with a connected controller; with no controller the keyboard always works.
namespace {
enum Bind { kLsUp, kLsDown, kLsLeft, kLsRight, kA, kB, kX, kY, kLt, kRt, kLb, kRb, kRsUp, kRsDown, kRsLeft, kRsRight,
            kLsPress, kRsPress, kDUp, kDDown, kDLeft, kDRight, kBack, kStart, kBindCount };
const char* const kBindNames[kBindCount] = {"lstick_up", "lstick_down", "lstick_left", "lstick_right", "a", "b", "x", "y",
    "left_trigger", "right_trigger", "left_shoulder", "right_shoulder", "rstick_up", "rstick_down", "rstick_left",
    "rstick_right", "lstick_press", "rstick_press", "dpad_up", "dpad_down", "dpad_left", "dpad_right", "back", "start"};
const char* const kBindDefaults[kBindCount] = {"W", "S", "A", "D", "E,Space", "Q,Backspace", "LMB", "RMB", "R", "Shift",
    "Z", "C", "Up", "Down", "Left", "Right", "V", "MMB", "1", "3", "4", "2", "Tab", "Escape,Return"};
struct InputCfg { bool mnk = false, mouse_cam = true; float sens = 1.0f; std::vector<int> keys[kBindCount]; };
InputCfg g_input;
int KeyCode(std::string n) {
  for (auto& c : n) c = (char)tolower((unsigned char)c);
  if (n.size() == 1 && ((n[0] >= 'a' && n[0] <= 'z') || (n[0] >= '0' && n[0] <= '9'))) return toupper(n[0]);
  if (n.size() >= 2 && n[0] == 'f' && isdigit((unsigned char)n[1])) { int f = atoi(n.c_str() + 1); if (f >= 1 && f <= 24) return VK_F1 + f - 1; }
  if (n.rfind("numpad", 0) == 0 && n.size() == 7 && isdigit((unsigned char)n[6])) return VK_NUMPAD0 + (n[6] - '0');
  static const struct { const char* name; int vk; } names[] = {
      {"lmb", VK_LBUTTON}, {"rmb", VK_RBUTTON}, {"mmb", VK_MBUTTON}, {"mouse4", VK_XBUTTON1}, {"mouse5", VK_XBUTTON2},
      {"backtick", VK_OEM_3}, {"minus", VK_OEM_MINUS}, {"plus", VK_OEM_PLUS}, {"comma", VK_OEM_COMMA},
      {"period", VK_OEM_PERIOD}, {"semicolon", VK_OEM_1}, {"slash", VK_OEM_2}, {"backslash", VK_OEM_5},
      {"lbracket", VK_OEM_4}, {"rbracket", VK_OEM_6}, {"quote", VK_OEM_7}, {"return", VK_RETURN}, {"enter", VK_RETURN},
      {"space", VK_SPACE}, {"tab", VK_TAB}, {"backspace", VK_BACK}, {"delete", VK_DELETE}, {"insert", VK_INSERT},
      {"home", VK_HOME}, {"end", VK_END}, {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"left", VK_LEFT},
      {"right", VK_RIGHT}, {"up", VK_UP}, {"down", VK_DOWN}, {"shift", VK_SHIFT}, {"control", VK_CONTROL},
      {"ctrl", VK_CONTROL}, {"alt", VK_MENU}, {"numpadplus", VK_ADD}, {"numpadminus", VK_SUBTRACT},
      {"numpadstar", VK_MULTIPLY}, {"numpadslash", VK_DIVIDE}, {"capslock", VK_CAPITAL}, {"pause", VK_PAUSE},
      {"escape", VK_ESCAPE}, {"esc", VK_ESCAPE}};
  for (auto& e : names) if (n == e.name) return e.vk;
  return 0;
}
void ParseKeys(const std::string& list, std::vector<int>& out) {
  out.clear(); size_t p = 0;
  while (p <= list.size()) {
    size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
    std::string k = list.substr(p, q - p);
    while (!k.empty() && isspace((unsigned char)k.back())) k.pop_back();
    while (!k.empty() && isspace((unsigned char)k.front())) k.erase(0, 1);
    if (int vk = k.empty() ? 0 : KeyCode(k)) out.push_back(vk);
    p = q + 1;
  }
}
void LoadInputConfig() {
  for (int i = 0; i < kBindCount; ++i) ParseKeys(kBindDefaults[i], g_input.keys[i]);
  if (settings_path.empty()) return;
  std::filesystem::path p = settings_path.parent_path() / L"fable3_input.ini";
  std::ifstream in(p); std::string line; int binds = 0;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t sp = line.find(' '); if (sp == std::string::npos) continue;
    std::string k = line.substr(0, sp), v = line.substr(sp + 1);
    if (k == "mnk") g_input.mnk = v == "1";
    else if (k == "mouse_camera") g_input.mouse_cam = v == "1";
    else if (k == "sensitivity") { float s = (float)atof(v.c_str()); if (s > 0.05f && s < 10.f) g_input.sens = s; }
    else for (int i = 0; i < kBindCount; ++i) if (k == kBindNames[i]) { ParseKeys(v, g_input.keys[i]); ++binds; }
  }
  Log("nx: input: keyboard+mouse %s, mouse camera %s, sensitivity %.2f, %d binds from fable3_input.ini",
      g_input.mnk ? "on" : "off (only without a controller)", g_input.mouse_cam ? "on" : "off", g_input.sens, binds);
}
bool MouseCameraWanted() {   // the keyboard/mouse pad is in use: on in the launcher, or no controller connected
  if (!g_input.mouse_cam) return false;
  if (g_input.mnk) return true;
  return !g_pad_connected.load();
}
int16_t StickFromMouse(float v) {   // v: mouse counts/s * sensitivity -> stick past the game's dead zone
  const float full = 1500.f, dead = 7000.f;
  float a = std::fabs(v) / full; if (a < 0.002f) return 0;
  float s = dead + std::min(a, 1.f) * (32767.f - dead);
  return (int16_t)(v < 0 ? -s : s);
}
}  // namespace

void WindowKeyboardMerge(uint16_t& buttons, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry, uint8_t& lt, uint8_t& rt,
                         bool pad_connected) {
  static ULONGLONG last_poll = GetTickCount64();
  ULONGLONG now = GetTickCount64(); float dt = std::max(1ull, now - last_poll) / 1000.f; last_poll = now;
  int mdx = g_mouse_dx.exchange(0), mdy = g_mouse_dy.exchange(0);
  g_pad_connected.store(pad_connected);
  if (pad_connected && !g_input.mnk) return;
  if (!window || GetForegroundWindow() != window || menu_open.load(std::memory_order_relaxed)) return;
  auto down = [](const std::vector<int>& ks) { for (int k : ks) if (GetAsyncKeyState(k) & 0x8000) return true; return false; };
  static const uint16_t kButtons[kBindCount] = {0, 0, 0, 0, XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X,
      XINPUT_GAMEPAD_Y, 0, 0, XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, 0, 0, 0, 0,
      XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN,
      XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START};
  bool st[kBindCount];
  for (int i = 0; i < kBindCount; ++i) { st[i] = down(g_input.keys[i]); if (st[i]) buttons |= kButtons[i]; }
  if (st[kLt]) lt = 255;
  if (st[kRt]) rt = 255;
  auto axis = [](bool neg, bool pos, int16_t& v) { if (neg != pos) v = pos ? 32767 : -32767; };
  axis(st[kLsLeft], st[kLsRight], lx); axis(st[kLsDown], st[kLsUp], ly);
  axis(st[kRsLeft], st[kRsRight], rx); axis(st[kRsDown], st[kRsUp], ry);
  if (g_input.mouse_cam && (mdx || mdy || g_mouse_captured.load())) {
    // Smoothed mouse speed (counts per second) to the right stick; mouse down looks down.
    static float sx = 0, sy = 0; const float k = std::min(1.f, dt * 30.f);
    sx += (mdx / dt - sx) * k; sy += (mdy / dt - sy) * k;
    int16_t mx = StickFromMouse(sx * g_input.sens), my = StickFromMouse(-sy * g_input.sens);
    if (mx) rx = mx;
    if (my) ry = my;
  }
}
}
