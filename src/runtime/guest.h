// Native runtime: guest-memory helpers shared by kernel modules.
#pragma once
#include <rex/ppc.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "../core/memory.h"

namespace nx { void NoteImport(const char* n, uint32_t lr, uint32_t r1); }
#define NX_IMPORT(name)   static void nximpl_##name(PPCContext&, uint8_t*);   extern "C" void __imp__##name(PPCContext& c_, uint8_t* b_) { nx::NoteImport(#name, (uint32_t)c_.lr, (uint32_t)c_.r1.u32); nximpl_##name(c_, b_); }   static void nximpl_##name(PPCContext& ctx, uint8_t* base)

namespace nx {

constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0x16D0000ull;
constexpr uint64_t kCodeBase = 0x82170000ull, kCodeSize = 0x10DD6C0ull, kThunkReserve = 0x10000ull;
using X_STATUS = uint32_t;
constexpr X_STATUS X_STATUS_SUCCESS = 0x00000000;
constexpr X_STATUS X_STATUS_WAIT_0 = 0x00000000;
constexpr X_STATUS X_STATUS_ABANDONED_WAIT_0 = 0x00000080;
constexpr X_STATUS X_STATUS_USER_APC = 0x000000C0;
constexpr X_STATUS X_STATUS_TIMEOUT = 0x00000102;
constexpr X_STATUS X_STATUS_PENDING = 0x00000103;
constexpr X_STATUS X_STATUS_UNSUCCESSFUL = 0xC0000001;
constexpr X_STATUS X_STATUS_NOT_IMPLEMENTED = 0xC0000002;
constexpr X_STATUS X_STATUS_INVALID_HANDLE = 0xC0000008;
constexpr X_STATUS X_STATUS_INVALID_PARAMETER = 0xC000000D;
constexpr X_STATUS X_STATUS_NO_SUCH_DEVICE = 0xC000000E;
constexpr X_STATUS X_STATUS_NO_SUCH_FILE = 0xC000000F;
constexpr X_STATUS X_STATUS_INVALID_DEVICE_REQUEST = 0xC0000010;
constexpr X_STATUS X_STATUS_END_OF_FILE = 0xC0000011;
constexpr X_STATUS X_STATUS_NO_MEMORY = 0xC0000017;
constexpr X_STATUS X_STATUS_ACCESS_DENIED = 0xC0000022;
constexpr X_STATUS X_STATUS_BUFFER_TOO_SMALL = 0xC0000023;
constexpr X_STATUS X_STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr X_STATUS X_STATUS_OBJECT_NAME_COLLISION = 0xC0000035;
constexpr X_STATUS X_STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003A;
constexpr X_STATUS X_STATUS_NOT_FOUND = 0xC0000225;
constexpr X_STATUS X_STATUS_NO_MORE_FILES = 0x80000006;

inline uint8_t* host(uint32_t a) { return GetMemory().Translate(a); }
inline uint32_t rd32(uint32_t a) { return __builtin_bswap32(*(volatile uint32_t*)host(a)); }
inline uint16_t rd16(uint32_t a) { return __builtin_bswap16(*(volatile uint16_t*)host(a)); }
inline uint8_t rd8(uint32_t a) { return *(volatile uint8_t*)host(a); }
inline uint64_t rd64(uint32_t a) { return __builtin_bswap64(*(volatile uint64_t*)host(a)); }
inline void wr32(uint32_t a, uint32_t v) { *(volatile uint32_t*)host(a) = __builtin_bswap32(v); }
inline void wr16(uint32_t a, uint16_t v) { *(volatile uint16_t*)host(a) = __builtin_bswap16(v); }
inline void wr8(uint32_t a, uint8_t v) { *(volatile uint8_t*)host(a) = v; }
inline void wr64(uint32_t a, uint64_t v) { *(volatile uint64_t*)host(a) = __builtin_bswap64(v); }
inline void wr32_opt(uint32_t a, uint32_t v) { if (a) wr32(a, v); }

void Log(const char* fmt, ...);
[[noreturn]] void Fatal(const char* fmt, ...);
std::string GuestString(uint32_t addr, uint32_t max = 4096);   // NUL-terminated C string
std::string GuestAnsiString(uint32_t ansi_string_ptr);         // ANSI_STRING {u16 len,u16 max,u32 buf}
std::u16string GuestUnicodeString(uint32_t uni_string_ptr);    // UNICODE_STRING
std::string Utf16ToUtf8(const std::u16string& s);

}  // namespace nx
