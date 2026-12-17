// Native runtime: file system imports (Nt*File, Io*) over the host file system.
#define NOMINMAX
#include <map>
#include <mutex>
#include "kernel.h"
#include "vfs.h"
#include <windows.h>
#include <algorithm>

using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

namespace nx {

// ------------------------------------------------------------------ virtual file system
static std::mutex g_vfs_mu;
static std::map<std::string, std::wstring> g_mounts;   // lowercase "game:" -> host dir

void VfsMount(const std::string& name, const std::wstring& host_dir) {
  std::lock_guard lk(g_vfs_mu);
  std::string n = name; for (auto& c : n) c = (char)tolower(c);
  if (!n.empty() && n.back() != ':') n.push_back(':');
  g_mounts[n] = host_dir;
}

// Returns host path, or empty if the path is on no known device.
std::wstring VfsResolve(std::string path) {
  for (auto& c : path) { c = (char)tolower(c); if (c == '/') c = '\\'; }
  if (path.rfind("\\??\\", 0) == 0) path = path.substr(4);
  // "\Device\Cdrom0\x", "\Device\Harddisk0\Partition1\x"
  auto strip = [&](const char* prefix, const char* mount) -> bool {
    if (path.rfind(prefix, 0) == 0) { path = std::string(mount) + path.substr(strlen(prefix)); return true; }
    return false;
  };
  strip("\\device\\cdrom0", "game:") || strip("\\device\\harddisk0\\partition1", "hdd:") ||
      strip("\\device\\harddisk0\\cache0", "cache0:") || strip("\\device\\harddisk0\\cache1", "cache1:");
  size_t colon = path.find(':');
  if (colon == std::string::npos) return {};
  std::string drive = path.substr(0, colon + 1), rest = path.substr(colon + 1);
  std::wstring root;
  {
    std::lock_guard lk(g_vfs_mu);
    auto it = g_mounts.find(drive);
    if (it == g_mounts.end() && drive == "d:") it = g_mounts.find("game:");
    if (it == g_mounts.end()) return {};
    root = it->second;
  }
  std::wstring w;
  for (char ch : rest) w.push_back(ch == '\\' ? L'\\' : (wchar_t)(uint8_t)ch);
  return root + w;
}

// ------------------------------------------------------------------ file objects
struct KFile : KObject {
  KFile() : KObject(KType::File) {}
  ~KFile() override { if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h); if (find != INVALID_HANDLE_VALUE) FindClose(find); }
  HANDLE h = INVALID_HANDLE_VALUE;
  std::wstring path;
  bool is_dir = false;
  HANDLE find = INVALID_HANDLE_VALUE;
  bool find_done = false;
  WIN32_FIND_DATAW fd{};
  bool have_fd = false;
  uint64_t pos = 0;
};

}  // namespace nx

