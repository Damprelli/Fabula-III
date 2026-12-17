#pragma once
// Runtime for guest vertex shaders recompiled to C++ (tools/hlsl2cpp.py turns the HLSL that xenos_hlsl.cpp emits for a
// shader into a C++ body that uses these types). Semantics follow the HLSL emitted by the translator: float32
// arithmetic, Xenos multiply (0 * anything = 0), component-wise compare/select.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace nx::cpu {
using uint = uint32_t;

struct float2 { float x = 0, y = 0; float2() = default; float2(float a, float b) : x(a), y(b) {} explicit float2(float s) : x(s), y(s) {} };
struct float3 { float x = 0, y = 0, z = 0; float3() = default; float3(float a, float b, float c) : x(a), y(b), z(c) {} explicit float3(float s) : x(s), y(s), z(s) {} };
struct float4 {
  float x = 0, y = 0, z = 0, w = 0;
  float4() = default;
  float4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
  float4(float s) : x(s), y(s), z(s), w(s) {}  // HLSL scalar -> vector promotion ((float4)s, r[k] = 0)
  float& operator[](int i) { return (&x)[i]; }
  float operator[](int i) const { return (&x)[i]; }
};
inline float4 operator+(const float4& a, const float4& b) { return {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w}; }
inline float4 operator-(const float4& a, const float4& b) { return {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w}; }
inline float4 operator*(const float4& a, const float4& b) { return {a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w}; }
inline float4 operator-(const float4& a) { return {-a.x, -a.y, -a.z, -a.w}; }

template <int A, int B, int C, int D> inline float4 sw4(const float4& v) { return {v[A], v[B], v[C], v[D]}; }
template <int A, int B, int C> inline float3 sw3(const float4& v) { return {v[A], v[B], v[C]}; }
template <int A, int B> inline float2 sw2(const float4& v) { return {v[A], v[B]}; }

inline float xmul(float a, float b) { return (a == 0 || b == 0) ? 0.f : a * b; }
inline float4 xmul(const float4& a, const float4& b) { return {xmul(a.x, b.x), xmul(a.y, b.y), xmul(a.z, b.z), xmul(a.w, b.w)}; }
inline float dot3(const float4& a) { return a.x + a.y + a.z; }  // dot(v.xyz, float3(1,1,1))
inline float dot4(const float4& a) { return a.x + a.y + a.z + a.w; }  // dot(v, float4(1,1,1,1))
inline float xabs(float a) { return std::fabs(a); }
inline float4 xabs(const float4& a) { return {std::fabs(a.x), std::fabs(a.y), std::fabs(a.z), std::fabs(a.w)}; }
inline float4 vfloor(const float4& a) { return {std::floor(a.x), std::floor(a.y), std::floor(a.z), std::floor(a.w)}; }
inline float4 vtrunc(const float4& a) { return {std::trunc(a.x), std::trunc(a.y), std::trunc(a.z), std::trunc(a.w)}; }
#define NX_CPU_CMP(name, op) \
  inline float4 name(const float4& a, const float4& b) { return {a.x op b.x ? 1.f : 0.f, a.y op b.y ? 1.f : 0.f, a.z op b.z ? 1.f : 0.f, a.w op b.w ? 1.f : 0.f}; }
NX_CPU_CMP(vgt, >) NX_CPU_CMP(vge, >=) NX_CPU_CMP(veq, ==) NX_CPU_CMP(vne, !=) NX_CPU_CMP(vlt, <)
#undef NX_CPU_CMP
// (c op d) ? a : b, component-wise
#define NX_CPU_SEL(name, op) \
  inline float4 name(const float4& c, const float4& d, const float4& a, const float4& b) { \
    return {c.x op d.x ? a.x : b.x, c.y op d.y ? a.y : b.y, c.z op d.z ? a.z : b.z, c.w op d.w ? a.w : b.w}; }
