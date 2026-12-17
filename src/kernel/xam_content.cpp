// Native runtime: XAM content (save games / cache), enumerators, overlapped completion, simple UI stubs.
#define NOMINMAX
#include "kernel.h"
#include "vfs.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>

using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }


namespace nx { extern std::wstring g_user_dir; }
namespace {
constexpr uint32_t E_SUCCESS = 0, E_PATH_NOT_FOUND = 3, E_ACCESS_DENIED = 5, E_NO_MORE_FILES = 0x12, E_INVALID_PARAM = 0x57,
                   E_ALREADY_EXISTS = 0xB7, E_IO_INCOMPLETE = 0x3E4, E_IO_PENDING = 0x3E5;
constexpr uint32_t kContentDataSize = 0x134;   // XCONTENT_DATA: device(4) type(4) display_name wchar[128] file_name char[42] +pad

void OverlappedComplete(uint32_t ov, uint32_t result, uint32_t length, uint32_t ext) {
  wr32(ov + 0, result); wr32(ov + 4, length); wr32(ov + 0x18, ext);
  uint32_t ev = rd32(ov + 0xC);
  if (ev) { auto o = LookupHandle(ev); if (o && o->type == KType::Event) SetEvent(static_cast<KEvent*>(o.get())); }
}
uint32_t Hresult(uint32_t win32) { return win32 ? (0x80070000u | (win32 & 0xFFFF)) : 0; }

struct ContentRoot { std::wstring dir; };
std::mutex g_cmu; std::map<std::string, ContentRoot> g_roots;

// Content (saves) in the Xenia/ReX layout, shared with Fable3-ReX: Documents\fable_3\<xuid>\<title>\<type>\<name>\ with the
// XCONTENT_DATA in Headers\<type>\<name>.header. NX_SAVEDIR=<dir> replaces Documents\fable_3\<xuid>\<title> (test runs).
std::wstring SaveBase() {
  static std::wstring base = [] {
    if (const wchar_t* e = _wgetenv(L"NX_SAVEDIR")) return std::wstring(e);
    wchar_t docs[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs))) return g_user_dir + L"\\content";
    return std::wstring(docs) + L"\\fable_3\\B13EBABEBABEBABE\\4D5308D6";
  }();
  return base;
}
std::wstring Hex8(uint32_t v) { wchar_t t[16]; swprintf(t, 16, L"%08X", v); return t; }
std::wstring ContentDir(uint32_t type, const std::string& file_name) {
  std::wstring f(file_name.begin(), file_name.end());
  return SaveBase() + L"\\" + Hex8(type) + L"\\" + f;
}
std::wstring TypeDir(uint32_t type) { return SaveBase() + L"\\" + Hex8(type); }
std::wstring HeaderDir(uint32_t type) { return SaveBase() + L"\\Headers\\" + Hex8(type); }
void MakeDirs(const std::wstring& d) { for (size_t i = 3; i < d.size(); i++) if (d[i] == L'\\') CreateDirectoryW(d.substr(0, i).c_str(), nullptr); CreateDirectoryW(d.c_str(), nullptr); }

struct KEnum : KObject {
  KEnum() : KObject(KType::Other) {}
  std::vector<std::vector<uint8_t>> items; size_t pos = 0; uint32_t per_enum = 0, item_size = 0;
};
}  // namespace

namespace nx { std::wstring g_user_dir; }   // set by RuntimeInit

