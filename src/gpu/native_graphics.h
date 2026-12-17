#pragma once
#include <cstdint>
namespace nx {
void GraphicsRegister(uint32_t index, uint32_t value);
void GraphicsConstBlockBE(uint32_t first, const uint32_t* big_endian, uint32_t n);  // float constants 0x4000..0x47FF
void PerfAddCp(uint64_t idle_us, uint64_t waitreg_us);
// Guest-thread request to apply pending memexport results for a physical range (CP thread services it).
bool GraphicsMexSync(uint32_t phys, uint32_t size, uint32_t timeout_ms);
bool GraphicsMexRequestPending();
void GraphicsServiceMex(bool may_defer = false);  // may_defer: CP inside a command buffer (retried per packet)
void GraphicsMexPublish();  // apply pending memexport results (CP thread, before guest-observable events)
void GraphicsShader(uint32_t stage, const uint32_t* big_endian_words, uint32_t count);
void GraphicsDraw(uint32_t initiator, uint32_t index_address, uint32_t index_info, const uint32_t* inline_indices, uint32_t inline_dwords);
void GraphicsPresent(uint32_t frontbuffer, uint32_t width, uint32_t height);
// Compiles every known guest shader before the game starts, showing progress; pump keeps the window alive.
void GraphicsPrecompileShaders(bool (*pump)(), void (*status)(const wchar_t*));
}
