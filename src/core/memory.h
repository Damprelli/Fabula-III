// Native runtime: guest memory (4 GB virtual + 512 MB physical, Xbox 360 layout).
#pragma once
#include <cstdint>
#include <map>
#include <mutex>

namespace nx {

// One guest heap: a contiguous guest range with page-granular reserve/commit.
class Heap {
 public:
  void Init(uint8_t* host_base, uint32_t guest_start, uint32_t size, uint32_t page_size,
            uint32_t phys_view_base = 0, bool physical = false);
  // Allocates (reserve+optional commit). Returns guest address or 0.
  uint32_t Alloc(uint32_t size, uint32_t align, bool commit, bool top_down = false);
  bool AllocFixed(uint32_t addr, uint32_t size, bool commit);
  bool Commit(uint32_t addr, uint32_t size);
  bool Decommit(uint32_t addr, uint32_t size);
  bool Release(uint32_t addr, uint32_t* freed_size = nullptr);
  // Region lookup: base/size of the allocation containing addr.
  bool Query(uint32_t addr, uint32_t* base, uint32_t* size, bool* committed) const;
  uint32_t start() const { return start_; }
  uint32_t size() const { return size_; }
  uint32_t page_size() const { return page_; }
  bool Contains(uint32_t a) const { return a >= start_ && a - start_ < size_; }

 private:
  struct Block { uint32_t size; bool committed; };
  uint8_t* HostPtr(uint32_t addr) const;
  mutable std::mutex mu_;
  uint8_t* host_base_ = nullptr;
  uint32_t start_ = 0, size_ = 0, page_ = 4096;
  bool physical_ = false;
  uint32_t phys_view_base_ = 0;  // guest base of the view this heap is exposed through
  std::map<uint32_t, Block> blocks_;  // keyed by guest address
};

class Memory {
 public:
  bool Init();
  uint8_t* base() const { return base_; }          // host pointer of guest 0x00000000
  uint8_t* phys_base() const { return base_ + 0x100000000ull; }
  uint8_t* Translate(uint32_t addr) const {
    return base_ + addr + (addr >= 0xE0000000u ? 0x1000u : 0u);
  }
  Heap& HeapFor(uint32_t addr);
  // Physical alloc: returns a guest address in the 0xA0000000 (64K) / 0xC0000000 / 0xE0000000 views.
  uint32_t AllocPhysical(uint32_t size, uint32_t align, uint32_t view_base = 0xA0000000);
  uint32_t PhysicalOf(uint32_t guest_addr) const;
  Heap v00000000, v40000000, v80000000, v90000000, physical, vA0000000, vC0000000, vE0000000;

 private:
  uint8_t* base_ = nullptr;
};

Memory& GetMemory();

}  // namespace nx
