// In-game video menu (F2) and FPS counter: port of the ReXGlue fork's ui/overlay/video_menu.cpp (the REX build's menu):
// the Fable III launcher's palette (ink, parchment, antique gold), Palatino serif headings, gold hairline frames, pill
// chips and on/off switches, drawn with Dear ImGui (src/imgui, D3D11 backend) straight into the backbuffer before
// Present. Items are the ones the native build has: fullscreen, FPS counter, frame-rate limit, VSync.
#include "../imgui/imgui.h"
#include "../imgui/imgui_impl_dx11.h"
#include "../runtime/window.h"
#include <windows.h>
#include <d3d11.h>
#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <filesystem>
#include <string>

namespace nx {
namespace {

// ---- Palette (launcher App.xaml) -------------------------------------------
constexpr ImU32 kInk = IM_COL32(0x0F, 0x0C, 0x09, 0xF5);
constexpr ImU32 kInkTop = IM_COL32(0x1E, 0x17, 0x11, 0xF5);
constexpr ImU32 kInkBottom = IM_COL32(0x08, 0x06, 0x05, 0xF5);
constexpr ImU32 kGold = IM_COL32(0xD4, 0xAF, 0x5A, 0xFF);
constexpr ImU32 kGoldLight = IM_COL32(0xF3, 0xDF, 0xA2, 0xFF);
constexpr ImU32 kGoldDeep = IM_COL32(0x9C, 0x7A, 0x32, 0xFF);
constexpr ImU32 kGoldLine = IM_COL32(0xD4, 0xAF, 0x5A, 0x55);
constexpr ImU32 kGoldFaint = IM_COL32(0xD4, 0xAF, 0x5A, 0x22);
constexpr ImU32 kParchment = IM_COL32(0xED, 0xE3, 0xCF, 0xFF);
constexpr ImU32 kMuted = IM_COL32(0xA8, 0x9A, 0x84, 0xFF);
constexpr ImU32 kFooter = IM_COL32(0x6F, 0x64, 0x53, 0xFF);
constexpr ImU32 kDarkText = IM_COL32(0x1A, 0x12, 0x08, 0xFF);
constexpr ImU32 kTrack = IM_COL32(0x2B, 0x24, 0x1B, 0xFF);

struct MenuFonts { ImFont* title = nullptr; ImFont* eyebrow = nullptr; ImFont* body = nullptr; ImFont* note = nullptr; };
MenuFonts g_fonts;

// Design sizes for a 1080p screen; everything is multiplied by g_s = screen height / 1080.
constexpr float kTitleSize = 32.0f, kEyebrowSize = 18.0f, kBodySize = 20.0f, kSmallSize = 16.0f;
float g_s = 1.0f;
inline float S(float v) { return v * g_s; }

ImFont* LoadFont(ImFontAtlas* atlas, const char* file, float size) {
  std::filesystem::path path = std::filesystem::path("C:\\Windows\\Fonts") / file;
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return nullptr;
  ImFontConfig config; config.OversampleH = 2; config.OversampleV = 1;
  return atlas->AddFontFromFileTTF(path.string().c_str(), size, &config);
}
float FontSize(float design_size) { return design_size * g_s; }
ImVec2 TextSize(ImFont* font, float size, const char* text) { ImFont* f = font ? font : ImGui::GetFont(); return f->CalcTextSizeA(size, FLT_MAX, 0.0f, text); }
void DrawText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color, const char* text) { dl->AddText(font ? font : ImGui::GetFont(), size, pos, color, text); }
std::string Spaced(const char* text) {  // small spaced capitals, as the launcher's "Eyebrow" style
  std::string out;
  for (const char* c = text; *c; ++c) { out += *c; if (c[1] && static_cast<unsigned char>(*c) < 0x80) out += ' '; }
  return out;
}

// ---- Widgets ---------------------------------------------------------------
constexpr float kContentWidth = 560.0f;

void Eyebrow(const char* text) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImVec2 pos = ImGui::GetCursorScreenPos();
  std::string spaced = Spaced(text);
  float size = FontSize(kEyebrowSize);
  DrawText(dl, g_fonts.eyebrow, size, pos, kGold, spaced.c_str());
  ImGui::Dummy(ImVec2(S(kContentWidth), size + S(10.0f)));
}
void Description(const char* text, ImU32 color = kMuted) {
  ImGui::PushFont(g_fonts.note, FontSize(kSmallSize));
  ImGui::PushStyleColor(ImGuiCol_Text, color);
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(kContentWidth));
  ImGui::TextUnformatted(text);
  ImGui::PopTextWrapPos();
  ImGui::PopStyleColor();
  ImGui::PopFont();
}
void Divider() {
  ImGui::Dummy(ImVec2(0, S(14.0f)));
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImVec2 p = ImGui::GetCursorScreenPos();
  dl->AddLine(p, ImVec2(p.x + S(kContentWidth), p.y), kGoldFaint, 1.0f);
  ImGui::Dummy(ImVec2(0, S(16.0f)));
}
// On/off switch with a label and a description, like the launcher's "Switch".
bool Switch(const char* id, const char* label, const char* description, bool* value) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImVec2 pos = ImGui::GetCursorScreenPos();
  float body = FontSize(kBodySize), note_size = FontSize(kSmallSize);
  float height = body + note_size + S(6.0f);
  bool pressed = ImGui::InvisibleButton(id, ImVec2(S(kContentWidth), height));
  bool hovered = ImGui::IsItemHovered();
  if (pressed) *value = !*value;
  DrawText(dl, g_fonts.body, body, pos, kParchment, label);
  DrawText(dl, g_fonts.note, note_size, ImVec2(pos.x, pos.y + body + S(4.0f)), kMuted, description);
  ImVec2 track_min(pos.x + S(kContentWidth) - S(44.0f), pos.y + (height - S(22.0f)) * 0.5f);
  ImVec2 track_max(track_min.x + S(44.0f), track_min.y + S(22.0f));
  if (*value) {
    dl->AddRectFilledMultiColor(ImVec2(track_min.x + 6, track_min.y), ImVec2(track_max.x - 6, track_max.y), kGoldLight, kGoldLight, kGoldDeep, kGoldDeep);
    dl->AddRectFilled(track_min, track_max, kGold, S(11.0f));
    dl->AddCircleFilled(ImVec2(track_max.x - S(11.0f), track_min.y + S(11.0f)), S(8.0f), kDarkText, 24);
  } else {
    dl->AddRectFilled(track_min, track_max, kTrack, S(11.0f));
    dl->AddCircleFilled(ImVec2(track_min.x + S(11.0f), track_min.y + S(11.0f)), S(8.0f), kMuted, 24);
  }
  dl->AddRect(track_min, track_max, hovered ? kGold : kGoldLine, S(11.0f), 0, 1.0f);
  return pressed;
}
// Pill-shaped choice, like the launcher's "Chip". Returns true when clicked.
bool Chip(const char* label, bool selected) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  float size = FontSize(kBodySize) - S(2.0f);
  ImVec2 text = TextSize(g_fonts.body, size, label);
  ImVec2 box(text.x + S(32.0f), text.y + S(12.0f));
  ImVec2 pos = ImGui::GetCursorScreenPos();
  ImGui::PushID(label);
  bool pressed = ImGui::InvisibleButton("##chip", box);
  ImGui::PopID();
  bool hovered = ImGui::IsItemHovered();
  ImVec2 max(pos.x + box.x, pos.y + box.y);
  float rounding = box.y * 0.5f;
  if (selected) {
    dl->AddRectFilled(pos, max, kGold, rounding);
    dl->AddRectFilled(ImVec2(pos.x + 2, pos.y + 1), ImVec2(max.x - 2, pos.y + box.y * 0.45f), IM_COL32(0xF3, 0xDF, 0xA2, 0x60), rounding);
  } else if (hovered) {
    dl->AddRectFilled(pos, max, kGoldFaint, rounding);
  }
  dl->AddRect(pos, max, selected || hovered ? kGold : kGoldLine, rounding, 0, 1.0f);
  DrawText(dl, g_fonts.body, size, ImVec2(pos.x + S(16.0f), pos.y + S(6.0f)), selected ? kDarkText : (hovered ? kParchment : kMuted), label);
  ImGui::SameLine(0.0f, S(10.0f));
  return pressed && !selected;
}
void EndChips() { ImGui::NewLine(); }
// The launcher's crown emblem (App.xaml CrownGeometry, 36x37 units).
void Crown(ImDrawList* dl, ImVec2 origin, float scale, ImU32 color) {
  const ImVec2 points[] = {{3, 30}, {1, 10}, {10.5f, 18}, {18, 4}, {25.5f, 18}, {35, 10}, {33, 30}};
  ImVec2 p[7];
  for (int i = 0; i < 7; ++i) p[i] = ImVec2(origin.x + points[i].x * scale, origin.y + points[i].y * scale);
  dl->AddConcavePolyFilled(p, 7, color);
  dl->AddRectFilled(ImVec2(origin.x + 3 * scale, origin.y + 33 * scale), ImVec2(origin.x + 33 * scale, origin.y + 37 * scale), color);
}

