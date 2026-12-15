#include "aes67/rx_buffer.hpp"

#include "aes67/l24.hpp"
#include "aes67/media_clock.hpp"

namespace dspaes::aes67 {

RxBuffer::RxBuffer(int channels, uint32_t capacity_frames)
    : channels_(channels),
      capacity_(capacity_frames),
      mask_(capacity_frames - 1),
      tags_(new std::atomic<uint32_t>[capacity_frames]),
      data_(new std::atomic<float>[size_t(capacity_frames) * size_t(channels)]) {
  // Etiquetas iniciales que no coinciden con ningún timestamp cercano a 0.
  for (uint32_t i = 0; i < capacity_; ++i) tags_[i].store(i + capacity_ * 0x8000u);
  for (size_t i = 0; i < size_t(capacity_) * size_t(channels_); ++i) data_[i].store(0.0f);
}

bool RxBuffer::write(uint32_t ts, const uint8_t* payload, uint32_t frames, int bits) {
  packets_.fetch_add(1, std::memory_order_relaxed);
  if (has_read_.load(std::memory_order_acquire) &&
      rtp_diff(ts + frames, last_read_end_.load(std::memory_order_acquire)) <= 0) {
    late_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const int bytes = bits / 8;
  for (uint32_t i = 0; i < frames; ++i) {
    const uint32_t t = ts + i;
    const uint32_t idx = t & mask_;
    // Invalidar antes de escribir, para que el lector no mezcle muestras viejas y nuevas.
    tags_[idx].store(t + capacity_, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    const uint8_t* src = payload + size_t(i) * size_t(channels_) * size_t(bytes);
    std::atomic<float>* dst = &data_[size_t(idx) * size_t(channels_)];
    for (int c = 0; c < channels_; ++c) {
      float v;
      if (bytes == 3) {
        v = l24_to_float(src + c * 3);
      } else {
        const int16_t s = int16_t((src[c * 2] << 8) | src[c * 2 + 1]);
        v = float(s) * (1.0f / 32768.0f);
      }
      dst[c].store(v, std::memory_order_relaxed);
    }
    tags_[idx].store(t, std::memory_order_release);
  }
  const uint32_t end = ts + frames;
  if (rtp_diff(end, last_written_end_.load(std::memory_order_relaxed)) > 0 ||
      packets_.load(std::memory_order_relaxed) == 1) {
    last_written_end_.store(end, std::memory_order_relaxed);
  }
  return true;
}

uint32_t RxBuffer::read(uint32_t ts, uint32_t frames, float* const* out) {
  uint32_t missing = 0;
  for (uint32_t i = 0; i < frames; ++i) {
    const uint32_t t = ts + i;
    const uint32_t idx = t & mask_;
    bool ok = tags_[idx].load(std::memory_order_acquire) == t;
    if (ok) {
      const std::atomic<float>* src = &data_[size_t(idx) * size_t(channels_)];
      for (int c = 0; c < channels_; ++c) out[c][i] = src[c].load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      ok = tags_[idx].load(std::memory_order_relaxed) == t;
    }
    if (!ok) {
      ++missing;
      for (int c = 0; c < channels_; ++c) out[c][i] = 0.0f;
    }
  }
  last_read_end_.store(ts + frames, std::memory_order_release);
  has_read_.store(true, std::memory_order_release);
  return missing;
}

int32_t RxBuffer::margin_frames() const {
  return rtp_diff(last_written_end_.load(std::memory_order_relaxed),
                  last_read_end_.load(std::memory_order_relaxed));
}

}  // namespace dspaes::aes67
