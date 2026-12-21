#pragma once
#include <cstdint>
#include <cstddef>
namespace avrlib {
template<const char* const* strings, const uint16_t* const* tables>
struct ResourcesTables {
  static uint8_t LoadByte(const uint8_t* address, uint16_t index) {
    return address[index];
  }
  static uint16_t LoadWord(const uint16_t* address, uint16_t index) {
    return address[index];
  }
  static uint32_t LoadDword(const uint32_t* address, uint16_t index) {
    return address[index];
  }
};

template<typename T, typename U = void>
using ResourcesManager = ResourcesTables<nullptr, nullptr>;
}
