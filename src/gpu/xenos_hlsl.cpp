// Xenos microcode -> HLSL. Semantics follow the R400/Xenos ISA (D3D9-style 0*x=0 multiplies,
// predicate, address register a0, loop register aL, previous-scalar `ps`).
#include "xenos_hlsl.h"
#include <rex/graphics/format/ucode.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <set>
#include <map>
#include <cmath>
#include <cstdlib>

namespace nx {
namespace uc = rex::graphics::ucode;
namespace xe = rex::graphics::xenos;
namespace {

struct Emitter {
  std::string body;
  int indent = 1;
  void L(const char* fmt, ...) {
    char buf[2048]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    body.append(indent * 2, ' '); body += buf; body += '\n';
  }
};

const char* kComp = "xyzw";
std::string Swz(uint32_t swizzle) {  // ALU operand swizzle (relative encoding)
  std::string s;
  for (uint32_t i = 0; i < 4; ++i) s += kComp[uc::AluInstruction::GetSwizzledComponentIndex(swizzle, i)];
  return s;
}
std::string MaskStr(uint32_t mask) {
  std::string s;
  for (uint32_t i = 0; i < 4; ++i) if (mask & (1u << i)) s += kComp[i];
  return s;
}

struct Translator {
  bool pixel;
  const uint32_t* uc_words;
  uint32_t uc_count;
  TranslatedShader& out;
  Emitter e;
  std::string err;
  std::map<uint32_t, uint32_t> vf_index, tex_index;
  uint32_t last_vfetch_const = 0;
  bool r0_written = false, backflow = false, last_full_direct = false; uint32_t last_stride = 0;  // vfetch range analysis
  void NoteWrite(uint32_t reg, bool rel) { if (reg == 0 || rel) r0_written = true; }
  uint32_t vfetch_addr_valid = 0;
  uint32_t loop_depth = 0;

  Translator(bool p, const uint32_t* w, uint32_t c, TranslatedShader& o) : pixel(p), uc_words(w), uc_count(c), out(o) {}

  // ---------- operand helpers ----------
  std::string Temp(uint32_t reg, bool rel) {
    char b[64];
    if (rel) snprintf(b, sizeof b, "r[clamp(%u + aL, 0, 63)]", reg); else snprintf(b, sizeof b, "r[%u]", reg);
    return b;
  }
  std::string Const(uint32_t idx, bool rel, bool use_a0) {
    char b[96];
    if (rel) snprintf(b, sizeof b, "fc[clamp(%u + %s, 0, 255)]", idx, use_a0 ? "a0" : "aL"); else snprintf(b, sizeof b, "fc[%u]", idx & 255);
    out.fc_count = rel ? 256u : std::max(out.fc_count, (idx & 255) + 1);  // constant upload size (UploadConstants)
    return b;
  }
  // Vector source i (1..3) as a swizzled float4 expression.
  std::string VecSrc(const uc::AluInstruction& in, int i) {
    uint32_t reg = in.src_reg(i);
    std::string base; bool abs = false;
    if (in.src_is_temp(i)) {
      base = Temp(uc::AluInstruction::src_temp_reg(reg), uc::AluInstruction::is_src_temp_relative(reg));
      abs = uc::AluInstruction::is_src_temp_value_absolute(reg);
    } else {
      base = Const(reg, in.src_const_is_addressed(i), in.is_const_address_register_relative());
    }
    if (abs) base = "abs(" + base + ")";
    std::string s = base + "." + Swz(in.src_swizzle(i));
    if (in.src_negate(i)) s = "(-" + s + ")";
    return s;
  }