static void IoStatus(uint32_t iosb, X_STATUS st, uint32_t info) {
  if (!iosb) return;
  wr32(iosb, st); wr32(iosb + 4, info);
}
static uint64_t FtToU64(const FILETIME& f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

static X_STATUS DoCreate(uint32_t handle_ptr, uint32_t access, uint32_t objattr, uint32_t iosb,
                         uint32_t disposition, uint32_t options) {
  uint32_t name_ptr = rd32(objattr + 4);
  std::string name = GuestAnsiString(name_ptr);
  std::wstring path = VfsResolve(name);
  if (path.empty()) { Log("nx: NtCreateFile unresolved path '%s'", name.c_str()); IoStatus(iosb, X_STATUS_NO_SUCH_FILE, 0); return X_STATUS_NO_SUCH_FILE; }
  while (path.size() > 1 && path.back() == L'\\') path.pop_back();
  DWORD attrs = GetFileAttributesW(path.c_str());
  bool exists = attrs != INVALID_FILE_ATTRIBUTES, is_dir = exists && (attrs & FILE_ATTRIBUTE_DIRECTORY);
  auto f = std::make_shared<KFile>();
  f->path = path;
  bool want_dir = (options & 1) != 0;   // FILE_DIRECTORY_FILE
  if (is_dir || want_dir) {
    if (!exists) {
      if (disposition == 1) { IoStatus(iosb, X_STATUS_OBJECT_NAME_NOT_FOUND, 0); return X_STATUS_OBJECT_NAME_NOT_FOUND; }
      CreateDirectoryW(path.c_str(), nullptr);
    }
    f->is_dir = true;
    wr32_opt(handle_ptr, AddHandle(f)); IoStatus(iosb, X_STATUS_SUCCESS, exists ? 1 : 2); return X_STATUS_SUCCESS;
  }
  DWORD da = 0, cd;
  if (access & (0x80000000 | 0x00000001 | 0x00020000 | 0x00120089)) da |= GENERIC_READ;
  if (access & (0x40000000 | 0x00000002 | 0x00120116 | 0x00000004)) da |= GENERIC_WRITE;
  if (!da) da = GENERIC_READ;
  switch (disposition) {
    case 0: cd = CREATE_ALWAYS; break;      // supersede
    case 1: cd = OPEN_EXISTING; break;
    case 2: cd = CREATE_NEW; break;
    case 3: cd = OPEN_ALWAYS; break;
    case 4: cd = TRUNCATE_EXISTING; break;
    default: cd = CREATE_ALWAYS; break;
  }
  if (da & GENERIC_WRITE) {   // make sure the parent directory exists for save files
    size_t sl = path.find_last_of(L'\\');
    if (sl != std::wstring::npos) {
      std::wstring dir = path.substr(0, sl);
      for (size_t i = 3; i < dir.size(); i++) if (dir[i] == L'\\') CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
      CreateDirectoryW(dir.c_str(), nullptr);
    }
  }
  HANDLE h = CreateFileW(path.c_str(), da, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, cd,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
  if (da & GENERIC_WRITE) { static int n = 0; if (n++ < 60) Log("nx: NtCreateFile(write) '%s' disp=%u -> %s (err %lu)", name.c_str(), disposition, h != INVALID_HANDLE_VALUE ? "ok" : "FAIL", h != INVALID_HANDLE_VALUE ? 0ul : GetLastError()); }
  if (h == INVALID_HANDLE_VALUE) {
    X_STATUS st = GetLastError() == ERROR_FILE_EXISTS ? X_STATUS_OBJECT_NAME_COLLISION
                  : GetLastError() == ERROR_PATH_NOT_FOUND ? X_STATUS_OBJECT_PATH_NOT_FOUND : X_STATUS_NO_SUCH_FILE;
    IoStatus(iosb, st, 0); return st;
  }
  f->h = h;
  wr32_opt(handle_ptr, AddHandle(f));
  IoStatus(iosb, X_STATUS_SUCCESS, exists ? 1 : 2);
  return X_STATUS_SUCCESS;
}

NX_IMPORT(NtCreateFile) {   // (handle_ptr, access, objattr, iosb, alloc_size, attrs, share, disposition, options)
  ret(ctx, DoCreate(A(3).u32, A(4).u32, A(5).u32, A(6).u32, A(10).u32, rd32(ctx.r1.u32 + 0x54 + 0)));
}
NX_IMPORT(NtOpenFile) {     // (handle_ptr, access, objattr, iosb, share, options)
  ret(ctx, DoCreate(A(3).u32, A(4).u32, A(5).u32, A(6).u32, 1, A(8).u32));
}

static std::shared_ptr<KFile> GetFile(uint32_t h) {
  auto o = LookupHandle(h);
  return (o && o->type == KType::File) ? std::static_pointer_cast<KFile>(o) : nullptr;
}

NX_IMPORT(NtReadFile) {     // (handle, event, apc, apc_ctx, iosb, buffer, length, offset_ptr)
  { static std::atomic<int> n{0}; if (n++ < 60) Log("nx: [t%u] NtReadFile h=%08X ev=%08X apc=%08X ctx=%08X iosb=%08X len=%u offp=%08X lr=%08X", CurrentThread()->id, A(3).u32, A(4).u32, A(5).u32, A(6).u32, A(7).u32, A(9).u32, A(10).u32, (uint32_t)ctx.lr); }
  auto f = GetFile(A(3).u32);
  if (!f || f->h == INVALID_HANDLE_VALUE) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t buf = A(8).u32, len = A(9).u32, off_ptr = A(10).u32;
  uint64_t off = f->pos;
  if (off_ptr) { int64_t o = (int64_t)rd64(off_ptr); if (o >= 0) off = (uint64_t)o; }
  OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
  DWORD got = 0;
  if (WatchOverlap(GetMemory().PhysicalOf(buf), len)) { WatchDisarm(); Log("nx: WATCH NtReadFile buf=%08X len=%X off=%llX file=%ls lr=%08X", buf, len, (unsigned long long)off, f->path.c_str(), (uint32_t)ctx.lr); }
  // An async read completes here at once, but its completion APC runs only at the thread's next alertable wait. The
  // game's LHVFS (sub_82D9F7C8) reads each bnk entry as head sector + body + tail sector, head and tail into shared
  // scratch buffers, and copies them into place in that APC. If the thread issues the next entry's reads before its
  // APCs ran, the new reads overwrite the scratch first: the previous entry's tail sector (end of its zlib stream) is
  // lost and its resource ends short (2026-12-16: lightmap UVs of globals_models meshes zero -> green/black floors).
  // On the console the read is still in flight then. Fix: a read whose buffer overlaps a read whose APC is still
  // queued delivers the queued APCs first. NX_NOAPCFLUSH=1 disables.
  {
    static const bool noflush = getenv("NX_NOAPCFLUSH") != nullptr;
    static std::mutex mu; static std::map<uint32_t, std::pair<uint32_t, uint32_t>> rng;  // iosb -> [buf, buf+len)
    bool hit = false; uint32_t hb = 0, hl = 0;
    { std::lock_guard lk(mu);
      for (uint32_t io : PendingApcArgs()) { auto it = rng.find(io); if (it != rng.end() && it->second.first < buf + len && buf < it->second.second) { hit = true; hb = it->second.first; hl = it->second.second - hb; break; } }
      rng[A(7).u32] = {buf, buf + len}; }
    if (hit) {
      static std::atomic<int> n{0};
      if (n++ < 40) Log("nx: NtReadFile buf=%08X+%X overlaps an earlier read %08X+%X whose APC has not run (%ls off %llX)%s", buf, len, hb, hl, f->path.c_str(), (unsigned long long)off, noflush ? "" : ": delivering APCs first");
      if (!noflush) RunPendingApcs();
    }
  }
  LmTraceFileRead(GetMemory().PhysicalOf(buf), len, f->path.c_str(), off, (uint32_t)ctx.lr, GraphicsFrameCount(), true);
  LmTrace2Read(buf, len, f->path.c_str(), off);
  LmTrace3Read(buf, len, nullptr, 0, false);
  PagesInvalidate(GetMemory().PhysicalOf(buf), len);  // ReadFile fails on read-only (tracked) pages
  BOOL ok = ReadFile(f->h, host(buf), len, &got, &ov);
  // ERROR_NOACCESS: the CP re-protected a page between the invalidate and the read (page_tracker.cpp): again.
  for (int k = 0; !ok && GetLastError() == ERROR_NOACCESS && k < 16; ++k) { PagesInvalidate(GetMemory().PhysicalOf(buf), len); got = 0; ok = ReadFile(f->h, host(buf), len, &got, &ov); }
  DWORD rerr = ok ? 0 : GetLastError();
  if (!ok && rerr != ERROR_HANDLE_EOF) { static std::atomic<int> nf{0}; if (nf++ < 50) Log("nx: NtReadFile FAILED err=%lu buf=%08X len=%X off=%llX %ls", rerr, buf, len, (unsigned long long)off, f->path.c_str()); }
  LmTraceFileRead(GetMemory().PhysicalOf(buf), len, nullptr, 0, 0, 0, false);
  if (ok) LmTrace3Read(buf, got, f->path.c_str(), off, true);
  SetLastError(rerr);
  if (!ok && GetLastError() != ERROR_HANDLE_EOF) { IoStatus(A(7).u32, X_STATUS_UNSUCCESSFUL, 0); ret(ctx, X_STATUS_UNSUCCESSFUL); return; }
  f->pos = off + got;
  X_STATUS st = (got == 0 && len != 0) ? X_STATUS_END_OF_FILE : X_STATUS_SUCCESS;
  IoStatus(A(7).u32, st, got);
  if (A(4).u32) { auto ev = LookupHandle(A(4).u32); if (ev && ev->type == KType::Event) SetEvent(static_cast<KEvent*>(ev.get())); }
  if ((A(5).u32 & ~1u) && A(6).u32) QueueApc(CurrentThread(), A(5).u32 & ~1u, A(6).u32, A(7).u32, 0);
  ret(ctx, st);
}
NX_IMPORT(NtWriteFile) {    // (handle, event, apc, apc_ctx, iosb, buffer, length, offset_ptr)
  auto f = GetFile(A(3).u32);
  if (!f || f->h == INVALID_HANDLE_VALUE) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t buf = A(8).u32, len = A(9).u32, off_ptr = A(10).u32;
  uint64_t off = f->pos;
  if (off_ptr) { int64_t o = (int64_t)rd64(off_ptr); if (o >= 0) off = (uint64_t)o; }
  OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
  DWORD put = 0;
  if (!WriteFile(f->h, host(buf), len, &put, &ov)) { IoStatus(A(7).u32, X_STATUS_UNSUCCESSFUL, 0); ret(ctx, X_STATUS_UNSUCCESSFUL); return; }
  f->pos = off + put;
  IoStatus(A(7).u32, X_STATUS_SUCCESS, put);
  if (A(4).u32) { auto ev = LookupHandle(A(4).u32); if (ev && ev->type == KType::Event) SetEvent(static_cast<KEvent*>(ev.get())); }
  if ((A(5).u32 & ~1u) && A(6).u32) QueueApc(CurrentThread(), A(5).u32 & ~1u, A(6).u32, A(7).u32, 0);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtReadFileScatter) {   // (handle, event, apc, apc_ctx, iosb, segment_array, length, offset_ptr)
  auto f = GetFile(A(3).u32);
  if (!f || f->h == INVALID_HANDLE_VALUE) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t seg = A(8).u32, len = A(9).u32, off_ptr = A(10).u32;
  uint64_t off = off_ptr ? rd64(off_ptr) : f->pos, total = 0;
  for (uint32_t done = 0; done < len; done += 4096, seg += 8) {
    uint32_t dst = rd32(seg);
    if (WatchOverlap(GetMemory().PhysicalOf(dst), 4096)) { WatchDisarm(); Log("nx: WATCH NtReadFileScatter dst=%08X off=%llX file=%ls lr=%08X", dst, (unsigned long long)(off + done), f->path.c_str(), (uint32_t)ctx.lr); }
    LmTraceFileRead(GetMemory().PhysicalOf(dst), 4096, f->path.c_str(), off + done, (uint32_t)ctx.lr, GraphicsFrameCount(), true);
    LmTrace2Read(dst, 4096, f->path.c_str(), off + done);
    LmTrace3Read(dst, 4096, nullptr, 0, false);
    PagesInvalidate(GetMemory().PhysicalOf(dst), 4096);
    OVERLAPPED ov{}; ov.Offset = (DWORD)(off + done); ov.OffsetHigh = (DWORD)((off + done) >> 32);
    DWORD got = 0; BOOL ok = ReadFile(f->h, host(dst), std::min<uint32_t>(4096, len - done), &got, &ov);
    for (int k = 0; !ok && GetLastError() == ERROR_NOACCESS && k < 16; ++k) { PagesInvalidate(GetMemory().PhysicalOf(dst), 4096); got = 0; ok = ReadFile(f->h, host(dst), std::min<uint32_t>(4096, len - done), &got, &ov); }
    LmTraceFileRead(GetMemory().PhysicalOf(dst), 4096, nullptr, 0, 0, 0, false);
    total += got;
    if (got < 4096) break;
  }
  f->pos = off + total;
  IoStatus(A(7).u32, X_STATUS_SUCCESS, (uint32_t)total);
  if (A(4).u32) { auto ev = LookupHandle(A(4).u32); if (ev && ev->type == KType::Event) SetEvent(static_cast<KEvent*>(ev.get())); }
  if ((A(5).u32 & ~1u) && A(6).u32) QueueApc(CurrentThread(), A(5).u32 & ~1u, A(6).u32, A(7).u32, 0);
  ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtFlushBuffersFile) { auto f = GetFile(A(3).u32); if (f && f->h != INVALID_HANDLE_VALUE) FlushFileBuffers(f->h); IoStatus(A(4).u32, 0, 0); ret(ctx, 0); }

NX_IMPORT(NtQueryInformationFile) {   // (handle, iosb, info_ptr, length, class)
  auto f = GetFile(A(3).u32);
  if (!f) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t out = A(5).u32, cls = A(7).u32;
  WIN32_FILE_ATTRIBUTE_DATA d{};
  GetFileAttributesExW(f->path.c_str(), GetFileExInfoStandard, &d);
  uint64_t size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
  uint32_t used = 0;
  switch (cls) {
    case 4:  // FileBasicInformation
      wr64(out, FtToU64(d.ftCreationTime)); wr64(out + 8, FtToU64(d.ftLastAccessTime)); wr64(out + 16, FtToU64(d.ftLastWriteTime));
      wr64(out + 24, FtToU64(d.ftLastWriteTime)); wr32(out + 32, d.dwFileAttributes ? d.dwFileAttributes : 0x80); used = 36; break;
    case 5:  // FileStandardInformation
      wr64(out, (size + 2047) & ~2047ull); wr64(out + 8, size); wr32(out + 16, 1); wr8(out + 20, 0); wr8(out + 21, f->is_dir); used = 24; break;
    case 14: wr64(out, f->pos); used = 8; break;   // FilePositionInformation
    case 6: {   // FileInternalInformation: unique index
      uint64_t h = 1469598103934665603ull; for (wchar_t c : f->path) h = (h ^ (uint64_t)c) * 1099511628211ull;
      wr64(out, h); used = 8; break; }
    case 26: {  // FileSectorInformation: stub value derived from the path
      uint64_t h = 82589933ull; for (wchar_t c : f->path) h = (h ^ (uint64_t)c) * 1099511628211ull;
      wr32(out, (uint32_t)(h ^ (h >> 32))); used = 4; break; }
    case 16: case 17: wr32(out, 0); used = 4; break;   // Mode / Alignment
    case 34: // FileNetworkOpenInformation
      wr64(out, FtToU64(d.ftCreationTime)); wr64(out + 8, FtToU64(d.ftLastAccessTime)); wr64(out + 16, FtToU64(d.ftLastWriteTime));
      wr64(out + 24, FtToU64(d.ftLastWriteTime)); wr64(out + 32, (size + 2047) & ~2047ull); wr64(out + 40, size);
      wr32(out + 48, d.dwFileAttributes ? d.dwFileAttributes : 0x80); used = 56; break;
    default: Log("nx: NtQueryInformationFile class %u unsupported", cls); IoStatus(A(4).u32, X_STATUS_INVALID_PARAMETER, 0); ret(ctx, X_STATUS_INVALID_PARAMETER); return;
  }
  IoStatus(A(4).u32, X_STATUS_SUCCESS, used); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtSetInformationFile) {     // (handle, iosb, info_ptr, length, class)
  auto f = GetFile(A(3).u32);
  if (!f) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t in = A(5).u32, cls = A(7).u32;
  switch (cls) {
    case 14: f->pos = rd64(in); break;                                          // position
    case 20: case 19: {                                                          // end of file / allocation
      LARGE_INTEGER li; li.QuadPart = (int64_t)rd64(in); SetFilePointerEx(f->h, li, nullptr, FILE_BEGIN); SetEndOfFile(f->h); break; }
    default: break;                                                              // times/attrs/rename ignored
  }
  IoStatus(A(4).u32, X_STATUS_SUCCESS, 0); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtQueryFullAttributesFile) {   // (objattr, out_ptr)
  std::wstring path = VfsResolve(GuestAnsiString(rd32(A(3).u32 + 4)));
  WIN32_FILE_ATTRIBUTE_DATA d{};
  if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) { ret(ctx, X_STATUS_OBJECT_NAME_NOT_FOUND); return; }
  uint32_t o = A(4).u32; uint64_t size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
  wr64(o, FtToU64(d.ftCreationTime)); wr64(o + 8, FtToU64(d.ftLastAccessTime)); wr64(o + 16, FtToU64(d.ftLastWriteTime));
  wr64(o + 24, FtToU64(d.ftLastWriteTime)); wr64(o + 32, (size + 2047) & ~2047ull); wr64(o + 40, size);
  wr32(o + 48, d.dwFileAttributes); wr32(o + 52, 0); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtQueryDirectoryFile) {   // (handle, event, apc, apc_ctx, iosb, info_ptr, length, file_name(ANSI_STRING*), restart_scan[stack])
  auto f = GetFile(A(3).u32);
  if (!f || !f->is_dir) { ret(ctx, X_STATUS_INVALID_HANDLE); return; }
  uint32_t out = A(8).u32, len = A(9).u32;
  uint32_t name_ptr = A(10).u32;                      // arg 8: PANSI_STRING (may be null)
  uint32_t restart = rd32(ctx.r1.u32 + 0x54 + 0);     // arg 9 is the first stack arg
  if (len < 72) { ret(ctx, 0xC0000004u); return; }
  if (restart || f->find == INVALID_HANDLE_VALUE) {
    if (f->find != INVALID_HANDLE_VALUE) { FindClose(f->find); f->find = INVALID_HANDLE_VALUE; }
    std::string pat = name_ptr ? GuestAnsiString(name_ptr) : std::string(); if (pat.empty()) pat = "*";
    std::wstring wp = f->path + L"\\" + std::wstring(pat.begin(), pat.end());
    f->find = FindFirstFileW(wp.c_str(), &f->fd); f->have_fd = f->find != INVALID_HANDLE_VALUE; f->find_done = !f->have_fd;
  } else if (!f->find_done) {
    f->have_fd = FindNextFileW(f->find, &f->fd) != 0; f->find_done = !f->have_fd;
  }
  // The Xbox file system never reports "." / "..".
  while (f->have_fd && (!wcscmp(f->fd.cFileName, L".") || !wcscmp(f->fd.cFileName, L".."))) {
    f->have_fd = FindNextFileW(f->find, &f->fd) != 0; f->find_done = !f->have_fd;
  }
  if (!f->have_fd) { IoStatus(A(7).u32, X_STATUS_NO_MORE_FILES, 0); ret(ctx, X_STATUS_NO_MORE_FILES); return; }
  std::string nm; for (wchar_t c : std::wstring(f->fd.cFileName)) nm.push_back((char)c);
  uint64_t size = ((uint64_t)f->fd.nFileSizeHigh << 32) | f->fd.nFileSizeLow;
  uint32_t need = 64 + (uint32_t)nm.size();
  if (len < need) { ret(ctx, X_STATUS_BUFFER_TOO_SMALL); return; }
  memset(host(out), 0, need);
  wr32(out + 0, 0); wr32(out + 4, 0);
  wr64(out + 8, FtToU64(f->fd.ftCreationTime)); wr64(out + 16, FtToU64(f->fd.ftLastAccessTime));
  wr64(out + 24, FtToU64(f->fd.ftLastWriteTime)); wr64(out + 32, FtToU64(f->fd.ftLastWriteTime));
  wr64(out + 40, size); wr64(out + 48, (size + 2047) & ~2047ull);
  wr32(out + 56, f->fd.dwFileAttributes); wr32(out + 60, (uint32_t)nm.size());
  memcpy(host(out + 64), nm.data(), nm.size());
  IoStatus(A(7).u32, X_STATUS_SUCCESS, need); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(NtQueryVolumeInformationFile) {   // (handle, iosb, info_ptr, length, class)
  uint32_t out = A(5).u32, cls = A(7).u32;
  switch (cls) {
    case 1: memset(host(out), 0, 24); wr32(out + 12, 0); break;                                         // volume info
    case 3: wr64(out, 0x10000000ull); wr64(out + 8, 0x10000000ull); wr32(out + 16, 8); wr32(out + 20, 2048); break;  // size info
    case 5: wr32(out, 0); wr32(out + 4, 255); wr32(out + 8, 4); memcpy(host(out + 12), "UDFX", 4); break;           // attributes
    default: break;
  }
  IoStatus(A(4).u32, X_STATUS_SUCCESS, 0); ret(ctx, X_STATUS_SUCCESS);
}
NX_IMPORT(IoCompleteRequest) {}
NX_IMPORT(IoCheckShareAccess) { ret(ctx, X_STATUS_SUCCESS); }
NX_IMPORT(IoSetShareAccess) {}
NX_IMPORT(IoRemoveShareAccess) {}
NX_IMPORT(IoCreateDevice) { ret(ctx, X_STATUS_SUCCESS); }
NX_IMPORT(IoDeleteDevice) {}
NX_IMPORT(IoInvalidDeviceRequest) { ret(ctx, X_STATUS_INVALID_DEVICE_REQUEST); }
