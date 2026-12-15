// Buffer de recepción de un flujo AES67, indexado por timestamp RTP.
//
// Cada paquete se guarda en la posición que indica su timestamp, así que el
// orden de llegada no importa. El hilo de audio lee la ventana de muestras que
// corresponde a "ahora menos la demora de enlace". Un hilo escribe y otro lee,
// sin locks: cada muestra lleva una etiqueta con el timestamp que contiene.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace dspaes::aes67 {

class RxBuffer {
 public:
  RxBuffer(int channels, uint32_t capacity_frames = 8192);  // potencia de 2

  int channels() const { return channels_; }

  // Hilo de red. payload en L24 o L16 intercalado. Devuelve false si llegó tarde.
  bool write(uint32_t rtp_ts, const uint8_t* payload, uint32_t frames, int bits);

  // Hilo de audio. Copia `frames` muestras desde rtp_ts a out (canal por canal:
  // out[c][i]). Las muestras que faltan se completan con cero. Devuelve cuántas faltaron.
  uint32_t read(uint32_t rtp_ts, uint32_t frames, float* const* out);

  uint64_t late_packets() const { return late_.load(std::memory_order_relaxed); }
  uint64_t packets() const { return packets_.load(std::memory_order_relaxed); }
  // Diferencia entre el último timestamp recibido y la última lectura: cuánto margen hay.
  int32_t margin_frames() const;

 private:
  const int channels_;
  const uint32_t capacity_;
  const uint32_t mask_;
  std::unique_ptr<std::atomic<uint32_t>[]> tags_;
  std::unique_ptr<std::atomic<float>[]> data_;
  std::atomic<uint32_t> last_read_end_{0};
  std::atomic<bool> has_read_{false};
  std::atomic<uint32_t> last_written_end_{0};
  std::atomic<uint64_t> late_{0};
  std::atomic<uint64_t> packets_{0};
};

}  // namespace dspaes::aes67
