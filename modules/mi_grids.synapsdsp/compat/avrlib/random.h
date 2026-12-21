#pragma once
#include <cstdint>
namespace avrlib {
class Random {
 public:
  static void Update() {
    rng_state_ = rng_state_ * 1664525u + 1013904223u;
  }
  static uint32_t state() {
    return rng_state_;
  }
  static uint8_t GetByte() {
    Update();
    return static_cast<uint8_t>(rng_state_ >> 24);
  }
 private:
  static inline uint32_t rng_state_ = 0x12345678u;
};
}
