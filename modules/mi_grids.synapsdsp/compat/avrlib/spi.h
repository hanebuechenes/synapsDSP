#pragma once
#include <cstdint>
namespace avrlib {
enum BitOrder { LSB_FIRST = 0, MSB_FIRST = 1 };
template<typename Cs, uint8_t prescaler = 0, uint8_t mode = 0>
struct Spi {
  static void Init() {}
  static uint8_t Send(uint8_t) { return 0; }
  static uint8_t Read() { return 0; }
};
template<typename Cs, BitOrder order = MSB_FIRST, uint8_t divider = 2>
struct SpiMaster {
  static void Init() {}
  static uint8_t Send(uint8_t) { return 0; }
  static uint8_t Read() { return 0; }
};
}