  // ---------- ALU ----------
  void Alu(const uc::AluInstruction& in) {
    bool pred = in.is_predicated();
    if (pred) { e.L("if (p0 == %s) {", in.predicate_condition() ? "true" : "false"); e.indent++; }
    e.L("{");
    e.indent++;
    uint32_t vmask = in.GetVectorOpResultWriteMask();
    auto vop = in.vector_opcode();
    const auto& vinfo = uc::GetAluVectorOpcodeInfo(vop);
    bool vector_runs = vmask || vinfo.changed_state;
    std::string a, b, c;
    if (vector_runs) {
      uint32_t n = vinfo.GetOperandCount();
      if (n > 0) { e.L("float4 va = %s;", VecSrc(in, 1).c_str()); }
      if (n > 1) { e.L("float4 vb = %s;", VecSrc(in, 2).c_str()); }
      if (n > 2) { e.L("float4 vc = %s;", VecSrc(in, 3).c_str()); }
    }
    e.L("float4 v = float4(0,0,0,0);");
    if (vector_runs) {
      switch (vop) {
        case uc::AluVectorOpcode::kAdd: e.L("v = va + vb;"); break;
        case uc::AluVectorOpcode::kMul: e.L("v = xmul(va, vb);"); break;
        case uc::AluVectorOpcode::kMax: e.L("v = (va >= vb) ? va : vb;"); break;
        case uc::AluVectorOpcode::kMin: e.L("v = (va < vb) ? va : vb;"); break;
        case uc::AluVectorOpcode::kSeq: e.L("v = (float4)(va == vb);"); break;
        case uc::AluVectorOpcode::kSgt: e.L("v = (float4)(va > vb);"); break;
        case uc::AluVectorOpcode::kSge: e.L("v = (float4)(va >= vb);"); break;
        case uc::AluVectorOpcode::kSne: e.L("v = (float4)(va != vb);"); break;
        case uc::AluVectorOpcode::kFrc: e.L("v = va - floor(va);"); break;
        case uc::AluVectorOpcode::kTrunc: e.L("v = trunc(va);"); break;
        case uc::AluVectorOpcode::kFloor: e.L("v = floor(va);"); break;
        case uc::AluVectorOpcode::kMad: e.L("v = xmul(va, vb) + vc;"); break;
        case uc::AluVectorOpcode::kCndEq: e.L("v = (va == 0) ? vb : vc;"); break;
        case uc::AluVectorOpcode::kCndGe: e.L("v = (va >= 0) ? vb : vc;"); break;
        case uc::AluVectorOpcode::kCndGt: e.L("v = (va > 0) ? vb : vc;"); break;
        case uc::AluVectorOpcode::kDp4: e.L("v = (float4)dot(xmul(va, vb), float4(1,1,1,1));"); break;
        case uc::AluVectorOpcode::kDp3: e.L("v = (float4)dot(xmul(va, vb).xyz, float3(1,1,1));"); break;
        case uc::AluVectorOpcode::kDp2Add: e.L("v = (float4)(dot(xmul(va, vb).xy, float2(1,1)) + vc.x);"); break;
        case uc::AluVectorOpcode::kCube: e.L("v = xcube(va);"); break;
        case uc::AluVectorOpcode::kMax4: e.L("v = (float4)max(max(va.x, va.y), max(va.z, va.w));"); break;
        case uc::AluVectorOpcode::kSetpEqPush:
          e.L("p0 = (va.w == 0 && vb.w == 0); v = (float4)((va.x == 0 && vb.x == 0) ? 0 : va.x + 1);"); break;
        case uc::AluVectorOpcode::kSetpNePush:
          e.L("p0 = (va.w == 0 && vb.w != 0); v = (float4)((va.x == 0 && vb.x != 0) ? 0 : va.x + 1);"); break;
        case uc::AluVectorOpcode::kSetpGtPush:
          e.L("p0 = (va.w == 0 && vb.w > 0); v = (float4)((va.x == 0 && vb.x > 0) ? 0 : va.x + 1);"); break;
        case uc::AluVectorOpcode::kSetpGePush:
          e.L("p0 = (va.w == 0 && vb.w >= 0); v = (float4)((va.x == 0 && vb.x >= 0) ? 0 : va.x + 1);"); break;
        case uc::AluVectorOpcode::kKillEq: e.L("v = (float4)any(va == vb); %s", pixel ? "if (v.x != 0) discard;" : ""); break;
        case uc::AluVectorOpcode::kKillGt: e.L("v = (float4)any(va > vb); %s", pixel ? "if (v.x != 0) discard;" : ""); break;
        case uc::AluVectorOpcode::kKillGe: e.L("v = (float4)any(va >= vb); %s", pixel ? "if (v.x != 0) discard;" : ""); break;
        case uc::AluVectorOpcode::kKillNe: e.L("v = (float4)any(va != vb); %s", pixel ? "if (v.x != 0) discard;" : ""); break;
        case uc::AluVectorOpcode::kDst: e.L("v = float4(1, xmul(va.y, vb.y), va.z, vb.w);"); break;
        case uc::AluVectorOpcode::kMaxA:
          e.L("a0 = (int)floor(clamp(va.w, -256.0, 255.0) + 0.5); v = (va >= vb) ? va : vb;"); break;
        default: err = "unsupported vector opcode"; break;
      }
      if (in.vector_clamp()) e.L("v = saturate(v);");
    }

    // Scalar part.
    auto sop = in.scalar_opcode();
    const auto& sinfo = uc::GetAluScalarOpcodeInfo(sop);
    if (sinfo.operand_count == 1) {
      uint32_t reg = in.src_reg(3); std::string base; bool abs = false;
      if (in.src_is_temp(3)) {
        base = Temp(uc::AluInstruction::src_temp_reg(reg), uc::AluInstruction::is_src_temp_relative(reg));
        abs = uc::AluInstruction::is_src_temp_value_absolute(reg);
      } else {
        base = Const(reg, in.src_const_is_addressed(3), in.is_const_address_register_relative());
      }
      uint32_t swz = in.src_swizzle(3);
      char c0 = kComp[uc::AluInstruction::GetSwizzledComponentIndex(swz, 3)];
      std::string s0 = base + "." + c0;
      std::string s1 = base + "." + kComp[uc::AluInstruction::GetSwizzledComponentIndex(swz, 0)];
      if (abs) { s0 = "abs(" + s0 + ")"; s1 = "abs(" + s1 + ")"; }
      if (in.src_negate(3)) { s0 = "(-" + s0 + ")"; s1 = "(-" + s1 + ")"; }
      e.L("float sa = %s;", s0.c_str());
      if (sinfo.single_operand_is_two_component) e.L("float sb = %s;", s1.c_str());
    } else if (sinfo.operand_count == 2) {
      uint32_t swz = in.src_swizzle(3);
      std::string s0 = Const(in.src_reg(3), in.src_const_is_addressed(3), in.is_const_address_register_relative()) + "." +
                       kComp[uc::AluInstruction::GetSwizzledComponentIndex(swz, 3)];
      std::string s1 = Temp(in.scalar_const_reg_op_src_temp_reg(), false) + "." +
                       kComp[uc::AluInstruction::GetSwizzledComponentIndex(swz, 0)];
      if (in.src_negate(3)) { s0 = "(-" + s0 + ")"; s1 = "(-" + s1 + ")"; }
      e.L("float sa = %s; float sb = %s;", s0.c_str(), s1.c_str());
    }
    bool scalar_has_effect = in.GetScalarOpResultWriteMask() || sinfo.changed_state || true;  // ps must be tracked
    (void)scalar_has_effect;
    switch (sop) {
      case uc::AluScalarOpcode::kAdds: case uc::AluScalarOpcode::kAddsc0: case uc::AluScalarOpcode::kAddsc1:
        e.L("ps_ = sa + sb;"); break;
      case uc::AluScalarOpcode::kAddsPrev: e.L("ps_ = sa + ps_;"); break;
      case uc::AluScalarOpcode::kMuls: case uc::AluScalarOpcode::kMulsc0: case uc::AluScalarOpcode::kMulsc1:
        e.L("ps_ = xmul(sa, sb);"); break;
      case uc::AluScalarOpcode::kMulsPrev: e.L("ps_ = xmul(sa, ps_);"); break;
      case uc::AluScalarOpcode::kMulsPrev2:
        e.L("ps_ = (ps_ == -3.402823466e38 || !isfinite(ps_) || !isfinite(sb) || sb <= 0) ? -3.402823466e38 : xmul(sa, ps_);"); break;
      case uc::AluScalarOpcode::kMaxs: e.L("ps_ = (sa >= sb) ? sa : sb;"); break;
      case uc::AluScalarOpcode::kMins: e.L("ps_ = (sa < sb) ? sa : sb;"); break;
      case uc::AluScalarOpcode::kSeqs: e.L("ps_ = (sa == 0) ? 1.0 : 0.0;"); break;
      case uc::AluScalarOpcode::kSgts: e.L("ps_ = (sa > 0) ? 1.0 : 0.0;"); break;
      case uc::AluScalarOpcode::kSges: e.L("ps_ = (sa >= 0) ? 1.0 : 0.0;"); break;
      case uc::AluScalarOpcode::kSnes: e.L("ps_ = (sa != 0) ? 1.0 : 0.0;"); break;
      case uc::AluScalarOpcode::kFrcs: e.L("ps_ = sa - floor(sa);"); break;
      case uc::AluScalarOpcode::kTruncs: e.L("ps_ = trunc(sa);"); break;
      case uc::AluScalarOpcode::kFloors: e.L("ps_ = floor(sa);"); break;
      case uc::AluScalarOpcode::kExp: e.L("ps_ = exp2(sa);"); break;
      case uc::AluScalarOpcode::kLogc: e.L("ps_ = log2(sa); if (isinf(ps_)) ps_ = -3.402823466e38;"); break;
      case uc::AluScalarOpcode::kLog: e.L("ps_ = log2(sa);"); break;
      case uc::AluScalarOpcode::kRcpc: e.L("ps_ = 1.0 / sa; if (isinf(ps_)) ps_ = (ps_ < 0) ? -3.402823466e38 : 3.402823466e38;"); break;
      case uc::AluScalarOpcode::kRcpf: e.L("ps_ = 1.0 / sa; if (isinf(ps_)) ps_ = 0.0;"); break;
      case uc::AluScalarOpcode::kRcp: e.L("ps_ = 1.0 / sa;"); break;
      case uc::AluScalarOpcode::kRsqc: e.L("ps_ = rsqrt(sa); if (isinf(ps_)) ps_ = (ps_ < 0) ? -3.402823466e38 : 3.402823466e38;"); break;
      case uc::AluScalarOpcode::kRsqf: e.L("ps_ = rsqrt(sa); if (isinf(ps_)) ps_ = 0.0;"); break;
      case uc::AluScalarOpcode::kRsq: e.L("ps_ = rsqrt(sa);"); break;
      case uc::AluScalarOpcode::kMaxAs: e.L("a0 = (int)floor(clamp(sa, -256.0, 255.0) + 0.5); ps_ = (sa >= sb) ? sa : sb;"); break;
      case uc::AluScalarOpcode::kMaxAsf: e.L("a0 = (int)floor(clamp(sa, -256.0, 255.0)); ps_ = (sa >= sb) ? sa : sb;"); break;
      case uc::AluScalarOpcode::kSubs: case uc::AluScalarOpcode::kSubsc0: case uc::AluScalarOpcode::kSubsc1:
        e.L("ps_ = sa - sb;"); break;
      case uc::AluScalarOpcode::kSubsPrev: e.L("ps_ = sa - ps_;"); break;
      case uc::AluScalarOpcode::kSetpEq: e.L("p0 = (sa == 0); ps_ = p0 ? 0.0 : 1.0;"); break;
      case uc::AluScalarOpcode::kSetpNe: e.L("p0 = (sa != 0); ps_ = p0 ? 0.0 : 1.0;"); break;
      case uc::AluScalarOpcode::kSetpGt: e.L("p0 = (sa > 0); ps_ = p0 ? 0.0 : 1.0;"); break;
      case uc::AluScalarOpcode::kSetpGe: e.L("p0 = (sa >= 0); ps_ = p0 ? 0.0 : 1.0;"); break;
      case uc::AluScalarOpcode::kSetpInv: e.L("p0 = (sa == 1.0); ps_ = p0 ? 0.0 : (sa == 0 ? 1.0 : sa);"); break;
      case uc::AluScalarOpcode::kSetpPop: e.L("{ float nc = sa - 1.0; p0 = (nc <= 0); ps_ = p0 ? 0.0 : nc; }"); break;
      case uc::AluScalarOpcode::kSetpClr: e.L("p0 = false; ps_ = 3.402823466e38;"); break;
      case uc::AluScalarOpcode::kSetpRstr: e.L("p0 = (sa == 0); ps_ = p0 ? 0.0 : sa;"); break;
      case uc::AluScalarOpcode::kKillsEq: e.L("ps_ = (sa == 0) ? 1.0 : 0.0; %s", pixel ? "if (ps_ != 0) discard;" : ""); break;
      case uc::AluScalarOpcode::kKillsGt: e.L("ps_ = (sa > 0) ? 1.0 : 0.0; %s", pixel ? "if (ps_ != 0) discard;" : ""); break;
      case uc::AluScalarOpcode::kKillsGe: e.L("ps_ = (sa >= 0) ? 1.0 : 0.0; %s", pixel ? "if (ps_ != 0) discard;" : ""); break;
      case uc::AluScalarOpcode::kKillsNe: e.L("ps_ = (sa != 0) ? 1.0 : 0.0; %s", pixel ? "if (ps_ != 0) discard;" : ""); break;
      case uc::AluScalarOpcode::kKillsOne: e.L("ps_ = (sa == 1.0) ? 1.0 : 0.0; %s", pixel ? "if (ps_ != 0) discard;" : ""); break;
      case uc::AluScalarOpcode::kSqrt: e.L("ps_ = sqrt(sa);"); break;
      case uc::AluScalarOpcode::kSin: e.L("ps_ = sin(sa);"); break;
      case uc::AluScalarOpcode::kCos: e.L("ps_ = cos(sa);"); break;
      case uc::AluScalarOpcode::kRetainPrev: break;
      default: err = "unsupported scalar opcode"; break;
    }
    e.L("float s = %s;", in.scalar_clamp() ? "saturate(ps_)" : "ps_");

    uint32_t smask = in.GetScalarOpResultWriteMask();
    // Xenia ParsedAluInstruction::GetMemExportStreamConstant: eA = mad(r#, const0100, c#) with c# absolute, xyzw, not
    // negated, all four components written, no clamp.
    if (!pixel && in.is_export() && in.vector_dest() == 32) {
      uint32_t used = vmask | smask | in.GetConstant0WriteMask() | in.GetConstant1WriteMask();
      if (vop == uc::AluVectorOpcode::kMad && used == 0xF && !in.vector_clamp() && !in.src_is_temp(3) &&
          !in.src_const_is_addressed(3) && in.src_swizzle(3) == 0 && !in.src_negate(3)) {
        uint32_t c = in.src_reg(3);
        if (std::find(out.mex_consts.begin(), out.mex_consts.end(), c) == out.mex_consts.end()) out.mex_consts.push_back(c);
      } else out.mex_consts_ok = false;
    }
    if (in.is_export()) {
      uint32_t c1 = in.GetConstant1WriteMask();
      uint32_t c0 = in.GetConstant0WriteMask();
      uint32_t all = vmask | smask | c0 | c1;
      if (all) {
        std::string comps[4];
        for (int i = 0; i < 4; ++i) {
          uint32_t bit = 1u << i;
          if (vmask & bit) comps[i] = std::string("v.") + kComp[i];
          else if (smask & bit) comps[i] = "s";
          else if (c1 & bit) comps[i] = "1.0";
          else comps[i] = "0.0";
        }
        e.L("float4 ev = float4(%s, %s, %s, %s);", comps[0].c_str(), comps[1].c_str(), comps[2].c_str(), comps[3].c_str());
        Export(in.vector_dest(), all);
      }
    } else {
      if (vmask) NoteWrite(in.vector_dest(), in.is_vector_dest_relative());
      if (smask) NoteWrite(in.scalar_dest(), in.is_scalar_dest_relative());
      if (vmask) e.L("%s.%s = v.%s;", Temp(in.vector_dest(), in.is_vector_dest_relative()).c_str(), MaskStr(vmask).c_str(), MaskStr(vmask).c_str());
      if (smask) {
        std::string m = MaskStr(smask);
        e.L("%s.%s = (%s)s;", Temp(in.scalar_dest(), in.is_scalar_dest_relative()).c_str(), m.c_str(),
            m.size() == 1 ? "float" : (std::string("float") + char('0' + m.size())).c_str());
      }
    }
    e.indent--;
    e.L("}");
    if (pred) { e.indent--; e.L("}"); }
  }

