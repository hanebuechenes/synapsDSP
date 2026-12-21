#pragma once
#include <cstdint>
namespace avrlib {
template<typename Port, uint8_t pin>
struct Gpio {
  static void set_mode(uint8_t) {}
  static void set_input() {}
  static void set_output() {}
  static void High() {}
  static void Low() {}
};
struct PortB {};
struct PortC {};
struct PortD {};
}