void DrawMenu(const ImVec2 screen) {
  // Full-screen layout: an ink panel on the left that fades out to the right, so the game stays visible.
  g_s = std::clamp(screen.y / 1080.0f, 0.7f, 2.0f);
  const float left = S(72.0f);
  const float column = left + S(kContentWidth) + S(56.0f);
  const float fade = std::max(S(240.0f), screen.x * 0.22f);
  const float content_height = S(520.0f);
  const float top = std::max(S(56.0f), (screen.y - content_height) * 0.5f);
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(screen, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(left, top));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(10.0f), S(8.0f)));
  bool open = ImGui::Begin("##nx_video_menu", nullptr,
                           ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
  ImGui::PopStyleVar(3);
  if (!open) { ImGui::End(); return; }

  // ---- Backdrop: ink column + fade, candle glow, screen-wide hairline frame --
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImU32 veil = IM_COL32(0x0F, 0x0C, 0x09, 0x30);
  dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(column, screen.y), kInkTop, kInk, kInk, kInkBottom);
  dl->AddRectFilledMultiColor(ImVec2(column, 0), ImVec2(column + fade, screen.y), kInk, veil, veil, kInk);
  dl->AddRectFilled(ImVec2(column + fade, 0), screen, veil);
  dl->PushClipRect(ImVec2(0, 0), ImVec2(column, screen.y), true);
  for (int i = 0; i < 6; ++i) dl->AddCircleFilled(ImVec2(0.0f, 0.0f), S(420.0f) - i * S(60.0f), IM_COL32(0xD4, 0xAF, 0x5A, 0x06), 64);
  Crown(dl, ImVec2(column - S(230.0f), screen.y - S(210.0f)), S(7.0f), IM_COL32(0xD4, 0xAF, 0x5A, 0x0C));
  dl->PopClipRect();
  dl->AddRect(ImVec2(10, 10), ImVec2(screen.x - 10, screen.y - 10), kGoldLine, 0.0f, 0, 1.0f);
  dl->AddRect(ImVec2(14, 14), ImVec2(screen.x - 14, screen.y - 14), kGoldFaint, 0.0f, 0, 1.0f);
  {
    float mid = screen.y * 0.5f;  // vertical gold hairline that fades towards the top and bottom
    dl->AddRectFilledMultiColor(ImVec2(column - 1.0f, 40), ImVec2(column, mid), IM_COL32(0xD4, 0xAF, 0x5A, 0x00), IM_COL32(0xD4, 0xAF, 0x5A, 0x00), kGoldLine, kGoldLine);
    dl->AddRectFilledMultiColor(ImVec2(column - 1.0f, mid), ImVec2(column, screen.y - 40), kGoldLine, kGoldLine, IM_COL32(0xD4, 0xAF, 0x5A, 0x00), IM_COL32(0xD4, 0xAF, 0x5A, 0x00));
  }
  {
    const char* caption = "Changes apply instantly";
    float note_size = FontSize(kSmallSize);
    ImVec2 cs = TextSize(g_fonts.note, note_size, caption);
    DrawText(dl, g_fonts.note, note_size, ImVec2(screen.x - cs.x - S(36.0f), screen.y - cs.y - S(34.0f)), IM_COL32(0xED, 0xE3, 0xCF, 0xAA), caption);
  }

  // ---- Header ----------------------------------------------------------------
  {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float title = FontSize(kTitleSize);
    Crown(dl, ImVec2(pos.x, pos.y + S(3.0f)), S(0.72f), kGold);
    DrawText(dl, g_fonts.title, title, ImVec2(pos.x + S(38.0f), pos.y - S(2.0f)), kGold, "FABLE III");
    ImVec2 ts = TextSize(g_fonts.title, title, "FABLE III");
    float eyebrow = FontSize(kEyebrowSize);
    DrawText(dl, g_fonts.eyebrow, eyebrow - S(2.0f), ImVec2(pos.x + S(48.0f) + ts.x, pos.y + S(9.0f)), kMuted, Spaced("VIDEO").c_str());
    const char* hint = "F2  \xC2\xB7  close";
    float note_size = FontSize(kSmallSize);
    ImVec2 hs = TextSize(g_fonts.note, note_size, hint);
    DrawText(dl, g_fonts.note, note_size, ImVec2(pos.x + S(kContentWidth) - hs.x, pos.y + S(9.0f)), kFooter, hint);
    ImGui::Dummy(ImVec2(S(kContentWidth), title + S(8.0f)));
    ImVec2 line = ImGui::GetCursorScreenPos();
    dl->AddRectFilledMultiColor(line, ImVec2(line.x + S(kContentWidth), line.y + 1.0f), kGold, IM_COL32(0xD4, 0xAF, 0x5A, 0x00), IM_COL32(0xD4, 0xAF, 0x5A, 0x00), kGold);
    ImGui::Dummy(ImVec2(0, S(18.0f)));
  }

  // ---- Display ---------------------------------------------------------------
  Eyebrow("DISPLAY");
  bool fullscreen = WindowDisplayMode() == 1;
  if (Switch("##fullscreen", "Fullscreen", "When off, the game runs in a window.", &fullscreen)) WindowSetDisplayMode(fullscreen ? 1 : 0);
  bool show_fps = WindowShowFps();
  if (Switch("##showfps", "Show FPS", "Counter in the top right corner, also in fullscreen.", &show_fps)) WindowSetShowFps(show_fps);

  // ---- Frame rate --------------------------------------------------------------
  Divider();
  Eyebrow("FRAME RATE");
  int limit = WindowFpsLimit();
  struct Opt { int value; const char* label; const char* description; };
  static const Opt kLimits[] = {
      {30, "30 FPS", "The original Xbox 360 frame rate."},
      {60, "60 FPS", "Twice the original frame rate; game speed is unchanged."},
      {0, "Unlimited", "No frame cap: the game presents as fast as it runs (VSync below applies)."},
  };
  const Opt* current = &kLimits[0];
  for (const auto& o : kLimits) {
    if (limit == o.value) current = &o;
    if (Chip(o.label, limit == o.value)) { WindowSetFpsLimit(o.value); limit = o.value; current = &o; }
  }
  EndChips();
  ImGui::Dummy(ImVec2(0, S(2.0f)));
  Description(current->description);
  ImGui::Dummy(ImVec2(0, S(10.0f)));
  bool vsync = WindowVsyncEnabled();
  if (Switch("##vsync", "VSync", "Waits for the display refresh (no tearing). Used with Unlimited.", &vsync)) WindowSetVsync(vsync);

  // ---- Internal resolution -------------------------------------------------------
  Divider();
  Eyebrow("RESOLUTION");
  {
    int rs = WindowResScale();
    static const Opt kScales[] = {
        {1, "1x  720p", "The original Xbox 360 resolution."},
        {2, "2x  1440p", "Four times the pixels: sharper edges and textures. With an upscaler, only the 3D scene renders lower."},
        {3, "3x  2160p", "4K (nine times the pixels). Heavy on the GPU; pair it with an upscaler."},
    };
    const Opt* cur = &kScales[0];
    for (const auto& o : kScales) {
      if (rs == o.value) cur = &o;
      if (Chip(o.label, rs == o.value)) { WindowSetResScale(o.value); rs = o.value; cur = &o; }
    }
    EndChips();
    ImGui::Dummy(ImVec2(0, S(2.0f)));
    Description(cur->description);
  }

  // ---- Upscaler ------------------------------------------------------------------
  Divider();
  Eyebrow("UPSCALER");
  {
    int up = WindowUpscaler();
    static const Opt kUps[] = {
        {0, "Off", "The scene renders at the resolution above."},
        {1, "FSR 3.1", "AMD FidelityFX: the 3D scene renders lower and is reconstructed temporally. Menus and HUD stay at full resolution."},
        {2, "XeSS", "Intel XeSS (runs on any recent GPU): same idea as FSR, often cleaner on fine detail."},
    };
    const Opt* cur = &kUps[0];
    for (const auto& o : kUps) {
      if (up == o.value) cur = &o;
      if (Chip(o.label, up == o.value)) { WindowSetUpscaler(o.value); up = o.value; cur = &o; }
    }
    EndChips();
    ImGui::Dummy(ImVec2(0, S(2.0f)));
    Description(cur->description);
    if (up != 0) {
      ImGui::Dummy(ImVec2(0, S(8.0f)));
      int q = WindowUpQuality();
      static const Opt kQ[] = {
          {0, "Native AA", "Scene at full resolution, temporal anti-aliasing only."},
          {1, "Quality", "Scene at 1/1.5 of the resolution (960p for 1440p)."},
          {2, "Balanced", "Scene at 1/1.7 of the resolution (847p for 1440p)."},
          {3, "Performance", "Scene at 1/2 of the resolution (720p for 1440p)."},
          {4, "Ultra Perf.", "Scene at 1/3 of the resolution (480p for 1440p)."},
      };
      const Opt* cq = &kQ[1];
      for (const auto& o : kQ) {
        if (q == o.value) cq = &o;
        if (Chip(o.label, q == o.value)) { WindowSetUpQuality(o.value); q = o.value; cq = &o; }
      }
      EndChips();
      ImGui::Dummy(ImVec2(0, S(2.0f)));
      Description(cq->description);
    }
  }

  // ---- Footer ------------------------------------------------------------------
  ImGui::Dummy(ImVec2(0, S(14.0f)));
  Description("Changes are saved automatically.", kFooter);
  ImGui::End();
}

