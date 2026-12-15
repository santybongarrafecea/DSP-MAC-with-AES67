// Reloj local en la misma base de tiempo que los timestamps de recepción.
//   macOS: mach_absolute_time (monotónico), igual que SO_TIMESTAMP_MONOTONIC.
//   Linux: CLOCK_REALTIME, igual que SO_TIMESTAMPNS.
#pragma once

#include <cstdint>

namespace dspaes::net {

int64_t local_now_ns();
// Duerme hasta el instante local indicado (misma base que local_now_ns).
void sleep_until_local_ns(int64_t t);
// Pide prioridad de tiempo real para el hilo actual (audio). Devuelve false si no se pudo.
bool make_current_thread_realtime(int64_t period_ns);

#if defined(__APPLE__)
// Convierte unidades de mach_absolute_time a ns.
int64_t mach_to_ns(uint64_t mach);
#endif

}  // namespace dspaes::net