  void Export(uint32_t dest, uint32_t mask) {
    std::string m = MaskStr(mask);
    if (pixel) {
      if (dest <= 3) { out.color_exports |= 1u << dest; e.L("oc[%u].%s = ev.%s;", dest, m.c_str(), m.c_str()); }
      else if (dest == 61) { out.writes_depth = true; if (mask & 1) e.L("odepth = ev.x;"); }
    } else {
      if (dest <= 15) e.L("oi[%u].%s = ev.%s;", dest, m.c_str(), m.c_str());
      else if (dest == 62) e.L("opos.%s = ev.%s;", m.c_str(), m.c_str());
      else if (dest == 63) { /* point size / edge flag / kill vertex */ }
      // 32 = eA (export address), 33..37 = eM0..4 (export data): captured for the host memexport pass (Xenia ExportToMemory).
      else if (dest == 32) { out.memexport = true; e.L("xe_eA.%s = ev.%s;", m.c_str(), m.c_str()); }
      else if (dest >= 33 && dest <= 37) { out.memexport = true; e.L("xe_eM[%u].%s = ev.%s; xe_eMw |= %uu;", dest - 33, m.c_str(), m.c_str(), 1u << (dest - 33)); }
    }
  }

  // ---------- fetch ----------
  void StoreFetch(uint32_t dest, bool rel, uint32_t swz, const char* val) {
    NoteWrite(dest, rel);
    std::string d = Temp(dest, rel);
    for (uint32_t i = 0; i < 4; ++i) {
      auto s = uc::GetFetchDestinationComponentSwizzle(swz, i);
      switch (s) {
        case uc::FetchDestinationSwizzle::kX: case uc::FetchDestinationSwizzle::kY:
        case uc::FetchDestinationSwizzle::kZ: case uc::FetchDestinationSwizzle::kW:
          e.L("%s.%c = %s.%c;", d.c_str(), kComp[i], val, kComp[(uint32_t)s]); break;
        case uc::FetchDestinationSwizzle::k0: e.L("%s.%c = 0.0;", d.c_str(), kComp[i]); break;
        case uc::FetchDestinationSwizzle::k1: e.L("%s.%c = 1.0;", d.c_str(), kComp[i]); break;
        default: break;
      }
    }
  }

  static uint32_t VfDwords(xe::VertexFormat f) {
    switch (f) {
      case xe::VertexFormat::k_16_16_16_16: case xe::VertexFormat::k_16_16_16_16_FLOAT: case xe::VertexFormat::k_32_32:
      case xe::VertexFormat::k_32_32_FLOAT: return 2;
      case xe::VertexFormat::k_32_32_32_FLOAT: return 3;
      case xe::VertexFormat::k_32_32_32_32: case xe::VertexFormat::k_32_32_32_32_FLOAT: return 4;
      default: return 1;
    }
  }

