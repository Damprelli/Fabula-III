#pragma once
#include <cstdint>
namespace nx {
extern uint32_t g_present_count;  // incremented per presented frame (GPU thread)
bool WindowInit();
bool WindowPump();
bool WindowMenuOpen();
int WindowMenuSelection();
int WindowDisplayMode();  // 0 windowed, 1 borderless fullscreen
void WindowSetDisplayMode(int mode);
bool WindowVsyncEnabled();
int WindowFpsLimit();     // 0 uncapped, otherwise 30 or 60
void WindowSetVsync(bool on);
void WindowSetFpsLimit(int fps);
bool WindowShowFps();
void WindowSetShowFps(bool on);
int WindowResScale();       // output resolution scale 1..3 (saved; applied at the next frame)
void WindowSetResScale(int s);
int WindowUpscaler();        // 0 off, 1 FSR 3.1, 2 XeSS (saved; applied at the next frame)
int WindowUpQuality();       // 0 native AA, 1 quality, 2 balanced, 3 performance, 4 ultra performance
void WindowSetUpQuality(int q);
void WindowSetUpscaler(int u);
void WindowCloseMenu();
void WindowOutputSize(uint32_t& width, uint32_t& height);
void WindowSetStatus(const wchar_t* text);  // replaces the FPS title while set; nullptr restores it
void* WindowHandle();
// Adds the keyboard/mouse controller (fable3_input.ini) to a pad state; pad_connected: a physical controller is in it.
void WindowKeyboardMerge(uint16_t& buttons, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry, uint8_t& lt, uint8_t& rt,
                         bool pad_connected);
bool WindowInput(uint16_t& buttons, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry,
                 uint8_t& lt, uint8_t& rt);
}
