// Native runtime: ExGetXConfigSetting (console configuration values).
#include "kernel.h"
using namespace nx;
#define A(n) ctx.r##n

namespace nx { uint32_t g_user_language = 1, g_user_country = 103; }   // 1 = English, 103 = USA

NX_IMPORT(ExGetXConfigSetting) {   // (category, setting, buffer, buffer_size, required_size_ptr)
  uint16_t category = (uint16_t)A(3).u32, setting = (uint16_t)A(4).u32, bsize = (uint16_t)A(6).u32;
  uint32_t buf = A(5).u32, req = A(7).u32;
  uint8_t v[4] = {}; uint16_t size = 0;
  auto be32 = [&](uint32_t x) { size = 4; v[0] = x >> 24; v[1] = x >> 16; v[2] = x >> 8; v[3] = (uint8_t)x; };
  X_STATUS st = X_STATUS_SUCCESS;
  if (category == 2) {
    if (setting == 2) be32(0x00001000); else st = 0xC00000F0;
  } else if (category == 3) {
    switch (setting) {
      case 1: case 2: case 3: case 4: case 5: case 6: case 7: be32(0); break;
      case 9: be32(g_user_language); break;
      case 10: be32(0x00040000); break;
      case 11: be32(0x00010001); break;
      case 12: be32(0x40); break;
      case 14: size = 1; v[0] = (uint8_t)g_user_country; break;
      case 25: size = 1; v[0] = 3; break;
      default: st = 0xC00000F0;
    }
  } else st = 0xC00000EF;
  if (st == X_STATUS_SUCCESS) {
    if (buf) { if (bsize < size) st = X_STATUS_BUFFER_TOO_SMALL; else memcpy(host(buf), v, size); }
    else if (bsize) st = 0xC00000F1;
  }
  if (req) wr16(req, size);
  ctx.r3.u64 = st;
}
