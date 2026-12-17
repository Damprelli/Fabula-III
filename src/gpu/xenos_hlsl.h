#pragma once
// Xenos (Xbox 360 GPU) microcode -> HLSL translator (SM5). Pure function; no D3D dependency.
#include <cstdint>
#include <string>
#include <vector>
namespace nx {
struct TranslatedShader {
  bool pixel = false;
  std::string hlsl;                    // empty on failure
  std::string error;
  std::vector<uint32_t> vfetch_slots;  // vertex fetch constant indices (0..95); buffer i binds to t[i]
  std::vector<uint32_t> tex_slots;     // texture fetch constants used (0..31); texture i at t[16+i]
  std::vector<uint8_t> tex_dims;       // 0=2D 1=3D 2=cube per tex_slots entry
  bool writes_depth = false;
  uint32_t fc_count = 0;              // float constants the shader reads: fc[0..fc_count) (256 with relative addressing)
  uint32_t color_exports = 0;          // mask of PS color outputs written
  bool memexport = false;              // VS writes eA/eM (memory export); entry "mexmain" returns them for stream-out
  // Float constants holding the memexport stream descriptors (eA written as `mad eA, r#, const0100, c#`, Xenia
  // Shader::memexport_stream_constants): base address, format and element count -> the exact ranges a pass writes.
  // mex_consts_ok == false: some eA write had another form (ranges unknown).
  std::vector<uint32_t> mex_consts; bool mex_consts_ok = true;
  // Per vfetch_slots entry: the dword range each fetch reads as a function of the vertex index (SV_VertexID = final index,
  // offset included), when every fetch of the slot indexes by the untouched r0.x: dwords [idx*stride+lo, idx*stride+hi).
  // direct == false: unknown (computed index, loops writing r0...) -> the whole fetch constant range.
  struct VfUse { bool direct = true; std::vector<uint32_t> stride; std::vector<int32_t> lo, hi; };
  std::vector<VfUse> vfetch_use;
};
// `ucode` = microcode dwords in HOST byte order (already byte-swapped from guest big-endian).
bool TranslateXenosShader(bool pixel, const uint32_t* ucode, uint32_t dword_count, TranslatedShader& out);
}
