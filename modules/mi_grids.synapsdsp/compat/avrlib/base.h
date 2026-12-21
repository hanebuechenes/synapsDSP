#pragma once
#include <cstdint>
#include <cstddef>
#ifndef PROGMEM
#define PROGMEM
#endif
#ifndef DISALLOW_COPY_AND_ASSIGN
#define DISALLOW_COPY_AND_ASSIGN(TypeName) \
  TypeName(const TypeName&) = delete; \
  void operator=(const TypeName&) = delete
#endif
typedef char prog_char;
typedef uint8_t prog_uint8_t;
typedef uint16_t prog_uint16_t;
typedef uint32_t prog_uint32_t;
inline uint8_t pgm_read_byte(const uint8_t* p) { return *p; }
inline uint16_t pgm_read_word(const uint16_t* p) { return *p; }
inline uint32_t pgm_read_dword(const uint32_t* p) { return *p; }
