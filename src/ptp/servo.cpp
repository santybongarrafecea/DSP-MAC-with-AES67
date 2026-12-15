#include "ptp/servo.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace dspaes::ptp {

void Servo::reset() {
  samples_.clear();
  have_base_ = false;
  t_mean_ = intercept_ = slope_ = 0;
  sigma_ns_ = 1e18;
  last_residual_ns_ = 0;
  consecutive_outliers_ = 0;
}

Servo::Result Servo::sample(int64_t local_ns, int64_t offset_ns) {
  if (!have_base_) {
    t0_ = local_ns;
    y0_ = offset_ns;
    have_base_ = true;
  }
  const Sample s{static_cast<double>(local_ns - t0_), static_cast<double>(offset_ns - y0_)};

  if (samples_.size() >= cfg_.min_samples_for_lock / 2) {
    const double residual = s.y - predict(s.t);
    last_residual_ns_ = residual;
    const double limit = std::max(cfg_.outlier_floor_ns, cfg_.outlier_sigmas * sigma_ns_);
    if (std::fabs(residual) > limit) {
      ++outliers_total_;
      if (++consecutive_outliers_ >= cfg_.reset_after_outliers) {
        reset();
        have_base_ = true;
        t0_ = local_ns;
        y0_ = offset_ns;
        samples_.push_back(Sample{0.0, 0.0});
        return Result::Reset;
      }
      return Result::Outlier;
    }
  } else if (samples_.size() >= 2) {
    last_residual_ns_ = s.y - predict(s.t);
  }
  consecutive_outliers_ = 0;

  samples_.push_back(s);
  while (samples_.size() > cfg_.window) samples_.pop_front();
  fit();
  return Result::Accepted;
}

void Servo::fit() {
  const size_t n = samples_.size();
  if (n == 0) return;
  double st = 0, sy = 0;
  for (const auto& s : samples_) {
    st += s.t;
    sy += s.y;
  }
  t_mean_ = st / n;
  const double y_mean = sy / n;
  if (n < 2) {
    intercept_ = y_mean;
    slope_ = 0;
    return;
  }
  double stt = 0, sty = 0;
  for (const auto& s : samples_) {
    const double dt = s.t - t_mean_;
    stt += dt * dt;
    sty += dt * (s.y - y_mean);
  }
  slope_ = stt > 0 ? sty / stt : 0.0;
  intercept_ = y_mean;

  // Sigma robusta: 1.4826 * mediana(|residuo|).
  std::vector<double> abs_res;
  abs_res.reserve(n);
  for (const auto& s : samples_) abs_res.push_back(std::fabs(s.y - predict(s.t)));
  std::nth_element(abs_res.begin(), abs_res.begin() + abs_res.size() / 2, abs_res.end());
  sigma_ns_ = 1.4826 * abs_res[abs_res.size() / 2];
}

int64_t Servo::offset_at(int64_t local_ns) const { return model().offset_at(local_ns); }

Servo::Model Servo::model() const {
  Model m;
  m.valid = has_estimate();
  m.t0 = t0_;
  m.y0 = y0_;
  m.t_mean = t_mean_;
  m.intercept = intercept_;
  m.slope = slope_;
  return m;
}

int64_t Servo::Model::offset_at(int64_t local_ns) const {
  const double t = static_cast<double>(local_ns - t0);
  return y0 + static_cast<int64_t>(std::llround(intercept + slope * (t - t_mean)));
}

int64_t Servo::Model::local_at(int64_t master_ns) const {
  // local = master + offset(local); dos iteraciones alcanzan (la pendiente es ~1e-5).
  int64_t local = master_ns + offset_at(master_ns + y0);
  local = master_ns + offset_at(local);
  return master_ns + offset_at(local);
}

}  // namespace dspaes::ptp