  void VertexFetch(const uc::VertexFetchInstruction& in) {
    if (pixel) { err = "vertex fetch in pixel shader"; return; }
    if (!in.is_mini_fetch()) last_vfetch_const = in.fetch_constant_index();
    uint32_t cidx = last_vfetch_const;
    if (!vf_index.count(cidx)) { vf_index[cidx] = (uint32_t)out.vfetch_slots.size(); out.vfetch_slots.push_back(cidx); out.vfetch_use.emplace_back(); }
    uint32_t slot = vf_index[cidx];
    if (slot >= 32) { err = "more than 32 vertex fetch constants"; return; }
    if (!in.is_mini_fetch()) { last_full_direct = !r0_written && in.src() == 0 && !in.is_src_relative() && (in.src_swizzle() & 3) == 0; last_stride = in.stride(); }
    {
      auto& u = out.vfetch_use[slot];
      if (!last_full_direct) u.direct = false;
      else { u.stride.push_back(last_stride); u.lo.push_back(in.offset()); u.hi.push_back(in.offset() + (int32_t)VfDwords(in.data_format())); }
    }
    e.L("{");
    e.indent++;
    if (!in.is_mini_fetch()) {
      e.L("float vfi = %s.%c;", Temp(in.src(), in.is_src_relative()).c_str(), kComp[in.src_swizzle() & 3]);
      e.L("vf_addr = (uint)(int)floor(vfi + %s) * %uu;", in.is_index_rounded() ? "0.5" : "0.0", in.stride());
    }
    e.L("uint ad = vf_addr + (uint)(%d);", in.offset());
    xe::VertexFormat f = in.data_format();
    uint32_t nd = VfDwords(f);
    // Shared memory (Xenia SharedMemory): vf# views all guest physical memory as stored (big-endian); the fetch
    // constant's base (bytes) and endian come from XeVf. Base 0 / endian 0 = a per-range buffer already swapped.
    for (uint32_t i = 0; i < nd; ++i)
      e.L("uint d%u = XeVfSwap(vf%u.Load(xe_vfb[%u].%c + (ad + %uu) * 4u), xe_vfe[%u].%c);", i, slot, slot >> 2, kComp[slot & 3], i, slot >> 2, kComp[slot & 3]);
    e.L("float4 fv = float4(0,0,0,0);");
    bool sgn = in.is_signed(), nrm = in.is_normalized();
    bool nozero = in.signed_rf_mode() == xe::SignedRepeatingFractionMode::kNoZero;
    auto packed = [&](uint32_t n, const uint32_t* w, const uint32_t* off, const char* dword_of) {
      for (uint32_t i = 0; i < n; ++i) {
        std::string d = dword_of[i] == '1' ? "d1" : "d0";
        char ex[256];
        if (sgn) {
          snprintf(ex, sizeof ex, "(float)((int)(%s << %u) >> %u)", d.c_str(), 32 - (w[i] + off[i]), 32 - w[i]);
          if (nrm) {
            if (nozero) snprintf(ex, sizeof ex, "(((float)((int)(%s << %u) >> %u) + 0.5) * 2.0 / %u.0)", d.c_str(), 32 - (w[i] + off[i]), 32 - w[i], (1u << w[i]) - 1);
            else snprintf(ex, sizeof ex, "max(-1.0, (float)((int)(%s << %u) >> %u) / %u.0)", d.c_str(), 32 - (w[i] + off[i]), 32 - w[i], (1u << (w[i] - 1)) - 1);
          }
        } else {
          snprintf(ex, sizeof ex, "(float)((%s >> %u) & %uu)", d.c_str(), off[i], (uint32_t)((1ull << w[i]) - 1));
          if (nrm) snprintf(ex, sizeof ex, "((float)((%s >> %u) & %uu) / %u.0)", d.c_str(), off[i], (uint32_t)((1ull << w[i]) - 1), (uint32_t)((1ull << w[i]) - 1));
        }
        e.L("fv.%c = %s;", kComp[i], ex);
      }
    };
    switch (f) {
      case xe::VertexFormat::k_8_8_8_8: { uint32_t w[4] = {8,8,8,8}, o[4] = {0,8,16,24}; packed(4, w, o, "0000"); } break;
      case xe::VertexFormat::k_2_10_10_10: { uint32_t w[4] = {10,10,10,2}, o[4] = {0,10,20,30}; packed(4, w, o, "0000"); } break;
      case xe::VertexFormat::k_10_11_11: { uint32_t w[3] = {11,11,10}, o[3] = {0,11,22}; packed(3, w, o, "000"); } break;
      case xe::VertexFormat::k_11_11_10: { uint32_t w[3] = {10,11,11}, o[3] = {0,10,21}; packed(3, w, o, "000"); } break;
      case xe::VertexFormat::k_16_16: { uint32_t w[2] = {16,16}, o[2] = {0,16}; packed(2, w, o, "00"); } break;
      case xe::VertexFormat::k_16_16_16_16: { uint32_t w[4] = {16,16,16,16}, o[4] = {0,16,0,16}; packed(4, w, o, "0011"); } break;
      case xe::VertexFormat::k_16_16_16_16_FLOAT:
        e.L("fv.z = f16tof32(d1 & 0xFFFF); fv.w = f16tof32(d1 >> 16);"); [[fallthrough]];
      case xe::VertexFormat::k_16_16_FLOAT:
        e.L("fv.x = f16tof32(d0 & 0xFFFF); fv.y = f16tof32(d0 >> 16);"); break;
      case xe::VertexFormat::k_32: case xe::VertexFormat::k_32_32: case xe::VertexFormat::k_32_32_32_32:
        for (uint32_t i = 0; i < nd; ++i) {
          if (sgn) {
            if (nrm) e.L("fv.%c = %s;", kComp[i], nozero ? (std::string("((float)(int)d") + char('0' + i) + " + 0.5) / 2147483647.5").c_str()
                                                         : (std::string("(float)(int)d") + char('0' + i) + " / 2147483647.0").c_str());
            else e.L("fv.%c = (float)(int)d%u;", kComp[i], i);
          } else {
            if (nrm) e.L("fv.%c = (float)d%u / 4294967295.0;", kComp[i], i); else e.L("fv.%c = (float)d%u;", kComp[i], i);
          }
        }
        break;
      case xe::VertexFormat::k_32_FLOAT: case xe::VertexFormat::k_32_32_FLOAT:
      case xe::VertexFormat::k_32_32_32_32_FLOAT: case xe::VertexFormat::k_32_32_32_FLOAT:
        for (uint32_t i = 0; i < nd; ++i) e.L("fv.%c = asfloat(d%u);", kComp[i], i);
        break;
      default: err = "unsupported vertex format"; break;
    }
    if (in.exp_adjust()) e.L("fv *= %.9g;", std::ldexp(1.0, in.exp_adjust()));
    StoreFetch(in.dest(), in.is_dest_relative(), in.dest_swizzle(), "fv");
    e.indent--;
    e.L("}");
  }

  // LOD as Xenia: register LOD (setTexLOD) if use_register_lod, the computed LOD if use_computed_lod in a pixel shader,
  // else LOD 0; plus the instruction's lod_bias (the fetch constant's bias is in the sampler).
  void Sample(uint32_t slot, const uc::TextureFetchInstruction& in) {
    float b = in.lod_bias();
    if (in.use_register_lod()) e.L("tv = tex%u.SampleLevel(smp%u, tuv, xe_texlod + %.9g);", slot, slot, b);
    else if (pixel && in.use_computed_lod()) { if (b != 0.f) e.L("tv = tex%u.SampleBias(smp%u, tuv, %.9g);", slot, slot, b); else e.L("tv = tex%u.Sample(smp%u, tuv);", slot, slot); }
    else e.L("tv = tex%u.SampleLevel(smp%u, tuv, %.9g);", slot, slot, b);
  }

