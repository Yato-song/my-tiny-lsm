#pragma once

#include <cstddef>
#include <cstdint>

namespace tiny_lsm {

// Simple CRC32 implementation (polynomial 0xEDB88320)
inline uint32_t crc32_compute(const uint8_t *data, std::size_t len) {
  uint32_t crc = 0xFFFFFFFF;
  for (std::size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int j = 0; j < 8; ++j) {
      if (crc & 1) {
        crc = (crc >> 1) ^ 0xEDB88320;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc ^ 0xFFFFFFFF;
}

} // namespace tiny_lsm
