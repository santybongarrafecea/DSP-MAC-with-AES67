#include "host/builtin.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "host/defeedback_processor.hpp"

#if defined(__APPLE__)
#include "host/au_processor.hpp"
#endif

namespace dspaes::host {

// ---------- Ganancia ----------
void GainProcessor::process(float* const* io, int channels, uint32_t frames) {
  const float target = std::pow(10.0f, db_.load(std::memory_order_relaxed) / 20.0f);
  if (current_gain_ < 0) current_gain_ = target;
  // Rampa lineal dentro del bloque para evitar clicks al mover la ganancia.
  const float step = (target - current_gain_) / float(frames);
  for (int c = 0; c < channels; ++c) {
    float g = current_gain_;
    for (uint32_t i = 0; i < frames; ++i) {
      g += step;
      io[c][i] *= g;
    }
  }
  current_gain_ = target;
}

std::vector<ParamInfo> GainProcessor::params() const {
  return {ParamInfo{0, "Ganancia", -96.0f, 24.0f, 0.0f, "dB"}};
}

bool GainProcessor::set_param(uint32_t id, float v) {
  if (id != 0) return false;
  db_.store(std::clamp(v, -96.0f, 24.0f));
  return true;
}

// ---------- Pasa altos ----------
bool HighPassProcessor::prepare(double sample_rate, uint32_t, int channels, std::string&) {
  rate_ = sample_rate;
  z1_.assign(size_t(channels), 0.0);
  z2_.assign(size_t(channels), 0.0);
  update_coeffs(hz_.load());
  return true;
}

void HighPassProcessor::update_coeffs(float hz) {
  const double w0 = 2.0 * M_PI * double(hz) / rate_;
  const double q = 1.0 / std::sqrt(2.0);
  const double alpha = std::sin(w0) / (2.0 * q);
  const double cw = std::cos(w0);
  const double a0 = 1.0 + alpha;
  b0_ = (1.0 + cw) / 2.0 / a0;
  b1_ = -(1.0 + cw) / a0;
  b2_ = (1.0 + cw) / 2.0 / a0;
  a1_ = -2.0 * cw / a0;
  a2_ = (1.0 - alpha) / a0;
  applied_hz_ = hz;
}

void HighPassProcessor::process(float* const* io, int channels, uint32_t frames) {
  const float hz = hz_.load(std::memory_order_relaxed);
  if (hz != applied_hz_) update_coeffs(hz);
  for (int c = 0; c < channels && size_t(c) < z1_.size(); ++c) {
    double z1 = z1_[size_t(c)], z2 = z2_[size_t(c)];
    for (uint32_t i = 0; i < frames; ++i) {
      const double x = io[c][i];
      const double y = b0_ * x + z1;  // forma directa transpuesta II
      z1 = b1_ * x - a1_ * y + z2;
      z2 = b2_ * x - a2_ * y;
      io[c][i] = float(y);
    }
    z1_[size_t(c)] = z1;
    z2_[size_t(c)] = z2;
  }
}

std::vector<ParamInfo> HighPassProcessor::params() const {
  return {ParamInfo{0, "Frecuencia", 20.0f, 1000.0f, 80.0f, "Hz"}};
}

bool HighPassProcessor::set_param(uint32_t id, float v) {
  if (id != 0) return false;
  hz_.store(std::clamp(v, 20.0f, 1000.0f));
  return true;
}

// ---------- Retardo ----------
bool DelayProcessor::prepare(double, uint32_t, int channels, std::string&) {
  lines_.assign(size_t(channels), std::vector<float>(std::max<uint32_t>(delay_, 1), 0.0f));
  pos_ = 0;
  return true;
}

void DelayProcessor::process(float* const* io, int channels, uint32_t frames) {
  if (delay_ == 0) return;
  uint32_t pos = pos_;
  for (int c = 0; c < channels && size_t(c) < lines_.size(); ++c) {
    auto& line = lines_[size_t(c)];
    pos = pos_;
    for (uint32_t i = 0; i < frames; ++i) {
      const float out = line[pos];
      line[pos] = io[c][i];
      io[c][i] = out;
      if (++pos == delay_) pos = 0;
    }
  }
  pos_ = pos;
}

// ---------- Fábrica ----------
std::unique_ptr<Processor> create_processor(const std::string& type,
                                            const std::vector<std::string>& args,
                                            std::string& error) {
  auto num = [&](size_t i, float def) {
    return i < args.size() ? float(std::atof(args[i].c_str())) : def;
  };
  if (type == "gain") return std::make_unique<GainProcessor>(num(0, 0.0f));
  if (type == "hpf") return std::make_unique<HighPassProcessor>(num(0, 80.0f));
  if (type == "delay") return std::make_unique<DelayProcessor>(uint32_t(num(0, 0.0f)));
  if (type == "defeedback") return create_defeedback(error);
  if (type == "au") {
#if defined(__APPLE__)
    if (args.empty()) {
      error = "au necesita el nombre del plugin";
      return nullptr;
    }
    return AuProcessor::create(args[0], error);
#else
    error = "los plugins Audio Unit solo están disponibles en macOS";
    return nullptr;
#endif
  }
  error = "tipo de procesador desconocido: " + type;
  return nullptr;
}

static std::string lower(std::string s) {
  for (auto& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  return s;
}

bool set_param_by_name(Processor& p, const std::string& name, float value, std::string& error) {
  const std::string want = lower(name);
  for (const auto& info : p.params()) {
    if (lower(info.name) == want) return p.set_param(info.id, value);
  }
  for (const auto& info : p.params()) {
    if (lower(info.name).find(want) != std::string::npos) return p.set_param(info.id, value);
  }
  error = "\"" + p.name() + "\" no tiene un parámetro llamado \"" + name + "\"";
  return false;
}

}  // namespace dspaes::host