  void TextureFetch(const uc::TextureFetchInstruction& in) {
    uint32_t cidx = in.fetch_constant_index();
    uint8_t dim = in.dimension() == xe::FetchOpDimension::kCube ? 2 : (in.dimension() == xe::FetchOpDimension::k3DOrStacked ? 1 : 0);
    if (!tex_index.count(cidx)) { tex_index[cidx] = (uint32_t)out.tex_slots.size(); out.tex_slots.push_back(cidx); out.tex_dims.push_back(dim); }
    uint32_t slot = tex_index[cidx];
    std::string src = Temp(in.src(), in.is_src_relative());
    uint32_t sw = in.src_swizzle();
    char cx = kComp[sw & 3], cy = kComp[(sw >> 2) & 3], cz = kComp[(sw >> 4) & 3];
    e.L("{");
    e.indent++;
    e.L("float4 tv = float4(0,0,0,0);");
    e.L("// tfetch const=%u mag=%d min=%d mip=%d off=%g,%g lodbias=%g", cidx, (int)in.mag_filter(), (int)in.min_filter(), (int)in.mip_filter(), in.offset_x(), in.offset_y(), in.lod_bias());
    if (in.opcode() == uc::FetchOpcode::kTextureFetch) {
      if (dim == 0) {
        std::string uv = in.dimension() == xe::FetchOpDimension::k1D ? std::string("float2(") + src + "." + cx + ", 0.5)"
                                                                      : std::string("float2(") + src + "." + cx + ", " + src + "." + cy + ")";
        // Fetch offsets (texels, 0.5 steps; blur/downsample taps), applied in texel space as Xenia does.
        static const bool nopoint = getenv("NX_NOPOINTFETCH") != nullptr;
        bool point = !nopoint && in.has_mag_filter() && in.mag_filter() == xe::TextureFilter::kPoint && in.has_min_filter() && in.min_filter() == xe::TextureFilter::kPoint;
        char xkb[24]; snprintf(xkb, sizeof xkb, pixel ? "xrs(%u)" : "1.0", slot); const std::string xk = xkb;  // guest texel size of the slot
        if (point) {  // Xenia: offsets in texels plus a 1.5/1024 texel epsilon to resolve texel-boundary ambiguity
          float ex = 1.5f / 1024.f, px = in.offset_x() + ex, py = (in.dimension() == xe::FetchOpDimension::k1D ? 0.f : in.offset_y()) + ex;
          e.L("float2 tuv = %s;", uv.c_str());
          std::string lod = "0"; if (in.use_register_lod() && in.lod_bias() == 0.f) lod = "xe_texlod"; else if (in.use_register_lod()) { char lb[48]; snprintf(lb, sizeof lb, "(xe_texlod + %.9g)", in.lod_bias()); lod = lb; }  // HZB reducer: offsets in the selected mip (ReX fable3_hzb_mip_offsets)
          if (pixel && in.use_computed_lod() && !in.use_register_lod() && !in.unnormalized_coordinates()) { e.L("float xl = tex%u.CalculateLevelOfDetail(smp%u, tuv);", slot, slot); lod = "xl"; }
          e.L("tv = xpoint(tex%u, tuv, float2(%.9g, %.9g), tsw[%u][%u], %s, %s, %s);", slot, px, py, slot >> 2, slot & 3, lod.c_str(), in.unnormalized_coordinates() ? "true" : "false", xk.c_str());
        } else {
        static const bool nooff = getenv("NX_NOFETCHOFFSET") != nullptr;
        float ox = nooff ? 0.f : in.offset_x(), oy = nooff || in.dimension() == xe::FetchOpDimension::k1D ? 0.f : in.offset_y();
        if (in.unnormalized_coordinates()) { e.L("uint tw, th, tl; tex%u.GetDimensions(0, tw, th, tl); float2 tuv = (%s + float2(%.9g, %.9g)) / (float2(tw, th) / %s);", slot, uv.c_str(), ox, oy, xk.c_str()); }
        else if ((ox != 0.f || oy != 0.f) && in.use_register_lod() && !(pixel && in.use_computed_lod()))  // offsets in texels of the selected mip (ReX fable3_hzb_mip_offsets)
          e.L("uint tw, th, tl; tex%u.GetDimensions(0, tw, th, tl); tex%u.GetDimensions(min((uint)max(round(xe_texlod + %.9g), 0.0), tl - 1u), tw, th, tl); float2 tuv = %s + float2(%.9g, %.9g) / (float2(tw, th) / %s);", slot, slot, in.lod_bias(), uv.c_str(), ox, oy, xk.c_str());
        else if (ox != 0.f || oy != 0.f) e.L("uint tw, th, tl; tex%u.GetDimensions(0, tw, th, tl); float2 tuv = %s + float2(%.9g, %.9g) / (float2(tw, th) / %s);", slot, uv.c_str(), ox, oy, xk.c_str());
        else e.L("float2 tuv = %s;", uv.c_str());
        Sample(slot, in);
        }
      } else if (!pixel) {
        e.L("tv = float4(0,0,0,1);");
      } else if (dim == 1) {
        e.L("float3 tuv = float3(%s.%c, %s.%c, %s.%c);", src.c_str(), cx, src.c_str(), cy, src.c_str(), cz);
        Sample(slot, in);
      } else {
        e.L("float3 tuv = xcube_direction(float3(%s.%c, %s.%c, %s.%c));", src.c_str(), cx, src.c_str(), cy, src.c_str(), cz);
        Sample(slot, in);
      }
    }
    if (in.opcode() == uc::FetchOpcode::kTextureFetch) e.L("tv = xswz(tv, tsw[%u][%u]);", slot >> 2, slot & 3);
    StoreFetch(in.dest(), in.is_dest_relative(), in.dest_swizzle(), "tv");
    e.indent--;
    e.L("}");
  }

  // ---------- control flow ----------
  bool ExecBody(uint32_t addr, uint32_t count, uint32_t sequence) {
    for (uint32_t k = 0; k < count; ++k) {
      uint32_t at = 3 * (addr + k);
      if (at + 3 > uc_count) { err = "exec out of range"; return false; }
      const uint32_t* w = &uc_words[at];
      if ((sequence >> (2 * k)) & 1) {
        const auto& f = *reinterpret_cast<const uc::FetchInstruction*>(w);
        bool pred = f.is_predicated();
        if (pred) { e.L("if (p0 == %s) {", f.predicate_condition() ? "true" : "false"); e.indent++; }
        if (f.opcode() == uc::FetchOpcode::kVertexFetch) VertexFetch(f.vertex_fetch());
        else if (f.opcode() == uc::FetchOpcode::kTextureFetch) TextureFetch(f.texture_fetch());
        else {
          // getTextureBorderColorFrac/ComputedLod/Gradients/Weights and set* ops: approximate (zeros / no-op).
          uint32_t op = (uint32_t)f.opcode();
          if (op >= 16 && op <= 19) { e.L("{ float4 tv = float4(0,0,0,0);"); StoreFetch(f.texture_fetch().dest(), f.texture_fetch().is_dest_relative(), f.texture_fetch().dest_swizzle(), "tv"); e.L("}"); }
          else if (op == 24) { const auto& t = f.texture_fetch(); e.L("xe_texlod = %s.%c;", Temp(t.src(), t.is_src_relative()).c_str(), kComp[t.src_swizzle() & 3]); }
          else if (!(op >= 24 && op <= 26)) { err = "unsupported fetch opcode"; return false; }
        }
        if (pred) { e.indent--; e.L("}"); }
      } else {
        Alu(*reinterpret_cast<const uc::AluInstruction*>(w));
      }
      if (!err.empty()) return false;
    }
    return true;
  }

