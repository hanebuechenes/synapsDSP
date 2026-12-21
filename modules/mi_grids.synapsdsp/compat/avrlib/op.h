#pragma once
#include <cstdint>
#include <algorithm>
namespace avrlib {
inline uint16_t U8U8Mul(uint8_t a, uint8_t b) {
  return static_cast<uint16_t>(a) * static_cast<uint16_t>(b);
}
inline uint8_t Clip(int16_t x, uint8_t min_val, uint8_t max_val) {
  return static_cast<uint8_t>(std::clamp<int16_t>(x, min_val, max_val));
}
inline uint8_t U8U8MulShift8(uint8_t a, uint8_t b) {
  return static_cast<uint8_t>((static_cast<uint16_t>(a) * b) >> 8);
}
inline uint8_t U8Mix(uint8_t a, uint8_t b, uint8_t balance) {
  return static_cast<uint8_t>(a + ((static_cast<int16_t>(b) - a) * balance >> 8));
}
}
using avrlib::U8U8Mul;
using avrlib::Clip;
using avrlib::U8U8MulShift8;
using avrlib::U8Mix;
