// Native runtime: start-up API.
#pragma once
#include <string>
#include <cstdint>
namespace nx {
struct RuntimeOptions {
  std::wstring game_dir;     // folder with default.xex and the data folder
  std::wstring image_path;   // unpacked XEX image (loaded at 0x82000000)
  std::wstring user_dir;     // saves/cache root
};
bool RuntimeInit(const RuntimeOptions& opt);
int RuntimeRun();
extern uint32_t g_timestamp_bundle;
extern uint32_t g_user_language;
// GPU register window (0x7F000000..0x7FFFFFFF).
uint32_t GpuMmioRead(uint32_t addr);
bool GpuWaitForSubmitted(uint32_t timeout_ms);  // gpu_null.cpp
void GpuWakeCp();  // gpu_null.cpp: wake the command processor (service requests while idle)
void GpuMmioWrite(uint32_t addr, uint32_t value);
bool AudioMmioRead(uint32_t addr, uint32_t* v);    // APU/XMA window 0x7FEA0000 (src/audio)
bool AudioMmioWrite(uint32_t addr, uint32_t v);
void GpuLogState();
}