  bool Run() {
    uint32_t cf_total = 0;
    // CF section: the program starts at 0; its length is bounded by the first exec address.
    uint32_t cf_limit = uc_count / 3 * 2;
    // Find the CF count: it ends where the first exec's address*2 begins (ALU/fetch data follows the CF block).
    uint32_t first_exec = 0xFFFFFFFF;
    for (uint32_t i = 0; i < cf_limit; ++i) {
      uc::ControlFlowInstruction cf; GetCf(i, cf);
      auto op = cf.opcode();
      if (uc::IsControlFlowOpcodeExec(op)) {
        first_exec = std::min(first_exec, (uint32_t)reinterpret_cast<const uc::ControlFlowExecInstruction&>(cf).address());
      }
      if (first_exec != 0xFFFFFFFF && i + 1 >= first_exec * 2 / 1) { cf_total = i + 1; break; }
      if (uc::DoesControlFlowOpcodeEndShader(op) && first_exec == 0xFFFFFFFF) { cf_total = i + 1; break; }
    }
    if (!cf_total) cf_total = std::min(cf_limit, first_exec == 0xFFFFFFFF ? cf_limit : first_exec * 2);
    cf_total = std::min(cf_total, cf_limit);
    // Forward conditional jumps that nest with each other and with loops become structured ifs (the skipped CF range
    // is the if body): the pc state machine kept every block behind a dynamic branch in one loop (no folding across
    // blocks, high register pressure; the lightmap PS F195DF3A was the heaviest GPU shader). Calls/returns, backward or
    // crossing jumps keep the state machine. NX_SHADERSM=1 = state machine for every shader with a jump (old output).
    static const bool force_sm = getenv("NX_SHADERSM") != nullptr;
    std::vector<uint32_t> close_at(cf_total + 1, 0);  // closing braces to emit before CF i (cf_total = shader end)
    {
      bool sm = false; std::vector<std::pair<uint32_t, uint32_t>> jumps;  // (from, to)
      std::vector<int> depth(cf_total + 1, 0); int d = 0;  // loop depth before CF i
      for (uint32_t i = 0; i < cf_total && !sm; ++i) {
        uc::ControlFlowInstruction cf; GetCf(i, cf); auto op = cf.opcode(); depth[i] = d;
        if (op == uc::ControlFlowOpcode::kCondCall || op == uc::ControlFlowOpcode::kReturn) sm = true;
        else if (op == uc::ControlFlowOpcode::kLoopStart) ++d;
        else if (op == uc::ControlFlowOpcode::kLoopEnd) { if (--d < 0) sm = true; }
        else if (op == uc::ControlFlowOpcode::kCondJmp) {
          if (force_sm) { sm = true; break; }
          uint32_t t = reinterpret_cast<const uc::ControlFlowCondJmpInstruction&>(cf).address();
          if (t <= i) sm = true; else jumps.push_back({i, std::min(t, cf_total)});
        }
      }
      depth[cf_total] = d;
      for (auto& [a, t] : jumps) if (!sm) {
        // the skipped range [a+1, t) must not leave or enter a loop: depth never below depth[a+1] and back to it at t
        int base = depth[a + 1];
        for (uint32_t k = a + 1; k <= t && !sm; ++k) if (depth[k] < base) sm = true;
        if (depth[t] != base) sm = true;
        for (auto& [b, u] : jumps) if (a < b && b < t && u > t) sm = true;  // crossing jump regions
      }
      if (sm) return RunSM(cf_total);
    }
    uint32_t open_regions = 0;
    bool ended = false;
    for (uint32_t i = 0; i < cf_total && !ended; ++i) {
      for (; close_at[i]; --close_at[i], --open_regions) { e.indent--; e.L("}"); }
      uc::ControlFlowInstruction cf; GetCf(i, cf);
      auto op = cf.opcode();
      switch (op) {
        case uc::ControlFlowOpcode::kCondJmp: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondJmpInstruction&>(cf);
          uint32_t t = std::min((uint32_t)x.address(), cf_total);
          if (t <= i + 1) break;
          std::string c;
          if (x.is_unconditional()) c = "true";
          else if (x.is_predicated()) c = x.condition() ? "p0" : "!p0";
          else { char b[160]; uint32_t ba = x.bool_address(); snprintf(b, sizeof b, "(((bc[%u][%u] >> %u) & 1u) == %uu)", ba >> 7, (ba >> 5) & 3, ba & 31, x.condition() ? 1 : 0); c = b; }
          e.L("if (!(%s)) {", c.c_str()); e.indent++;
          ++close_at[t]; ++open_regions;
        } break;
        case uc::ControlFlowOpcode::kNop: break;
        case uc::ControlFlowOpcode::kExec: case uc::ControlFlowOpcode::kExecEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowExecInstruction&>(cf);
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (op == uc::ControlFlowOpcode::kExecEnd) { if (open_regions || loop_depth) e.L("return;"); else ended = true; }
        } break;
        case uc::ControlFlowOpcode::kCondExec: case uc::ControlFlowOpcode::kCondExecEnd:
        case uc::ControlFlowOpcode::kCondExecPredClean: case uc::ControlFlowOpcode::kCondExecPredCleanEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondExecInstruction&>(cf);
          uint32_t b = x.bool_address();
          e.L("if (((bc[%u][%u] >> %u) & 1u) == %uu) {", b >> 7, (b >> 5) & 3, b & 31, x.condition() ? 1 : 0);
          e.indent++;
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (uc::DoesControlFlowOpcodeEndShader(op)) e.L("return;");
          e.indent--; e.L("}");
        } break;
        case uc::ControlFlowOpcode::kCondExecPred: case uc::ControlFlowOpcode::kCondExecPredEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondExecPredInstruction&>(cf);
          e.L("if (p0 == %s) {", x.condition() ? "true" : "false");
          e.indent++;
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (uc::DoesControlFlowOpcodeEndShader(op)) e.L("return;");
          e.indent--; e.L("}");
        } break;
        case uc::ControlFlowOpcode::kLoopStart: {
          auto& x = reinterpret_cast<const uc::ControlFlowLoopStartInstruction&>(cf);
          uint32_t id = x.loop_id();
          backflow = true;
          e.L("{ uint lcv%u = lc[%u][%u]; int lcount%u = lcv%u & 255; int lstart%u = (lcv%u >> 8) & 255; int lstep%u = (int)(lcv%u << 8) >> 24;",
              loop_depth, id >> 2, id & 3, loop_depth, loop_depth, loop_depth, loop_depth, loop_depth, loop_depth);
          e.indent++;
          e.L("int aL_save%u = aL;", loop_depth);
          e.L("[loop] for (int lit%u = 0; lit%u < lcount%u; ++lit%u) { aL = lstart%u + lit%u * lstep%u;", loop_depth, loop_depth, loop_depth, loop_depth, loop_depth, loop_depth, loop_depth);
          e.indent++;
          loop_depth++;
        } break;
        case uc::ControlFlowOpcode::kLoopEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowLoopEndInstruction&>(cf);
          if (!loop_depth) { err = "loop end without start"; return false; }
          if (x.is_predicated_break()) e.L("if (p0 == %s) break;", x.condition() ? "true" : "false");
          loop_depth--;
          e.indent--; e.L("}");
          e.L("aL = aL_save%u;", loop_depth);
          e.indent--; e.L("}");
        } break;
        case uc::ControlFlowOpcode::kAlloc: case uc::ControlFlowOpcode::kMarkVsFetchDone: break;
        default: err = "unsupported control flow (call/jump)"; return false;
      }
    }
    for (; open_regions; --open_regions) { e.indent--; e.L("}"); }
    if (loop_depth) { err = "unterminated loop"; return false; }
    return true;
  }

  // Generic control flow: program counter state machine (supports call/return/jmp/loops).
  bool RunSM(uint32_t cf_total) {
    backflow = true;
    e.L("int pc = 0; int csp = 0; int cstack[4] = {0,0,0,0}; int ld = 0; int lcnt[5], lstart[5], lstep[5], liter[5];");
    e.L("[loop] while (pc < %u) {", cf_total);
    e.indent++;
    auto cond_bool = [&](uint32_t b, bool c) {
      char buf[160]; snprintf(buf, sizeof buf, "(((bc[%u][%u] >> %u) & 1u) == %uu)", b >> 7, (b >> 5) & 3, b & 31, c ? 1 : 0); return std::string(buf); };
    auto cond_pred = [&](bool c) { return std::string(c ? "p0" : "!p0"); };
    for (uint32_t i = 0; i < cf_total; ++i) {
      uc::ControlFlowInstruction cf; GetCf(i, cf);
      auto op = cf.opcode();
      e.L("if (pc == %u) { int npc = %u;", i, i + 1);
      e.indent++;
      switch (op) {
        case uc::ControlFlowOpcode::kNop: case uc::ControlFlowOpcode::kAlloc: case uc::ControlFlowOpcode::kMarkVsFetchDone: break;
        case uc::ControlFlowOpcode::kExec: case uc::ControlFlowOpcode::kExecEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowExecInstruction&>(cf);
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (op == uc::ControlFlowOpcode::kExecEnd) e.L("npc = 0x7fffffff;");
        } break;
        case uc::ControlFlowOpcode::kCondExec: case uc::ControlFlowOpcode::kCondExecEnd:
        case uc::ControlFlowOpcode::kCondExecPredClean: case uc::ControlFlowOpcode::kCondExecPredCleanEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondExecInstruction&>(cf);
          e.L("if (%s) {", cond_bool(x.bool_address(), x.condition()).c_str()); e.indent++;
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (uc::DoesControlFlowOpcodeEndShader(op)) e.L("npc = 0x7fffffff;");
          e.indent--; e.L("}");
        } break;
        case uc::ControlFlowOpcode::kCondExecPred: case uc::ControlFlowOpcode::kCondExecPredEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondExecPredInstruction&>(cf);
          e.L("if (%s) {", cond_pred(x.condition()).c_str()); e.indent++;
          if (!ExecBody(x.address(), x.count(), x.sequence())) return false;
          if (uc::DoesControlFlowOpcodeEndShader(op)) e.L("npc = 0x7fffffff;");
          e.indent--; e.L("}");
        } break;
        case uc::ControlFlowOpcode::kLoopStart: {
          auto& x = reinterpret_cast<const uc::ControlFlowLoopStartInstruction&>(cf);
          uint32_t id = x.loop_id();
          e.L("{ uint v = lc[%u][%u]; ld++; lcnt[ld] = v & 255; lstart[ld] = (v >> 8) & 255; lstep[ld] = (int)(v << 8) >> 24; liter[ld] = 0; aL = lstart[ld];", id >> 2, id & 3);
          e.L("  if (lcnt[ld] == 0) { ld--; npc = %u; } }", x.address());
        } break;
        case uc::ControlFlowOpcode::kLoopEnd: {
          auto& x = reinterpret_cast<const uc::ControlFlowLoopEndInstruction&>(cf);
          e.L("if (ld > 0) { liter[ld]++; bool brk = %s;", x.is_predicated_break() ? cond_pred(x.condition()).c_str() : "false");
          e.L("  if (liter[ld] < lcnt[ld] && !brk) { aL = lstart[ld] + liter[ld] * lstep[ld]; npc = %u; } else ld--; }", x.address());
        } break;
        case uc::ControlFlowOpcode::kCondCall: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondCallInstruction&>(cf);
          std::string c = x.is_unconditional() ? "true" : (x.is_predicated() ? cond_pred(x.condition()) : cond_bool(x.bool_address(), x.condition()));
          e.L("if (%s && csp < 4) { cstack[csp] = %u; csp++; npc = %u; }", c.c_str(), i + 1, x.address());
        } break;
        case uc::ControlFlowOpcode::kReturn:
          e.L("if (csp > 0) { csp--; npc = cstack[csp]; }"); break;
        case uc::ControlFlowOpcode::kCondJmp: {
          auto& x = reinterpret_cast<const uc::ControlFlowCondJmpInstruction&>(cf);
          std::string c = x.is_unconditional() ? "true" : (x.is_predicated() ? cond_pred(x.condition()) : cond_bool(x.bool_address(), x.condition()));
          e.L("if (%s) { npc = %u; }", c.c_str(), x.address());
        } break;
        default: err = "unsupported control flow opcode"; return false;
      }
      e.L("pc = npc;");
      e.indent--; e.L("}");
    }
    e.indent--; e.L("}");
    return true;
  }

  void GetCf(uint32_t index, uc::ControlFlowInstruction& cf) {
    const uint32_t* p = &uc_words[3 * (index >> 1)];
    if (index & 1) { cf.dword_0 = (p[1] >> 16) | (p[2] << 16); cf.dword_1 = p[2] >> 16; }
    else { cf.dword_0 = p[0]; cf.dword_1 = p[1] & 0xFFFF; }
  }
};

