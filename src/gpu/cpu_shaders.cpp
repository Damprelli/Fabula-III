// Guest vertex shaders recompiled to C++ (tools/hlsl2cpp.py), for memexport passes whose results the game reads on the
// CPU: running them here puts the results in guest memory at once, with no GPU round trip.
//   vs_a7f1cb8939af7706 = the culling shader (ReX 1E9AEA2D10993ADD): ~40 draws of 28 vertices per frame, reads only
//   constants, CPU-written node data (vfetch) and a static 24x24 k_8 mask texture.
// Regenerate a body: python tools/hlsl2cpp.py out/build/gpu-capture/vs_<hash>.hlsl src/gpu/cpu_shaders/vs_<hash>.inc
#pragma clang fp contract(off)  // separate multiply and add, as the HLSL is written (no FMA contraction)
#include "shader_cpu.h"

namespace nx::cpu {
namespace {
#define NX_CPU_VS_BEGIN(name)                                                                              \
  void name(VsState& S) {                                                                                  \
    auto& r = S.r; const float4* fc = S.fc; auto& tsw = S.tsw; auto& vf0 = S.vf0; auto& vf1 = S.vf1;       \
    auto& vf2 = S.vf2; auto& vf3 = S.vf3; auto& tex0 = S.tex0; auto& tex1 = S.tex1; auto& tex2 = S.tex2;    \
    auto& tex3 = S.tex3; auto& p0 = S.p0; auto& ps_ = S.ps_; auto& a0 = S.a0; auto& aL = S.aL;              \
    auto& vf_addr = S.vf_addr; auto& xe_texlod = S.xe_texlod; auto& oi = S.oi; auto& opos = S.opos;         \
    auto& xe_eA = S.xe_eA; auto& xe_eM = S.xe_eM; auto& xe_eMw = S.xe_eMw;                                  \
    (void)r; (void)fc; (void)tsw; (void)vf0; (void)vf1; (void)vf2; (void)vf3; (void)tex0; (void)tex1;      \
    (void)tex2; (void)tex3; (void)p0; (void)ps_; (void)a0; (void)aL; (void)vf_addr; (void)xe_texlod;        \
    (void)oi; (void)opos; (void)xe_eA; (void)xe_eM; (void)xe_eMw;
#define NX_CPU_VS_END }

NX_CPU_VS_BEGIN(vs_a7f1cb8939af7706)
#include "cpu_shaders/vs_a7f1cb8939af7706.inc"
NX_CPU_VS_END
}  // namespace

using CpuVs = void (*)(VsState&);
CpuVs FindCpuVertexShader(uint64_t hash) {
  switch (hash) {
    case 0xA7F1CB8939AF7706ull: return vs_a7f1cb8939af7706;
    default: return nullptr;
  }
}
}  // namespace nx::cpu