void DrawFpsCounter(const ImVec2 screen, double fps, double frame_ms) {
  g_s = std::clamp(screen.y / 1080.0f, 0.7f, 2.0f);
  char number[16]; std::snprintf(number, sizeof number, "%.0f", fps);
  char ms[24]; std::snprintf(ms, sizeof ms, "%.1f ms", frame_ms);
  float big = S(26.0f), small_size = S(13.0f);
  ImFont* serif = g_fonts.title ? g_fonts.title : ImGui::GetFont();
  ImFont* sans = g_fonts.note ? g_fonts.note : ImGui::GetFont();
  ImVec2 number_size = serif->CalcTextSizeA(big, FLT_MAX, 0.0f, number);
  ImVec2 label_size = sans->CalcTextSizeA(small_size, FLT_MAX, 0.0f, "FPS");
  ImVec2 ms_size = sans->CalcTextSizeA(small_size, FLT_MAX, 0.0f, ms);
  float pad_x = S(14.0f), pad_y = S(8.0f), gap = S(7.0f);
  float right_w = std::max(label_size.x, ms_size.x);
  ImVec2 box(pad_x * 2 + number_size.x + gap + right_w, pad_y * 2 + number_size.y);
  ImVec2 pos(screen.x - box.x - S(18.0f), S(18.0f));
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImVec2 end(pos.x + box.x, pos.y + box.y);
  float rounding = S(6.0f);
  dl->AddRectFilled(pos, end, IM_COL32(0x0F, 0x0C, 0x09, 0xC8), rounding);
  dl->AddRect(pos, end, kGoldLine, rounding, 0, 1.0f);
  // Gold when at full speed, parchment while dipping, deep gold when slow.
  int lim = WindowFpsLimit(); double full = lim ? lim * 0.95 : 57.0;
  ImU32 color = fps >= full ? kGoldLight : (fps >= full * 0.79 ? kParchment : kGoldDeep);
  DrawText(dl, serif, big, ImVec2(pos.x + pad_x, pos.y + pad_y), color, number);
  float rx = pos.x + pad_x + number_size.x + gap, mid = pos.y + box.y * 0.5f;
  DrawText(dl, sans, small_size, ImVec2(rx, mid - label_size.y), kGold, "FPS");
  DrawText(dl, sans, small_size, ImVec2(rx, mid), kMuted, ms);
}