const char* kPrelude = R"HLSL(
cbuffer XeConsts : register(b0) { float4 fc[256]; uint4 bc[2]; uint4 lc[8]; };
cbuffer XeMisc : register(b1) { float4 xe_misc0; float4 xe_misc1; float4 xe_misc2; float4 xe_misc3; };
cbuffer XeTex : register(b2) { uint4 tsw[4]; float4 xe_tsc[4]; };
float4 xswz(float4 v, uint s) {
  // Unsigned-biased components (bits 12..15): 2v-1. Integer num_format (bits 17..19): normalized -> raw integer.
  uint xb = (s >> 12) & 0xFu;
  [unroll] for (int b = 0; b < 4; ++b) if ((xb >> b) & 1u) v[b] = v[b] * 2.0 - 1.0;
  uint xi = (s >> 17) & 7u;
  if (xi != 0u) v *= (xi == 1u ? 127.0 : (xi == 2u ? 255.0 : (xi == 3u ? 32767.0 : (xi == 4u ? 65535.0 : 1023.0))));
  if (s & 0x10000u) v = v.xxxx;
  float4 o;
  [unroll] for (int i = 0; i < 4; ++i) {
    uint sel = (s >> (3 * i)) & 7u;
    o[i] = sel == 0u ? v.x : (sel == 1u ? v.y : (sel == 2u ? v.z : (sel == 3u ? v.w : (sel == 4u ? 0.0 : 1.0))));
  }
  // Fetch-constant exp_adjust (signed 6 bits at 20..25) follows sign/gamma conversion.
  int ea = ((int)(s << 6u)) >> 26;
  if (ea != 0) o *= ldexp(1.0, (float)ea);
  return o;
}
// Point-filtered fetch (tfetch with mag/min forced to point, as Xenia honours): exact texel Load with the fetch constant's
// address mode (tsw bits 26..28 = clamp_x, 29..31 = clamp_y; 0 wrap, 1 mirror, otherwise clamp).
int xaddr(int i, int n, uint m) {
  if (m == 0u) return ((i % n) + n) % n;
  if (m == 1u) { int p = ((i % (2 * n)) + 2 * n) % (2 * n); return p < n ? p : 2 * n - 1 - p; }
  return clamp(i, 0, n - 1);
}
// Resolution scale of a pixel-shader texture slot (XeTex xe_tsc, 1 unless bound to a scaled resolve): fetch
// offsets and unnormalized coordinates are in guest texels.
float xrs(uint slot) { return xe_tsc[slot >> 2u][slot & 3u]; }
float4 xpoint(Texture2D<float4> t, float2 uv, float2 off, uint s, float lod, bool unnorm, float k) {
  uint w, h, l; t.GetDimensions(0, w, h, l);
  uint lv = min((uint)max(round(lod), 0.0), l - 1u);
  t.GetDimensions(lv, w, h, l);
  int2 i = int2(floor(unnorm ? (uv + off) * k : uv * float2(w, h) + off * k));
  i.x = xaddr(i.x, (int)w, (s >> 26u) & 7u); i.y = xaddr(i.y, (int)h, (s >> 29u) & 7u);
  return t.Load(int3(i, lv));
}
static float4 r[64];
static float xe_texlod = 0;
static bool p0 = false;
static int a0 = 0;
static int aL = 0;
static float ps_ = 0;
static uint vf_addr = 0;
float4 xmul(float4 a, float4 b) { return ((a == 0) | (b == 0)) ? (float4)0 : a * b; }
float xmul(float a, float b) { return (a == 0 || b == 0) ? 0 : a * b; }
float4 xcube(float4 s) {
  float x = s.z, y = s.w, z = s.x;
  float ax = abs(x), ay = abs(y), az = abs(z);
  float4 o;
  if (az >= ax && az >= ay) { o = float4(-y, z < 0 ? -x : x, z, z < 0 ? 5 : 4); }
  else if (ay >= ax) { o = float4(y < 0 ? -z : z, x, y, y < 0 ? 3 : 2); }
  else { o = float4(-y, x < 0 ? z : -z, x, x < 0 ? 1 : 0); }
  o.z *= 2;
  return o;
}
// Xenos cube fetch coordinates are SC/TC in [1,2], followed by the face.
float3 xcube_direction(float3 c) {
  float2 st = c.xy * 2.0 - 3.0;
  uint face = min((uint)max(c.z, 0.0), 5u);
  if (face == 0u) return float3(1, -st.y, -st.x);
  if (face == 1u) return float3(-1, -st.y, st.x);
  if (face == 2u) return float3(st.x, 1, st.y);
  if (face == 3u) return float3(st.x, -1, -st.y);
  if (face == 4u) return float3(st.x, -st.y, 1);
  return float3(-st.x, -st.y, -1);
}
)HLSL";

}  // namespace

