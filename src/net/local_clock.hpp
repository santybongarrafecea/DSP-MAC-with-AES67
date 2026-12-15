// Reloj local en la misma base de tiempo que los timestamps de recepción.
//   macOS: mach_absolute_time (monotónico), igual que SO_TIMESTAMP_MONOTONIC.
//   Linux: CLOCK_REALTIME, igual que SO_TIMESTAMPNS.
#pragma once

#include <cstdint>

namespace dspaes::net {

int64_t local_now_ns();

#if defined(__APPLE__)
// Convierte unidades de mach_absolute_time a ns.
int64_t mach_to_ns(uint64_t mach);
#endif

}  // namespace dspaes::net
