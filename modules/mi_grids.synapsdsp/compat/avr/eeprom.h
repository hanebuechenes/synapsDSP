#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
inline uint8_t eeprom_read_byte(const uint8_t*) { return 0; }
inline uint16_t eeprom_read_word(const uint16_t*) { return 0; }
inline void eeprom_write_byte(uint8_t*, uint8_t) {}
inline void eeprom_read_block(void* dst, const void*, size_t n) {
  if (dst && n) std::memset(dst, 0, n);
}
inline void eeprom_write_block(const void*, void*, size_t) {}