bool TranslateXenosShader(bool pixel, const uint32_t* ucode, uint32_t dwords, TranslatedShader& out) {
  out = {}; out.pixel = pixel;
  if (dwords < 3) { out.error = "too short"; return false; }
  Translator t(pixel, ucode, dwords, out);
  if (!t.Run()) { out.error = t.err.empty() ? "translation failed" : t.err; return false; }
  if (t.backflow && t.r0_written) for (auto& u : out.vfetch_use) u.direct = false;  // a loop may carry a later r0 write back
  std::string s = kPrelude;
  // Resource declarations.
  if (!pixel) {
    s += "cbuffer XeVf : register(b3) { uint4 xe_vfb[8]; uint4 xe_vfe[8]; };\n"
         "uint XeVfSwap(uint v, uint e) { if (e == 1u || e == 2u) v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); if (e == 2u || e == 3u) v = (v << 16) | (v >> 16); return v; }\n";
    for (size_t i = 0; i < out.vfetch_slots.size(); ++i) { char b[96]; snprintf(b, sizeof b, "ByteAddressBuffer vf%zu : register(t%zu);\n", i, i); s += b; }
    for (size_t i = 0; i < out.tex_slots.size(); ++i) {  // vertex texture fetch: textures at t16+i, samplers s0+i
      char b[160];
      const char* ty = out.tex_dims[i] == 0 ? "Texture2D<float4>" : (out.tex_dims[i] == 1 ? "Texture3D<float4>" : "TextureCube<float4>");
      snprintf(b, sizeof b, "%s tex%zu : register(t%zu);\nSamplerState smp%zu : register(s%zu);\n", ty, i, 16 + i, i, i); s += b;
    }
    s += "struct VSOut { float4 pos : SV_Position;\n";
    for (int i = 0; i < 18; ++i) { char b[64]; snprintf(b, sizeof b, "  float4 i%d : TEXCOORD%d;\n", i, i); s += b; }
    s += "};\n";
    // Motion vectors for the temporal upscaler: the body runs a second time with the previous frame's constants of the
    // same draw (b4) when xe_mv.x is set; xe_mv.yz = sub-pixel jitter (NDC). TEXCOORD16/17 = current/previous clip xyw.
    s += "cbuffer XePrev : register(b4) { float4 fcp[256]; };\ncbuffer XeMv : register(b5) { float4 xe_mv; };\n";
    s += "static float4 oi[16];\nstatic float4 opos;\n";
    s += "static float4 xe_eA;\nstatic float4 xe_eM[5];\nstatic uint xe_eMw;\n";
  } else {
    for (size_t i = 0; i < out.tex_slots.size(); ++i) {
      char b[160];
      const char* ty = out.tex_dims[i] == 0 ? "Texture2D<float4>" : (out.tex_dims[i] == 1 ? "Texture3D<float4>" : "TextureCube<float4>");
      snprintf(b, sizeof b, "%s tex%zu : register(t%zu);\nSamplerState smp%zu : register(s%zu);\n", ty, i, i, i, i); s += b;
    }
    s += "struct PSIn { float4 pos : SV_Position;\n";
    for (int i = 0; i < 18; ++i) { char b[64]; snprintf(b, sizeof b, "  float4 i%d : TEXCOORD%d;\n", i, i); s += b; }
    s += "};\nstruct PSOut {\n  float4 c0 : SV_Target0;\n  float4 c1 : SV_Target1;\n  float4 c2 : SV_Target2;\n  float4 c3 : SV_Target3;\n  float4 mv : SV_Target4;\n";
    if (out.writes_depth) s += "  float depth : SV_Depth;\n";
    s += "};\nstatic float4 oc[4];\nstatic float odepth;\n";
  }
  s += "void xe_main() {\n" + t.e.body + "}\n";
  if (!pixel) {
    std::string prev = t.e.body;  // same body reading the previous frame's float constants
    for (size_t k = 0; (k = prev.find("fc[", k)) != std::string::npos; k += 4) prev.replace(k, 3, "fcp[");
    s += "void xe_main_prev() {\n" + prev + "}\n";
    s += "void xe_init(uint vid) {\n  for (int k = 0; k < 64; ++k) r[k] = 0;\n  r[0] = float4((float)vid, 0, 0, 0);\n"
         "  if (xe_misc1.w > 0.5 && xe_misc1.w < 1.5) { uint gv = vid & 511u, L = (vid >> 9) & 31u, W = L + 1u; r[0] = float4((float)(vid >> 14), (float)(gv % W) / (float)L, (float)(gv / W) / (float)L, 0); r[1].x = 0; }\n"
         "  for (int j = 0; j < 16; ++j) oi[j] = 0;\n  opos = float4(0, 0, 0, 1);\n}\n";
    s += "VSOut main(uint vid : SV_VertexID) {\n  VSOut o;\n  float4 pc = 0;\n"
         "  [branch] if (xe_mv.x > 0.5) { xe_init(vid); xe_main_prev(); float wp = xe_misc1.x != 0 ? 1.0 : opos.w; pc = float4(opos.xy * xe_misc0.xy + xe_misc0.zw * wp, 0, wp); }\n"
         "  xe_init(vid);\n  xe_main();\n"
         "  float w_ = xe_misc1.x != 0 ? 1.0 : opos.w;\n  o.pos = float4(opos.xy * xe_misc0.xy + xe_misc0.zw * w_, opos.z * xe_misc1.y + xe_misc1.z * w_, w_);\n"
         "  o.i16 = float4(o.pos.xy, 0, w_); o.i17 = xe_mv.x > 0.5 ? pc : o.i16;\n  o.pos.xy += xe_mv.yz * w_;\n";
    for (int i = 0; i < 16; ++i) { char b[64]; snprintf(b, sizeof b, "  o.i%d = oi[%d];\n", i, i); s += b; }
    s += "  return o;\n}\n";
    if (out.memexport) {
      // Stream-out entry: same invocation, returns the raw eA/eM registers and the eM-written mask. The host packs and
      // stores them into guest memory exactly like Xenia's DxbcShaderTranslator::ExportToMemory.
      s += "struct MexOut { float4 pos : SV_Position; float4 a : MEXA; float4 m0 : MEXD0; float4 m1 : MEXD1; float4 m2 : MEXD2; float4 m3 : MEXD3; float4 m4 : MEXD4; uint w : MEXW; };\n"
           "MexOut mexmain(uint vid : SV_VertexID) {\n  MexOut o;\n  for (int k = 0; k < 64; ++k) r[k] = 0;\n  r[0] = float4((float)vid, 0, 0, 0);\n"
           "  for (int j = 0; j < 16; ++j) oi[j] = 0;\n  opos = float4(0, 0, 0, 1);\n"
           "  xe_eA = 0; xe_eMw = 0u; for (int q = 0; q < 5; ++q) xe_eM[q] = 0;\n  xe_main();\n"
           "  o.pos = float4(0, 0, 0, 1); o.a = xe_eA; o.m0 = xe_eM[0]; o.m1 = xe_eM[1]; o.m2 = xe_eM[2]; o.m3 = xe_eM[3]; o.m4 = xe_eM[4]; o.w = xe_eMw;\n"
           "  return o;\n}\n";
    }
  } else {
    s += "PSOut main(PSIn pin, bool front : SV_IsFrontFace) {\n  PSOut o;\n  for (int k = 0; k < 64; ++k) r[k] = 0;\n";
    for (int i = 0; i < 16; ++i) { char b[64]; snprintf(b, sizeof b, "  r[%d] = pin.i%d;\n", i, i); s += b; }
    // Pixel parameter register (param_pos < 16, see misc[8]): unrolled constant-index writes. A dynamic index made r[64]
    // an indexable temp in every pixel shader (scratch memory for every register access on the GPU).
    s += "  if (xe_misc2.x >= 0) { float2 xy = abs(floor(pin.pos.xy / max(xe_misc3.y, 1.0))); float4 pv = float4(front ? xy.x : -xy.x, xe_misc2.y > 0 ? -xy.y : xy.y, 0, 0); uint pr = (uint)xe_misc2.x; [unroll] for (uint k = 0; k < 16; ++k) if (pr == k) r[k] = pv; }\n"
         "  oc[0] = 0; oc[1] = 0; oc[2] = 0; oc[3] = 0; odepth = 0;\n  xe_main();\n"
         "  o.c0 = oc[0]; o.c1 = oc[1]; o.c2 = oc[2]; o.c3 = oc[3];\n"
         "  o.mv = float4((pin.i17.xy / (pin.i17.w != 0 ? pin.i17.w : 1.0) - pin.i16.xy / (pin.i16.w != 0 ? pin.i16.w : 1.0)) * float2(0.5, -0.5), 0, 0);\n";
    s += "  if (xe_misc1.w > 1.5 && xe_misc1.w < 2.5) { o.c0.rgb = round(saturate(o.c0.rgb) * 1023.0) / 1023.0; o.c0.a = round(saturate(o.c0.a) * 3.0) / 3.0; }\n";
    s += "  if (xe_misc2.z > 0.5) { float a = oc[0].w, rf = xe_misc2.w; uint f = (uint)(xe_misc2.z - 0.5); bool ok = f == 0 ? false : (f == 1 ? a < rf : (f == 2 ? a == rf : (f == 3 ? a <= rf : (f == 4 ? a > rf : (f == 5 ? a != rf : (f == 6 ? a >= rf : true)))))); if (!ok) discard; }\n";
    // Alpha to mask (RB_COLORCONTROL bit 4), Xenia's 1-sample path: per-pixel threshold 1 - offset/4 from the 2x2 dither offsets.
    s += "  if (xe_misc3.x > 0.5) { uint a2m = (uint)xe_misc3.x; uint2 pp = (uint2)(pin.pos.xy / max(xe_misc3.y, 1.0)); uint ix = ((pp.x & 1u) << 1) | (pp.y & 1u); if (!(oc[0].w >= 1.0 - (float)((a2m >> (ix * 2u)) & 3u) * 0.25)) discard; }\n";
    if (out.writes_depth) s += "  o.depth = odepth;\n";
    s += "  return o;\n}\n";
  }
  out.hlsl = std::move(s);
  return true;
}
}  // namespace nx
