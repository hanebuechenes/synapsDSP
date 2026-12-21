#pragma once
#include <cstdint>
namespace avrlib {
enum SerialMode { POLLED = 0, DISABLED = 1 };
struct SerialPort0 {};
template<typename Port, uint32_t baud, uint8_t mode = 0, uint8_t rx_mode = 0>
struct Serial {
  static void Init() {}
  static void Write(uint8_t) {}
  static bool readable() { return false; }
  static uint8_t Read() { return 0; }
};
}
