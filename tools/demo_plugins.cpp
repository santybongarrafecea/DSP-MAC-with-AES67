#include "demo_plugins.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "host/builtin.hpp"

namespace dspaes::demo {

namespace {
struct Spec {
  const char* id;
  const char* name;
  double us;      // microsegundos de "trabajo" por bloque de 1 ms
  uint32_t lat;   // muestras
};
const Spec kSpecs[] = {
    {"demo:eq", "Demo EQ", 6, 0},
    {"demo:comp", "Demo Compresor", 12, 0},
    {"demo:deesser", "Demo De-esser", 10, 0},
    {"demo:multiband", "Demo Multibanda Dinámico", 35, 64},
    {"demo:linear", "Demo EQ de Fase Lineal", 45, 1024},
    {"demo:reverb", "Demo Reverb", 80, 0},
    {"demo:limiter", "Demo Limitador con Anticipación", 25, 48},
};

// Delay y reverb simulados para probar el TAP general. El delay suena de verdad (eco con
// realimentación); la reverb solo publica sus parámetros. Uno da el tiempo en ms y el otro como
// un VST3: valor de 0 a 1 y texto.
class DemoDelay : public host::Processor {
 public:
  std::string name() const override { return "Demo Delay"; }
  bool prepare(double rate, uint32_t, int ch, std::string&) override {
    rate_ = rate;
    buf_.assign(size_t(ch), std::vector<float>(size_t(rate * 2) + 1, 0.0f));
    return true;
  }
  void process(float* const* io, int ch, uint32_t n) override {
    const size_t size = buf_.empty() ? 0 : buf_[0].size();
    if (!size) return;
    const size_t d = std::min(size - 1, size_t(std::max(1.0, vals_[0].load() * rate_ / 1000.0)));
    const float fb = vals_[1].load() / 100.0f, mix = vals_[2].load() / 100.0f;
    for (uint32_t i = 0; i < n; ++i) {
      for (int c = 0; c < std::min(ch, int(buf_.size())); ++c) {
        auto& b = buf_[size_t(c)];
        const float echo = b[(pos_ + size - d) % size];
        b[pos_] = io[c][i] + echo * fb;
        io[c][i] += echo * mix;
      }
      pos_ = (pos_ + 1) % size;
    }
  }
  std::vector<host::ParamInfo> params() const override {
    return {{0, "Delay Time", 1, 2000, 350, "ms"}, {1, "Feedback", 0, 95, 30, "%"}, {2, "Mix", 0, 100, 30, "%"}};
  }
  bool set_param(uint32_t id, float v) override {
    if (id >= vals_.size()) return false;
    vals_[id] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id < vals_.size() ? vals_[id].load() : 0.0f; }

 private:
  double rate_ = 48000;
  std::vector<std::vector<float>> buf_;
  size_t pos_ = 0;
  std::array<std::atomic<float>, 3> vals_{{{350.0f}, {30.0f}, {30.0f}}};
};
class DemoHall : public host::Processor {
 public:
  std::string name() const override { return "Demo Hall"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    return {{0, "PreDelay", 0, 1, 0.3f, ""}, {1, "Reverb Time", 0, 1, 0.5f, ""}, {2, "Mix", 0, 1, 0.3f, ""}};
  }
  bool set_param(uint32_t id, float v) override {
    if (id >= vals_.size()) return false;
    vals_[id] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id < vals_.size() ? vals_[id].load() : 0.0f; }
  std::string param_text(uint32_t id, float v) const override {
    char b[32];
    if (id == 0) std::snprintf(b, sizeof b, "%.1f ms", double(v) * double(v) * 250.0);
    else if (id == 1) std::snprintf(b, sizeof b, "%.2f s", 0.1 + double(v) * 9.9);
    else std::snprintf(b, sizeof b, "%.0f %%", double(v) * 100.0);
    return b;
  }

