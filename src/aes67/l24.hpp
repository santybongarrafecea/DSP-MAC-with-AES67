// Muestras L24 (24 bits con signo, big-endian) <-> float en [-1, 1).
#pragma once

#include <cmath>
#include <cstdint>

namespace dspaes::aes67 {

inline float l24_to_float(const uint8_t* p) {
  int32_t v = (int32_t(p[0]) << 24) | (int32_t(p[1]) << 16) | (int32_t(p[2]) << 8);
  return static_cast<float>(v >> 8) * (1.0f / 8388608.0f);
}

inline void float_to_l24(float x, uint8_t* p) {
  if (!(x == x)) x = 0.0f;  // NaN
  float scaled = x * 8388608.0f;
  if (scaled > 8388607.0f) scaled = 8388607.0f;
  if (scaled < -8388608.0f) scaled = -8388608.0f;
  const int32_t v = static_cast<int32_t>(std::lrintf(scaled));
  p[0] = uint8_t(v >> 16);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v);
}

}  // namespace dspaes::aes67
