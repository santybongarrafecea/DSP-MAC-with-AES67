// Procesadores propios: ganancia, filtro pasa altos y retardo.
#pragma once

#include <atomic>
#include <vector>

#include "host/processor.hpp"

namespace dspaes::host {

class GainProcessor : public Processor {
 public:
  explicit GainProcessor(float db) : db_(db) {}
  std::string name() const override { return "Ganancia"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const* io, int channels, uint32_t frames) override;
  std::vector<ParamInfo> params() const override;
  bool set_param(uint32_t id, float v) override;
  float get_param(uint32_t id) const override { return id == 0 ? db_.load() : 0.0f; }

 private:
  std::atomic<float> db_;
  float current_gain_ = -1.0f;  // para suavizar cambios
};

// Pasa altos de 2.º orden (Butterworth, fórmulas RBJ).
class HighPassProcessor : public Processor {
 public:
  explicit HighPassProcessor(float hz) : hz_(hz) {}
  std::string name() const override { return "Pasa altos"; }
  bool prepare(double sample_rate, uint32_t, int channels, std::string&) override;
  void process(float* const* io, int channels, uint32_t frames) override;
  std::vector<ParamInfo> params() const override;
  bool set_param(uint32_t id, float v) override;
  float get_param(uint32_t id) const override { return id == 0 ? hz_.load() : 0.0f; }

 private:
  void update_coeffs(float hz);
  std::atomic<float> hz_;
  float applied_hz_ = -1;
  double rate_ = 48000;
  double b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0;
  std::vector<double> z1_, z2_;
};

// Retardo fijo en muestras. Se usa para alinear canales con plugins de distinta latencia.
class DelayProcessor : public Processor {
 public:
  explicit DelayProcessor(uint32_t samples) : delay_(samples) {}
  std::string name() const override { return "Retardo"; }
  bool prepare(double, uint32_t, int channels, std::string&) override;
  void process(float* const* io, int channels, uint32_t frames) override;
  uint32_t latency_samples() const override { return delay_; }

 private:
  uint32_t delay_;
  std::vector<std::vector<float>> lines_;
  uint32_t pos_ = 0;
};

}  // namespace dspaes::host
