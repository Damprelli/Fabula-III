#pragma once
// Temporal upscalers (FSR 3.1 through AMD's signed FidelityFX DLLs; XeSS later) run on a D3D12 queue on the D3D11
// device's adapter. The renderer copies its inputs into the shared textures below (D3D11), Run() orders the D3D12 work
// after them with a shared fence and makes the D3D11 context wait for the output.
#include <cstdint>
#include <d3d11.h>

namespace nx::up {
// mode: 1 = FSR 3.1, 2 = XeSS. Sizes in pixels. Returns false (logged) when the upscaler is unavailable.
bool Init(ID3D11Device* device, ID3D11DeviceContext* context, int mode, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h);
ID3D11Texture2D* InColor();   // R16G16B16A16_FLOAT, render size (HDR linear)
ID3D11Texture2D* InDepth();   // R32_FLOAT, render size (reversed Z: 1 near)
ID3D11Texture2D* InMotion();  // R16G16_FLOAT, render size, UV units (previous - current)
ID3D11Texture2D* Output();    // R16G16B16A16_FLOAT, output size
// jitter in render pixels (as applied: NDC += 2*jx/w, -2*jy/h).
bool Run(float jitter_x, float jitter_y, bool reset, float frame_ms);
const char* Name();
}  // namespace nx::up
