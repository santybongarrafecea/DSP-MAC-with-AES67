// Estimador del reloj del master PTP.
//
// No toca el reloj del sistema: mantiene un modelo lineal
//   offset(t_local) = offset_local_menos_master
// ajustado por mínimos cuadrados sobre una ventana de muestras, con
// rechazo de outliers. Con eso el motor de audio puede convertir cualquier
// instante local a tiempo PTP (y por lo tanto a timestamp RTP).
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>

namespace dspaes::ptp {

class Servo {
 public:
  struct Config {
    size_t window = 256;                 // muestras para la regresión (~32 s con Sync a 8 Hz)
    size_t min_samples_for_lock = 16;
    double outlier_sigmas = 4.0;         // umbral relativo a la sigma robusta
    double outlier_floor_ns = 20000.0;   // nunca rechazar errores menores a 20 us
    size_t reset_after_outliers = 8;     // salto real de reloj: reiniciar
    double lock_sigma_ns = 100000.0;     // sigma robusta < 100 us => LOCKED
  };

  enum class Result { Accepted, Outlier, Reset };

  // Copia del modelo para usar desde otro hilo (por ejemplo el de audio).
  struct Model {
    bool valid = false;
    int64_t t0 = 0, y0 = 0;
    double t_mean = 0, intercept = 0, slope = 0;
    int64_t offset_at(int64_t local_ns) const;
    // Tiempo del master correspondiente a un instante local.
    int64_t master_at(int64_t local_ns) const { return local_ns - offset_at(local_ns); }
    // Instante local en el que el master marca master_ns (inversa aproximada).
    int64_t local_at(int64_t master_ns) const;
  };
  Model model() const;

  Servo() : Servo(Config{}) {}
  explicit Servo(Config cfg) : cfg_(cfg) {}

  // offset_ns = tiempo_local - tiempo_master medido en local_ns.
  Result sample(int64_t local_ns, int64_t offset_ns);
  void reset();

  bool has_estimate() const { return samples_.size() >= 2; }
  // Offset estimado (local - master) en un instante local.
  int64_t offset_at(int64_t local_ns) const;
  // Diferencia de frecuencia local vs master, en partes por millón.
  double rate_ppm() const { return slope_ * 1e6; }
  double slope() const { return slope_; }
  double sigma_ns() const { return sigma_ns_; }
  double last_residual_ns() const { return last_residual_ns_; }
  size_t sample_count() const { return samples_.size(); }
  uint64_t outliers_total() const { return outliers_total_; }
  bool locked() const {
    return samples_.size() >= cfg_.min_samples_for_lock && sigma_ns_ < cfg_.lock_sigma_ns;
  }

 private:
  struct Sample {
    double t;  // local_ns - t0_
    double y;  // offset_ns - y0_
  };
  void fit();
  double predict(double t) const { return intercept_ + slope_ * (t - t_mean_); }

  Config cfg_;
  std::deque<Sample> samples_;
  bool have_base_ = false;
  int64_t t0_ = 0;
  int64_t y0_ = 0;
  double t_mean_ = 0, intercept_ = 0, slope_ = 0;
  double sigma_ns_ = 1e18;
  double last_residual_ns_ = 0;
  size_t consecutive_outliers_ = 0;
  uint64_t outliers_total_ = 0;
};

}  // namespace dspaes::ptp
