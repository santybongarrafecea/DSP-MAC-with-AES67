#include "demo_plugins.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>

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
}  // namespace

std::vector<mixer::CatalogEntry> demo_catalog() {
  std::vector<mixer::CatalogEntry> out;
  for (const auto& s : kSpecs) out.push_back({s.id, s.name, "Demo", {}, {}});
  out.push_back({"demo:tune", "Demo Tune", "Demo", {}, {}});
  return out;
}

std::unique_ptr<host::Processor> create_demo(const std::string& id) {
  if (id == "demo:tune") return std::make_unique<DemoTune>();
  for (const auto& s : kSpecs) {
    if (id == s.id) return std::make_unique<DemoProcessor>(s.name, s.us, s.lat);
  }
  return nullptr;
}

}  // namespace dspaes::demo