bool g_init = false;
ID3D11Device* g_dev = nullptr;
}  // namespace

// Called on the GPU thread with the final frame in the backbuffer, just before Present. Builds an ImGui frame only
// while the menu is open or the FPS counter is on. present_count: frames presented so far.
void VideoMenuRender(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11RenderTargetView* target, uint32_t width,
                     uint32_t height, uint32_t present_count) {
  // FPS sampled every 0.5 s (presents / time) - kept running while hidden so it is ready when switched on.
  static LARGE_INTEGER qf = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
  static int64_t s_t = 0; static uint32_t s_n = 0; static double fps = 0, frame_ms = 0;
  LARGE_INTEGER now; QueryPerformanceCounter(&now);
  if (!s_t) { s_t = now.QuadPart; s_n = present_count; }
  double el = double(now.QuadPart - s_t) / qf.QuadPart;
  if (el >= 0.5) { uint32_t n = present_count - s_n; fps = n / el; frame_ms = n ? el * 1000.0 / n : 0.0; s_t = now.QuadPart; s_n = present_count; }

  bool menu = WindowMenuOpen(), counter = WindowShowFps();
  if ((!menu && !counter) || !target || !width || !height) return;
  if (!g_init || g_dev != device) {
    if (g_init) { ImGui_ImplDX11_Shutdown(); ImGui::DestroyContext(); }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    g_fonts.title = LoadFont(io.Fonts, "palab.ttf", kTitleSize);
    g_fonts.eyebrow = LoadFont(io.Fonts, "pala.ttf", kEyebrowSize);
    g_fonts.body = LoadFont(io.Fonts, "segoeui.ttf", kBodySize);
    g_fonts.note = LoadFont(io.Fonts, "segoeui.ttf", kSmallSize);
    if (!g_fonts.body) io.Fonts->AddFontDefault();
    ImGui::StyleColorsDark();
    if (!ImGui_ImplDX11_Init(device, context)) { ImGui::DestroyContext(); return; }
    g_init = true; g_dev = device;
  }
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2((float)width, (float)height);
  static int64_t last = 0;
  io.DeltaTime = last ? std::max(1e-4f, float(double(now.QuadPart - last) / qf.QuadPart)) : 1.0f / 60.0f;
  last = now.QuadPart;
  // Mouse, in backbuffer pixels (the window's client area is stretched to the backbuffer).
  HWND hwnd = (HWND)WindowHandle();
  bool fg = hwnd && GetForegroundWindow() == hwnd;
  if (menu && fg) {
    POINT c{}; GetCursorPos(&c); ScreenToClient(hwnd, &c);
    RECT cr{}; GetClientRect(hwnd, &cr);
    float sx = cr.right > 0 ? (float)width / cr.right : 1.0f, sy = cr.bottom > 0 ? (float)height / cr.bottom : 1.0f;
    io.AddMousePosEvent(c.x * sx, c.y * sy);
    io.AddMouseButtonEvent(0, (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
  } else {
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    io.AddMouseButtonEvent(0, false);
  }
  ImGui_ImplDX11_NewFrame();
  ImGui::NewFrame();
  if (menu) DrawMenu(io.DisplaySize);
  if (counter) DrawFpsCounter(io.DisplaySize, fps, frame_ms);
  ImGui::Render();
  context->OMSetRenderTargets(1, &target, nullptr);
  D3D11_VIEWPORT vp{0, 0, (float)width, (float)height, 0, 1}; context->RSSetViewports(1, &vp);
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

}  // namespace nx