 private:
  std::array<std::atomic<float>, 3> vals_{{{0.3f}, {0.5f}, {0.3f}}};
};
class DemoProcessor : public host::Processor {
 public:
  DemoProcessor(std::string name, double us, uint32_t lat) : name_(std::move(name)), us_(us), delay_(lat) {}
  std::string name() const override { return name_; }
  bool prepare(double rate, uint32_t max_frames, int ch, std::string& e) override {
    return delay_.prepare(rate, max_frames, ch, e);
  }
  void process(float* const* io, int ch, uint32_t n) override {
    const auto end = std::chrono::steady_clock::now() +
                     std::chrono::nanoseconds(int64_t(us_ * 1000.0 * n / 48.0));
    while (std::chrono::steady_clock::now() < end) {
    }
    delay_.process(io, ch, n);
    const float g = std::pow(10.0f, vals_[2].load() / 20.0f);
    for (int c = 0; c < ch; ++c)
      for (uint32_t i = 0; i < n; ++i) io[c][i] *= g;
  }
  uint32_t latency_samples() const override { return delay_.latency_samples(); }
  // Parámetros de muestra para probar el panel (solo "Salida" cambia el audio).
  std::vector<host::ParamInfo> params() const override {
    return {{0, "Umbral", -60, 0, -18, "dB"}, {1, "Ratio", 1, 20, 4, ":1"},
            {2, "Salida", -24, 24, 0, "dB"}, {3, "Ataque", 0.1f, 100, 10, "ms"}};
  }
  bool set_param(uint32_t id, float v) override {
    if (id >= vals_.size()) return false;
    vals_[id] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id < vals_.size() ? vals_[id].load() : 0.0f; }

 private:
  std::string name_;
  double us_;
  host::DelayProcessor delay_;
  std::array<std::atomic<float>, 4> vals_{{{-18.0f}, {4.0f}, {0.0f}, {10.0f}}};
};
// Afinador simulado (como Auto-Tune o Waves Tune) para probar la tonalidad global: no
// cambia el audio, pero publica "Key" y "Scale" con texto como los plugins reales.
class DemoTune : public host::Processor {
 public:
  std::string name() const override { return "Demo Tune"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    return {{0, "Key", 0, 16, 0, ""}, {1, "Scale", 0, 4, 0, ""}, {2, "Retune Speed", 0, 400, 20, "ms"}};
  }
  bool set_param(uint32_t id, float v) override {
    if (id >= vals_.size()) return false;
    vals_[id] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id < vals_.size() ? vals_[id].load() : 0.0f; }
  std::string param_text(uint32_t id, float v) const override {
    // Como varios afinadores reales: sostenidos y bemoles por separado.
    static const char* keys[17] = {"C", "C#", "Db", "D", "D#", "Eb", "E", "F", "F#",
                                   "Gb", "G", "G#", "Ab", "A", "A#", "Bb", "B"};
    static const char* scales[5] = {"Major", "Minor", "Chromatic", "Harmonic Minor", "Melodic Minor"};
    const int i = int(std::lround(v));
    if (id == 0 && i >= 0 && i < 17) return keys[i];
    if (id == 1 && i >= 0 && i < 5) return scales[i];
    if (id == 2) return std::to_string(i) + " ms";
    return "";
  }

