#pragma once
#include "peaks/gate_processor.h"
#include <cstdint>
#include <cstddef>

namespace peaks {

class PulseRandomizer {
 public:
  void Init() {}
  void Process(const GateFlags*, int16_t* out, size_t size) { for (size_t i = 0; i < size; ++i) out[i] = 0; }
  void Configure(uint16_t*, ControlMode) {}
};

}  // namespace peaks
