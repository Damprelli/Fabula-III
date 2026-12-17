// Native runtime: XEX2 loader (retail key, AES-CBC, basic/raw compression). No emulator code involved.
#define NOMINMAX
#include "xex_loader.h"
#include <windows.h>
#include <bcrypt.h>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace nx {
namespace {
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

const uint8_t kRetailKey[16] = {0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3, 0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91};
const uint8_t kDevKey[16] = {0};

// AES-128 decrypt: ECB (single block) or CBC with zero IV over a buffer.
bool AesDecrypt(const uint8_t* key, bool cbc, const uint8_t* in, uint8_t* out, size_t len) {
  BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_KEY_HANDLE k = nullptr; bool ok = false;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
  BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)(cbc ? BCRYPT_CHAIN_MODE_CBC : BCRYPT_CHAIN_MODE_ECB),
                    (ULONG)((cbc ? wcslen(BCRYPT_CHAIN_MODE_CBC) : wcslen(BCRYPT_CHAIN_MODE_ECB)) + 1) * 2, 0);
  if (BCryptGenerateSymmetricKey(alg, &k, nullptr, 0, (PUCHAR)key, 16, 0) == 0) {
    uint8_t iv[16] = {0}; ULONG got = 0;
    ok = BCryptDecrypt(k, (PUCHAR)in, (ULONG)len, nullptr, cbc ? iv : nullptr, cbc ? 16 : 0, out, (ULONG)len, &got, 0) == 0;
    BCryptDestroyKey(k);
  }
  BCryptCloseAlgorithmProvider(alg, 0);
  return ok;
}
}  // namespace

bool LoadXexImage(const std::wstring& path, XexImage& out, std::string& error) {
  std::ifstream f(path, std::ios::binary);
  if (!f) { error = "cannot open XEX"; return false; }
  f.seekg(0, std::ios::end); std::vector<uint8_t> x((size_t)f.tellg()); f.seekg(0); f.read((char*)x.data(), x.size());
  if (x.size() < 0x1000 || memcmp(x.data(), "XEX2", 4) != 0) { error = "not an XEX2 file"; return false; }
  uint32_t header_size = be32(&x[8]), sec_off = be32(&x[0x10]), opt_count = be32(&x[0x14]);
  uint32_t file_info = 0;
  out = {};
  for (uint32_t i = 0; i < opt_count; i++) {
    uint32_t key = be32(&x[0x18 + i * 8]), val = be32(&x[0x1C + i * 8]);
    if (key == 0x3FF) file_info = val;
    else if (key == 0x10201) out.base = val;
    else if (key == 0x10100) out.entry = val;
  }
  if (!file_info || !out.base) { error = "missing XEX headers"; return false; }
  uint32_t info_size = be32(&x[file_info]);
  uint16_t enc = be16(&x[file_info + 4]), comp = be16(&x[file_info + 6]);
  if (comp != 1 && comp != 0) { error = "unsupported XEX compression (only none/basic)"; return false; }
  // Security info: aes key at +0x150, page descriptor count at +0x180, descriptors (24 bytes) from +0x184.
  const uint8_t* sec = &x[sec_off];
  uint32_t page_count = be32(sec + 0x180);
  uint32_t total = 0;
  for (uint32_t i = 0; i < page_count; i++) total += (be32(sec + 0x184 + i * 24) >> 4) * 0x10000;
  out.image.assign(total, 0);
  const uint8_t* data = &x[header_size];
  size_t data_len = x.size() - header_size;

  std::vector<uint8_t> plain(data_len);
  if (enc == 1) {
    uint8_t session[16];
    bool done = false;
    for (int attempt = 0; attempt < 2 && !done; attempt++) {
      if (!AesDecrypt(attempt ? kDevKey : kRetailKey, false, sec + 336, session, 16)) { error = "AES failure"; return false; }
      if (!AesDecrypt(session, true, data, plain.data(), data_len & ~15ull)) { error = "AES failure"; return false; }
      // Validate: first block of basic-compressed image or an MZ header.
      const uint8_t* first = plain.data();
      done = (comp == 1) ? true : (first[0] == 'M' && first[1] == 'Z');
      if (done && comp == 1) {
        // basic: first data block should start with 'MZ'.
        done = first[0] == 'M' && first[1] == 'Z';
      }
    }
    if (!done) { error = "XEX decryption validation failed"; return false; }
  } else memcpy(plain.data(), data, data_len);

  if (comp == 0) { memcpy(out.image.data(), plain.data(), std::min(plain.size(), out.image.size())); return true; }
  uint32_t blocks = (info_size - 8) / 8;
  const uint8_t* p = plain.data(); uint8_t* d = out.image.data();
  for (uint32_t b = 0; b < blocks; b++) {
    uint32_t dsz = be32(&x[file_info + 8 + b * 8]), zsz = be32(&x[file_info + 12 + b * 8]);
    if ((size_t)(d - out.image.data()) + dsz > out.image.size() || (size_t)(p - plain.data()) + dsz > plain.size()) { error = "XEX block overflow"; return false; }
    memcpy(d, p, dsz); p += dsz; d += dsz + zsz;
  }
  return true;
}

}  // namespace nx