 private:
  std::array<std::atomic<float>, 3> vals_{{{0.0f}, {0.0f}, {20.0f}}};
};
// Canal tipo SSL simulado, con nombres de parámetros como los del SSLChannel de Waves, para
// probar el panel propio: perillas continuas, perillas por pasos y botones.
struct SslParam {
  const char* name;
  float min, max, def;
  const char* unit;
  int steps;                     // 0 continuo
  std::vector<const char*> labels;
};
const std::vector<SslParam>& ssl_params() {
  static const std::vector<SslParam> p = {
      {"CMP Ratio", 1, 20, 4, ":1", 0, {}},
      {"CMP Thresh", -20, 10, 0, "dB", 0, {}},
      {"CMP Release", 0, 4, 1, "", 4, {"0.1 s", "0.3 s", "0.6 s", "1.2 s", "Auto"}},
      {"CMP Fast Atk", 0, 1, 0, "", 1, {"Off", "On"}},
      {"EXP Range", 0, 40, 0, "dB", 0, {}},
      {"EXP Thresh", -30, 10, -30, "dB", 0, {}},
      {"EXP Release", 0.1f, 4, 0.5f, "s", 0, {}},
      {"EXP Fast Atk", 0, 1, 0, "", 1, {"Off", "On"}},
      {"EXP Gate", 0, 1, 0, "", 1, {"Exp", "Gate"}},
      {"HP Frq", 0, 350, 0, "Hz", 0, {}},
      {"LP Frq", 3000, 22000, 22000, "Hz", 0, {}},
      {"LF Gain", -18, 18, 0, "dB", 0, {}},
      {"LF Frq", 30, 480, 100, "Hz", 0, {}},
      {"LF Bell", 0, 1, 0, "", 1, {"Shelf", "Bell"}},
      {"LMF Gain", -18, 18, 0, "dB", 0, {}},
      {"LMF Frq", 200, 2500, 600, "Hz", 0, {}},
      {"LMF Q", 0.5f, 2.5f, 1, "", 0, {}},
      {"HMF Gain", -18, 18, 0, "dB", 0, {}},
      {"HMF Frq", 600, 7000, 2000, "Hz", 0, {}},
      {"HMF Q", 0.5f, 2.5f, 1, "", 0, {}},
      {"HF Gain", -18, 18, 0, "dB", 0, {}},
      {"HF Frq", 1500, 16000, 8000, "Hz", 0, {}},
      {"HF Bell", 0, 1, 0, "", 1, {"Shelf", "Bell"}},
      {"EQ Dyn SC", 0, 1, 0, "", 1, {"Off", "On"}},
      {"Fltr Split", 0, 1, 0, "", 1, {"Off", "On"}},
      {"Pre Dyn", 0, 1, 0, "", 1, {"Off", "On"}},
      {"Phase", 0, 1, 0, "", 1, {"0°", "180°"}},
      {"Gain", -18, 18, 0, "dB", 0, {}},
      {"Analog", 0, 1, 1, "", 1, {"Off", "On"}},
  };
  return p;
}
class DemoSsl : public host::Processor {
 public:
  DemoSsl() {
    for (size_t i = 0; i < ssl_params().size(); ++i) vals_[i] = ssl_params()[i].def;
  }
  std::string name() const override { return "Demo SSLChannel"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const* io, int ch, uint32_t n) override {
    const float g = std::pow(10.0f, vals_[27].load() / 20.0f) * (vals_[26].load() > 0.5f ? -1.0f : 1.0f);
    for (int c = 0; c < ch; ++c)
      for (uint32_t i = 0; i < n; ++i) io[c][i] *= g;
  }
  std::vector<host::ParamInfo> params() const override {
    std::vector<host::ParamInfo> out;
    for (size_t i = 0; i < ssl_params().size(); ++i) {
      const auto& p = ssl_params()[i];
      host::ParamInfo q{uint32_t(i), p.name, p.min, p.max, p.def, p.unit};
      q.steps = p.steps;
      out.push_back(q);
    }
    return out;
  }
  bool set_param(uint32_t id, float v) override {
    if (id >= ssl_params().size()) return false;
    const auto& p = ssl_params()[id];
    v = std::min(p.max, std::max(p.min, v));
    if (p.steps) v = std::round(v);
    vals_[id] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id < ssl_params().size() ? vals_[id].load() : 0.0f; }
  std::string param_text(uint32_t id, float v) const override {
    if (id >= ssl_params().size()) return "";
    const auto& p = ssl_params()[id];
    if (p.steps) {
      const int k = int(std::lround(v));
      return k >= 0 && size_t(k) < p.labels.size() ? p.labels[size_t(k)] : "";
    }
    if (std::string(p.name) == "HP Frq" && v < 16) return "Off";
    char b[32];
    if (std::string(p.unit) == "Hz" && v >= 1000) std::snprintf(b, sizeof b, "%.2f kHz", double(v) / 1000.0);
    else std::snprintf(b, sizeof b, std::fabs(v) >= 100 ? "%.0f%s%s" : "%.1f%s%s", double(v), *p.unit ? " " : "", p.unit);
    return b;
  }

 private:
  std::array<std::atomic<float>, 29> vals_{};
};
}  // namespace

std::vector<mixer::CatalogEntry> demo_catalog() {
  std::vector<mixer::CatalogEntry> out;
  for (const auto& s : kSpecs) out.push_back({s.id, s.name, "Demo", {}, {}});
  out.push_back({"demo:tune", "Demo Tune", "Demo", {}, {}});
  out.push_back({"demo:delay", "Demo Delay", "Demo", {}, {}});
  out.push_back({"demo:hall", "Demo Hall", "Demo", {}, {}});
  out.push_back({"demo:ssl", "Demo SSLChannel", "Demo", {}, {}});
  return out;
}

std::unique_ptr<host::Processor> create_demo(const std::string& id) {
  if (id == "demo:tune") return std::make_unique<DemoTune>();
  if (id == "demo:delay") return std::make_unique<DemoDelay>();
  if (id == "demo:hall") return std::make_unique<DemoHall>();
  if (id == "demo:ssl") return std::make_unique<DemoSsl>();
  for (const auto& s : kSpecs) {
    if (id == s.id) return std::make_unique<DemoProcessor>(s.name, s.us, s.lat);
  }
  return nullptr;
}

}  // namespace dspaes::demo