static void ContentCreate(PPCContext& ctx, const std::string& root, uint32_t data, uint32_t flags, uint32_t disp_ptr,
                          uint32_t lic_ptr, uint32_t ov) {
  uint32_t type = rd32(data + 4);
  std::string fname = GuestString(data + 0x108, 42);
  std::wstring dir = ContentDir(type, fname);
  bool exists = GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES;
  uint32_t result = E_SUCCESS, disposition = 0;
  switch (flags & 0xF) {
    case 1: if (exists) result = E_ALREADY_EXISTS; else disposition = 1; break;
    case 2: disposition = 1; break;
    case 3: if (!exists) result = E_PATH_NOT_FOUND; else disposition = 2; break;
    case 4: disposition = exists ? 2 : 1; break;
    case 5: if (!exists) result = E_PATH_NOT_FOUND; else disposition = 1; break;
    default: result = E_INVALID_PARAM; break;
  }
  if (result == E_SUCCESS) {
    if (disposition == 1) {
      MakeDirs(dir);
      // Header (as Xenia: XCONTENT_DATA, pad, creator XUID, title id; big-endian) so the enumerator lists this save later.
      std::wstring hd = HeaderDir(type); MakeDirs(hd);
      std::wstring f(fname.begin(), fname.end());
      uint8_t hdr[0x148] = {}; memcpy(hdr, host(data), kContentDataSize);
      const uint8_t tail[12] = {0xB1, 0x3E, 0xBA, 0xBE, 0xBA, 0xBE, 0xBA, 0xBE, 0x4D, 0x53, 0x08, 0xD6}; memcpy(hdr + 0x138, tail, 12);
      HANDLE h = CreateFileW((hd + L"\\" + f + L".header").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
      if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, hdr, sizeof hdr, &w, nullptr); CloseHandle(h); }
    }
    { std::lock_guard lk(g_cmu); g_roots[root] = {dir}; }
    VfsMount(root, dir);
    if (lic_ptr) wr32(lic_ptr, 0xFFFFFFFF);
  }
  if (disp_ptr) wr32(disp_ptr, disposition);
  { static int n = 0; if (n++ < 60) Log("nx: XamContentCreateEx root='%s' type=%08X file='%s' flags=%08X -> result=%u disposition=%u ov=%08X", root.c_str(), type, fname.c_str(), flags, result, disposition, ov); }
  if (ov) { OverlappedComplete(ov, result, disposition, Hresult(result)); ret(ctx, E_IO_PENDING); }
  else ret(ctx, result);
}
NX_IMPORT(XamContentCreateEx) {
  // (user, root_name, content_data, flags, disposition_ptr, license_mask_ptr, cache_size, content_size(64), overlapped)
  ContentCreate(ctx, GuestString(A(4).u32), A(5).u32, A(6).u32, A(7).u32, A(8).u32, rd32(ctx.r1.u32 + 0x54));  // ov = 1st stack arg
}
// XAM exports the game resolves at run time through XexGetModuleHandle("xam.xex") + XexGetProcedureAddress (Fable III uses
// them for its save list and to open saves). As Xenia xam_content.cc / xam_content_aggregate.cc.
NX_IMPORT(XamContentCreateInternal) {
  // (root_name, content_data (XCONTENT_DATA_INTERNAL), flags, disposition_ptr, license_mask_ptr, cache_size, content_size(64), overlapped)
  if (!rd8(A(4).u32 + 0x108)) { ret(ctx, 0x7B); return; }   // X_ERROR_INVALID_NAME
  ContentCreate(ctx, GuestString(A(3).u32), A(4).u32, A(5).u32, A(6).u32, A(7).u32, A(10).u32);
}
NX_IMPORT(XamContentAggregateCreateEnumerator) {   // (xuid(64), device_id, content_type, title_id, handle_out)
  uint32_t dev = A(4).u32, type = A(5).u32, out = A(7).u32;
  if (!out || (dev && dev != 1 && dev != 2)) { ret(ctx, 0x80070057); return; }
  // XCONTENT_DATA_AGGREGATE (0x148: XCONTENT_DATA, pad, xuid, title id) = the whole .header file; one item per XamEnumerate.
  auto e = std::make_shared<KEnum>(); e->per_enum = 1; e->item_size = 0x148;
  if (dev != 2) {
    std::wstring td = HeaderDir(type); WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((td + L"\\*.header").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        std::wstring name = fd.cFileName; name.resize(name.size() - 7);
        if (GetFileAttributesW((TypeDir(type) + L"\\" + name).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        HANDLE f = CreateFileW((td + L"\\" + fd.cFileName).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        std::vector<uint8_t> d(0x148); DWORD r = 0; ReadFile(f, d.data(), 0x148, &r, nullptr); CloseHandle(f);
        if (r < kContentDataSize) continue;
        static const uint8_t tail[12] = {0xB1, 0x3E, 0xBA, 0xBE, 0xBA, 0xBE, 0xBA, 0xBE, 0x4D, 0x53, 0x08, 0xD6};
        if (r < 0x148) { memset(d.data() + kContentDataSize, 0, 0x148 - kContentDataSize); memcpy(d.data() + 0x138, tail, 12); }
        e->items.push_back(std::move(d));
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  { static int n = 0; if (n++ < 20) Log("nx: XamContentAggregateCreateEnumerator device=%08X type=%08X found=%zu", dev, type, e->items.size()); }
  wr32(out, AddHandle(e)); ret(ctx, 0);
}
extern "C" void __imp__XamContentCreateInternal(PPCContext&, uint8_t*);
extern "C" void __imp__XamContentAggregateCreateEnumerator(PPCContext&, uint8_t*);
namespace nx {
// Guest address of a host-implemented xam.xex export (slots in the function table's thunk reserve), 0 if not provided.
uint32_t XamExportAddress(uint32_t ordinal) {
  PPCFunc* f = nullptr; uint32_t slot = 0;
  switch (ordinal) {
    case 625: f = __imp__XamContentCreateInternal; slot = 0; break;
    case 633: f = __imp__XamContentAggregateCreateEnumerator; slot = 1; break;
    default: return 0;
  }
  uint32_t addr = (uint32_t)(kCodeBase + kCodeSize) + slot * 4;
  *reinterpret_cast<PPCFunc**>(host((uint32_t)(kImageBase + kImageSize)) + (uint64_t)(addr - kCodeBase) * 2) = f;
  return addr;
}
}  // namespace nx
NX_IMPORT(XamContentClose) {   // (root_name, overlapped)
  std::string root = GuestString(A(3).u32);
  { static int n = 0; if (n++ < 60) Log("nx: XamContentClose root='%s'", root.c_str()); }
  { std::lock_guard lk(g_cmu); g_roots.erase(root); }
  uint32_t ov = A(4).u32;
  if (ov) { OverlappedComplete(ov, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0);
}
NX_IMPORT(XamContentFlush) { uint32_t ov = A(4).u32; if (ov) { OverlappedComplete(ov, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0); }
NX_IMPORT(XamContentGetCreator) {   // (user, content_data, is_creator_ptr, xuid_ptr, overlapped)
  wr32(A(5).u32, 1); if (A(6).u32) wr64(A(6).u32, 0xB13EBABEBABEBABEull);
  if (A(7).u32) { OverlappedComplete(A(7).u32, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0);
}
NX_IMPORT(XamContentGetDeviceState) { if (A(4).u32) { OverlappedComplete(A(4).u32, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0); }
NX_IMPORT(XamContentGetDeviceData) {   // (device_id, device_data_ptr)
  uint32_t p = A(4).u32; memset(host(p), 0, 0x50);
  wr32(p, A(3).u32); wr32(p + 4, 1);                       // device_type HDD
  wr64(p + 8, 0x40000000ull * 64); wr64(p + 16, 0x40000000ull * 64);   // total / free bytes
  ret(ctx, 0);
}
NX_IMPORT(XamContentCreateEnumerator) {
  // (user, device_id, content_type, content_flags, items_per_enumerate, buffer_size_ptr, handle_out)
  uint32_t type = A(5).u32, per = A(7).u32, bsz = A(8).u32, out = A(9).u32;
  auto e = std::make_shared<KEnum>(); e->per_enum = per; e->item_size = kContentDataSize;
  std::wstring td = HeaderDir(type); WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((td + L"\\*.header").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      std::wstring name = fd.cFileName; name.resize(name.size() - 7);  // content folder must exist too
      if (GetFileAttributesW((TypeDir(type) + L"\\" + name).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
      std::wstring path = td + L"\\" + fd.cFileName; HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
      if (f == INVALID_HANDLE_VALUE) continue;
      std::vector<uint8_t> d(kContentDataSize); DWORD r = 0; ReadFile(f, d.data(), kContentDataSize, &r, nullptr); CloseHandle(f);
      if (r == kContentDataSize) e->items.push_back(std::move(d));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  { static int n = 0; if (n++ < 20) Log("nx: XamContentCreateEnumerator device=%08X type=%08X found=%zu", A(4).u32, type, e->items.size()); }
  if (bsz) wr32(bsz, kContentDataSize * per);
  wr32(out, AddHandle(e)); ret(ctx, 0);
}
NX_IMPORT(XamEnumerate) {   // (handle, flags, buffer, buffer_size, items_returned_ptr, overlapped)
  auto o = LookupHandle(A(3).u32);
  if (!o || o->type != KType::Other) { ret(ctx, 6); return; }   // ERROR_INVALID_HANDLE
  auto* e = static_cast<KEnum*>(o.get());
  uint32_t buf = A(5).u32, ret_ptr = A(7).u32, ov = A(8).u32;
  uint32_t n = 0;
  while (e->pos < e->items.size() && n < e->per_enum) { memcpy(host(buf + n * e->item_size), e->items[e->pos].data(), e->item_size); e->pos++; n++; }
  uint32_t result = n ? E_SUCCESS : E_NO_MORE_FILES;
  { static int k = 0; if (k++ < 60) Log("nx: XamEnumerate handle=%08X items=%u result=%u buf_size=%u ov=%08X", A(3).u32, n, result, A(6).u32, ov); }
  if (ov) { OverlappedComplete(ov, result, n, Hresult(result)); ret(ctx, E_IO_PENDING); }
  else { if (ret_ptr) wr32(ret_ptr, n); ret(ctx, result); }
}
NX_IMPORT(XamCreateEnumeratorHandle) { ret(ctx, 0); }
NX_IMPORT(XamGetPrivateEnumStructureFromHandle) { ret(ctx, 0); }
NX_IMPORT(XamGetOverlappedResult) {   // (overlapped, length_ptr, wait)
  uint32_t ov = A(3).u32;
  uint32_t r = rd32(ov);
  if (A(4).u32) wr32(A(4).u32, rd32(ov + 4));
  ret(ctx, r);
}
NX_IMPORT(XamShowDeviceSelectorUI) {   // (user, content_type, flags, size(64), device_id_ptr, overlapped)
  if (A(7).u32) wr32(A(7).u32, 1);
  if (A(8).u32) { OverlappedComplete(A(8).u32, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0);
}
NX_IMPORT(XamShowMessageBoxUI) {   // answer "first button", complete immediately
  uint32_t result_ptr = A(10).u32, ov = rd32(ctx.r1.u32 + 0x54);
  if (result_ptr) wr32(result_ptr, 0);
  if (ov) { OverlappedComplete(ov, 0, 0, 0); ret(ctx, E_IO_PENDING); } else ret(ctx, 0);
}
NX_IMPORT(XamShowMessageBoxUIEx) { __imp__XamShowMessageBoxUI(ctx, base); }
NX_IMPORT(XamShowSigninUI) { ret(ctx, 0); }
NX_IMPORT(XamShowKeyboardUI) { ret(ctx, E_INVALID_PARAM); }
NX_IMPORT(XamShowGamerCardUIForXUID) { ret(ctx, 0); }
NX_IMPORT(XamShowMarketplaceUI) { ret(ctx, 0); }
NX_IMPORT(XamShowMarketplaceDownloadItemsUI) { ret(ctx, 0); }
NX_IMPORT(XamShowGameInviteUI) { ret(ctx, 0); }
NX_IMPORT(XamShowDirtyDiscErrorUI) { ret(ctx, 0); }

// ---- Imports that complete an overlapped (were "return 0" stubs: a caller waiting on the overlapped never resumed).
namespace nx { uint32_t XamEmptyEnumerator(uint32_t item_size, uint32_t per) { auto e = std::make_shared<KEnum>(); e->item_size = item_size; e->per_enum = per ? per : 1; return AddHandle(e); } }
// XMsg requests to system apps (Xenia app_manager): XGI (0xFB: context, properties, achievements, sessions) succeeds,
// other apps are undefined -> X_E_INVALIDARG; the overlapped is completed with the result in both cases.
static void XMsgStart(PPCContext& ctx, uint32_t app, uint32_t msg, uint32_t ov) {
  { static int n = 0; if (n++ < 40) Log("nx: XMsgStartIORequest app=%08X msg=%08X ov=%08X", app, msg, ov); }
  uint32_t result = app == 0xFB ? 0 : 0x80070057;
  if (ov) { OverlappedComplete(ov, result, 0, result); ret(ctx, E_IO_PENDING); } else ret(ctx, result);
}
NX_IMPORT(XMsgStartIORequest) { XMsgStart(ctx, A(3).u32, A(4).u32, A(5).u32); }     // (app, msg, overlapped, buffer, length)
NX_IMPORT(XMsgStartIORequestEx) { XMsgStart(ctx, A(3).u32, A(4).u32, A(5).u32); }   // (+ task args)
NX_IMPORT(XMsgInProcessCall) {   // (app, msg, arg1, arg2)
  { static int n = 0; if (n++ < 40) Log("nx: XMsgInProcessCall app=%08X msg=%08X", A(3).u32, A(4).u32); }
  ret(ctx, A(3).u32 == 0xFB ? 0 : 0x80070057);
}
NX_IMPORT(XamUserCreateAchievementEnumerator) {   // (title, user, xuid, flags, offset, count, buffer_size_ptr, handle_ptr): empty list
  uint32_t count = A(8).u32, bsz = A(9).u32, hp = A(10).u32;
  if (!count || !bsz || !hp) { ret(ctx, E_INVALID_PARAM); return; }
  uint32_t entry = 0x24 + ((A(6).u32 & 7) ? 0x1000 : 0);
  wr32(bsz, entry * count); wr32(hp, XamEmptyEnumerator(entry, count)); ret(ctx, 0);
}
NX_IMPORT(XamUserGetDeviceContext) {   // (user_index, device_type, out): as Xenia, the user index for a signed-in user
  uint32_t user = A(3).u32, out = A(5).u32;
  if (out) wr32(out, 0);
  if (user == 0 || (user & 0xFF) == 0xFF) { if (out) wr32(out, user); ret(ctx, 0); } else ret(ctx, 0x80070525);
}
