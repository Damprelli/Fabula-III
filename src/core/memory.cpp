#include "memory.h"
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <algorithm>

namespace nx {

static Memory g_mem;
Memory& GetMemory() { return g_mem; }

void Heap::Init(uint8_t* host_base, uint32_t guest_start, uint32_t size, uint32_t page_size,
                uint32_t phys_view_base, bool physical) {
  host_base_ = host_base; start_ = guest_start; size_ = size; page_ = page_size;
  physical_ = physical; phys_view_base_ = phys_view_base; blocks_.clear();
}

uint8_t* Heap::HostPtr(uint32_t addr) const {
  return host_base_ + addr + (addr >= 0xE0000000u ? 0x1000u : 0u);
}

static uint32_t RoundUp(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

bool Heap::Commit(uint32_t addr, uint32_t size) {
  if (physical_) return true;  // whole physical range is pre-committed
  uint8_t* p = HostPtr(addr);
  return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

bool Heap::Decommit(uint32_t addr, uint32_t size) {
  if (physical_) return true;
  return VirtualFree(HostPtr(addr), size, MEM_DECOMMIT) != 0;
}

uint32_t Heap::Alloc(uint32_t size, uint32_t align, bool commit, bool top_down) {
  std::lock_guard lk(mu_);
  size = RoundUp(size ? size : 1, page_);
  align = std::max(align, page_);
  // walk gaps
  uint32_t best = 0; bool found = false;
  uint32_t cursor = start_;
  auto consider = [&](uint32_t gap_start, uint32_t gap_end) {  // [gap_start, gap_end)
    if (gap_end <= gap_start) return;
    if (top_down) {
      uint64_t cand = ((uint64_t)gap_end - size) & ~(uint64_t)(align - 1);
      if (cand >= gap_start && cand + size <= gap_end) { best = (uint32_t)cand; found = true; }
    } else if (!found) {
      uint32_t cand = RoundUp(gap_start, align);
      if (cand >= gap_start && (uint64_t)cand + size <= gap_end) { best = cand; found = true; }
    }
  };
  uint64_t end_of_heap = (uint64_t)start_ + size_;
  for (auto& [a, b] : blocks_) { consider(cursor, a); cursor = a + b.size; }
  if (end_of_heap > cursor) consider(cursor, (uint32_t)std::min<uint64_t>(end_of_heap, 0xFFFFFFFFull));
  if (end_of_heap == 0x100000000ull && !found) {}
  if (!found) return 0;
  if (commit && !Commit(best, size)) return 0;
  blocks_[best] = {size, commit};
  return best;
}

bool Heap::AllocFixed(uint32_t addr, uint32_t size, bool commit) {
  std::lock_guard lk(mu_);
  uint32_t a0 = addr & ~(page_ - 1);
  uint32_t sz = RoundUp(size + (addr - a0), page_);
  for (auto& [a, b] : blocks_)
    if (a < a0 + sz && a0 < a + b.size) {
      // already allocated: allow committing an existing reservation that fully covers it
      if (a <= a0 && a0 + sz <= a + b.size) { if (commit && !b.committed) { if (!Commit(a, b.size)) return false; b.committed = true; } return true; }
      return false;
    }
  if (commit && !Commit(a0, sz)) return false;
  blocks_[a0] = {sz, commit};
  return true;
}

bool Heap::Release(uint32_t addr, uint32_t* freed) {
  std::lock_guard lk(mu_);
  auto it = blocks_.find(addr);
  if (it == blocks_.end()) return false;
  if (freed) *freed = it->second.size;
  if (it->second.committed) Decommit(addr, it->second.size);
  blocks_.erase(it);
  return true;
}

bool Heap::Query(uint32_t addr, uint32_t* base, uint32_t* size, bool* committed) const {
  std::lock_guard lk(mu_);
  auto it = blocks_.upper_bound(addr);
  if (it == blocks_.begin()) return false;
  --it;
  if (addr >= it->first + it->second.size) return false;
  if (base) *base = it->first; if (size) *size = it->second.size; if (committed) *committed = it->second.committed;
  return true;
}

struct ViewInfo { uint64_t start, end, target; };
static const ViewInfo kViews[] = {
    {0x00000000ull, 0x3FFFFFFFull, 0x0000000000000000ull},
    {0x40000000ull, 0x7EFFFFFFull, 0x0000000040000000ull},
    {0x7F000000ull, 0x7FFFFFFFull, 0x0000000100000000ull},
    {0x80000000ull, 0x8FFFFFFFull, 0x0000000080000000ull},
    {0x90000000ull, 0x9FFFFFFFull, 0x0000000080000000ull},
    {0xA0000000ull, 0xBFFFFFFFull, 0x0000000100000000ull},
    {0xC0000000ull, 0xDFFFFFFFull, 0x0000000100000000ull},
    {0xE0000000ull, 0xFFFFFFFFull, 0x0000000100000000ull},  // +0x1000 applied on the CPU side
    {0x100000000ull, 0x11FFFFFFFull, 0x0000000100000000ull},
};

bool Memory::Init() {
  const uint64_t total = 0x120000000ull;
  HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                  (DWORD)(total >> 32), (DWORD)total, nullptr);
  if (!map) { fprintf(stderr, "nx: CreateFileMapping failed %lu\n", GetLastError()); return false; }
  for (int n = 32; n < 47 && !base_; n++) {
    uint8_t* cand = reinterpret_cast<uint8_t*>(1ull << n);
    uint8_t* mapped[9] = {};
    bool ok = true;
    for (int i = 0; i < 9 && ok; i++) {
      uint64_t sz = kViews[i].end - kViews[i].start + 1;
      mapped[i] = (uint8_t*)MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, (DWORD)(kViews[i].target >> 32),
                                            (DWORD)kViews[i].target, (SIZE_T)sz, cand + kViews[i].start);
      ok = mapped[i] != nullptr;
    }
    if (ok) base_ = cand;
    else for (auto m : mapped) if (m) UnmapViewOfFile(m);
  }
  if (!base_) { fprintf(stderr, "nx: could not map the 4 GB guest address space\n"); return false; }
  fprintf(stderr, "nx: guest memory at %p\n", base_);

  v00000000.Init(base_, 0x00000000, 0x40000000, 4096);
  v40000000.Init(base_, 0x40000000, 0x3F000000, 64 * 1024);
  v80000000.Init(base_, 0x80000000, 0x10000000, 64 * 1024);
  v90000000.Init(base_, 0x90000000, 0x10000000, 4096);
  physical.Init(phys_base(), 0x00000000, 0x20000000, 4096, 0, true);
  vA0000000.Init(base_, 0xA0000000, 0x20000000, 64 * 1024, 0xA0000000, true);
  vC0000000.Init(base_, 0xC0000000, 0x20000000, 16 * 1024 * 1024, 0xC0000000, true);
  vE0000000.Init(base_, 0xE0000000, 0x1FD00000, 4096, 0xE0000000, true);

  // Pre-commit the whole 512 MB physical range and the first/last 64K guard.
  if (!VirtualAlloc(phys_base(), 0x20000000, MEM_COMMIT, PAGE_READWRITE)) { fprintf(stderr, "nx: physical commit failed %lu\n", GetLastError()); return false; }
  { MEMORY_BASIC_INFORMATION mbi{}; VirtualQuery(phys_base() + 0xA94000, &mbi, sizeof mbi);
    fprintf(stderr, "nx: phys commit check: state=%08lX region=%p size=%llX\n", mbi.State, mbi.BaseAddress, (unsigned long long)mbi.RegionSize); }
  v00000000.AllocFixed(0, 0x10000, true);
  // GPU writeback page(s) at 0xC0000000.
  vC0000000.AllocFixed(0xC0000000, 0x01000000, true);
  // XEX range header quirk (title reads 0x8000001C).
  v80000000.AllocFixed(0x80000000, 0x40000, true);
  *reinterpret_cast<uint32_t*>(base_ + 0x8000001C) = _byteswap_ulong(0x2a6e3f38);
  return true;
}

Heap& Memory::HeapFor(uint32_t a) {
  if (a < 0x40000000) return v00000000;
  if (a < 0x7F000000) return v40000000;
  if (a < 0x90000000) return v80000000;
  if (a < 0xA0000000) return v90000000;
  if (a < 0xC0000000) return vA0000000;
  if (a < 0xE0000000) return vC0000000;
  return vE0000000;
}

uint32_t Memory::PhysicalOf(uint32_t a) const {
  if (a >= 0xE0000000u) return a - 0xE0000000u + 0x1000u;
  if (a >= 0xC0000000u) return a - 0xC0000000u;
  if (a >= 0xA0000000u) return a - 0xA0000000u;
  return a;
}

uint32_t Memory::AllocPhysical(uint32_t size, uint32_t align, uint32_t view_base) {
  // One shared physical allocator; the guest sees the result through the chosen view.
  uint32_t p = physical.Alloc(size, align, false);
  // Heap::Alloc reports failure as 0, but physical offset 0 is a valid first-fit result: that block stays reserved
  // (so 0 is never handed out again) and a second allocation gives the caller a real address.
  if (!p) p = physical.Alloc(size, align, false);
  if (!p) return 0;
  return view_base >= 0xE0000000u ? view_base + p - 0x1000u : view_base + p;
}

}  // namespace nx
