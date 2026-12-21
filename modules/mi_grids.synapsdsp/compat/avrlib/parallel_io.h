#pragma once
#include <cstdint>
namespace avrlib {
enum ParallelPortMode {
  PARALLEL_NIBBLE_LOW = 0,
  PARALLEL_NIBBLE_HIGH = 1,
};
template<typename Port, uint8_t mask = 0xff>
struct ParallelIo {
  static void set_direction(uint8_t) {}
  static void Write(uint8_t) {}
};
template<typename Port, ParallelPortMode mode = PARALLEL_NIBBLE_LOW>
struct ParallelPort {
  static void set_direction(uint8_t) {}
  static void Write(uint8_t) {}
  static uint8_t Read() { return 0; }
};
}
