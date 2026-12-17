#pragma once
#include <cstdint>
namespace rex::runtime {
class MMIOHandler {
 public:
  static MMIOHandler* global_handler();
  virtual bool CheckLoad(uint32_t addr, uint32_t* value) = 0;
  virtual bool CheckStore(uint32_t addr, uint32_t value) = 0;
};
}