NX_CPU_SEL(sgt, >) NX_CPU_SEL(sge, >=) NX_CPU_SEL(seq, ==) NX_CPU_SEL(slt, <)
#undef NX_CPU_SEL
inline float asfloat(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// Shader inputs other than temporaries: float constants (already relative to the stage base), vertex fetch buffer
// (guest memory with the fetch endian swap) and point-fetched textures.
struct VfBuffer {
  const uint8_t* base = nullptr; uint32_t bytes = 0, endian = 0;
  uint32_t Load(uint32_t off) const {
    if (off + 4 > bytes) return 0;
    uint32_t v; memcpy(&v, base + off, 4);
    switch (endian & 3) { case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF); case 2: return __builtin_bswap32(v); case 3: return (v << 16) | (v >> 16); default: return v; }
  }
};
struct CpuTexture {  // one level, texels as the host SRV would return them (e.g. R8_UNORM -> (v, 0, 0, 1))
  uint32_t w = 0, h = 0; const float4* texels = nullptr;
};
inline int xaddr(int i, int n, uint32_t m) {
  if (m == 0u) return ((i % n) + n) % n;
  if (m == 1u) { int p = ((i % (2 * n)) + 2 * n) % (2 * n); return p < n ? p : 2 * n - 1 - p; }
  return std::clamp(i, 0, n - 1);
}
inline float4 xpoint(const CpuTexture& t, float2 uv, float2 off, uint32_t s, float lod, bool unnorm) {
  (void)lod;
  if (!t.w || !t.h || !t.texels) return float4(0, 0, 0, 0);
  int ix = (int)std::floor((unnorm ? uv.x : uv.x * (float)t.w) + off.x), iy = (int)std::floor((unnorm ? uv.y : uv.y * (float)t.h) + off.y);
  ix = xaddr(ix, (int)t.w, (s >> 26u) & 7u); iy = xaddr(iy, (int)t.h, (s >> 29u) & 7u);
  return t.texels[(size_t)iy * t.w + ix];
}
inline float4 xswz(float4 v, uint32_t s) {
  uint32_t xb = (s >> 12) & 0xFu;
  for (int b = 0; b < 4; ++b) if ((xb >> b) & 1) v[b] = v[b] * 2.0f - 1.0f;
  uint32_t xi = (s >> 17) & 7u;
  if (xi != 0u) { float k = xi == 1u ? 127.f : xi == 2u ? 255.f : xi == 3u ? 32767.f : xi == 4u ? 65535.f : 1023.f; v = v * float4(k); }
  if (s & 0x10000u) v = float4(v.x);
  float4 o;
  for (int i = 0; i < 4; ++i) {
    uint32_t sel = (s >> (3 * i)) & 7u;
    o[i] = sel == 0u ? v.x : (sel == 1u ? v.y : (sel == 2u ? v.z : (sel == 3u ? v.w : (sel == 4u ? 0.f : 1.f))));
  }
  int ea = ((int)(s << 6u)) >> 26;
  if (ea != 0) o = o * float4(std::ldexp(1.0f, ea));
  return o;
}

// Execution state of one vertex (the translator's static globals).
struct VsState {
  float4 r[64];
  const float4* fc = nullptr;
  uint32_t tsw[4][4] = {};
  VfBuffer vf0, vf1, vf2, vf3;
  CpuTexture tex0, tex1, tex2, tex3;
  bool p0 = false; float ps_ = 0; int a0 = 0, aL = 0; uint32_t vf_addr = 0; float xe_texlod = 0;
  float4 oi[16]; float4 opos; float4 xe_eA; float4 xe_eM[5]; uint32_t xe_eMw = 0;
  void Reset(uint32_t vid) {
    for (auto& v : r) v = float4(0.f);
    r[0] = float4((float)vid, 0, 0, 0);
    p0 = false; ps_ = 0; a0 = aL = 0; vf_addr = 0; xe_texlod = 0;
    for (auto& v : oi) v = float4(0.f);
    opos = float4(0, 0, 0, 1); xe_eA = float4(0.f); for (auto& m : xe_eM) m = float4(0.f); xe_eMw = 0;
  }
};
}  // namespace nx::cpu
