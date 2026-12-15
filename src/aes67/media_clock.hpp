// Reloj de medios AES67: el timestamp RTP es el tiempo PTP contado en muestras,
// más el offset del SDP (a=mediaclk:direct=), módulo 2^32.
#pragma once

#include <cstdint>

namespace dspaes::aes67 {

// Muestras transcurridas desde la época PTP (redondeo hacia abajo).
inline uint64_t ptp_ns_to_samples(int64_t ptp_ns, uint32_t rate) {
  if (ptp_ns < 0) return 0;
  const uint64_t ns = static_cast<uint64_t>(ptp_ns);
  const uint64_t sec = ns / 1000000000ULL;
  const uint64_t rem = ns % 1000000000ULL;
  return sec * rate + rem * rate / 1000000000ULL;
}

// Instante PTP (ns) en que empieza la muestra número `samples`.
inline int64_t samples_to_ptp_ns(uint64_t samples, uint32_t rate) {
  const uint64_t sec = samples / rate;
  const uint64_t rem = samples % rate;
  return static_cast<int64_t>(sec * 1000000000ULL + (rem * 1000000000ULL + rate - 1) / rate);
}

inline uint32_t rtp_timestamp(uint64_t samples, uint32_t media_offset) {
  return static_cast<uint32_t>(samples + media_offset);
}

// Diferencia con signo entre dos timestamps RTP de 32 bits (a - b).
inline int32_t rtp_diff(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b); }

}  // namespace dspaes::aes67
