#include "host/defeedback_processor.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numeric>
#include <vector>

#include "dsp/defeedback.hpp"
#include "dsp/notches.hpp"

namespace dspaes::host {
namespace {

constexpr uint32_t kHop = uint32_t(defeedback::kHop);

std::mutex g_mutex;
DeFeedbackConfig g_config;

// Copia reemplazando NaN e infinitos por cero: uno que venga de un plugin anterior quedaría para
// siempre en la memoria de la red. Trabaja con los bits como enteros porque este archivo se compila
// con -ffast-math: ahí el compilador supone que ningún float es NaN y borra el control.
void copy_finite(const float* from, float* to, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b;
    std::memcpy(&b, from + i, sizeof b);
    if ((b & 0x7f800000u) == 0x7f800000u) b = 0;
    std::memcpy(to + i, &b, sizeof b);
  }
}

class DeFeedbackProcessor : public Processor {
 public:
  DeFeedbackProcessor(std::shared_ptr<const defeedback::Model> model, uint32_t block)
      : model_(std::move(model)), extra_(block ? kHop - std::gcd(block, kHop) : kHop) {}

  std::string name() const override { return "De-feedback"; }

  bool prepare(double sample_rate, uint32_t max_frames, int channels, std::string& error) override {
    if (std::lround(sample_rate) != 48000) {
      error = "el de-feedback solo funciona a 48 kHz (el audio está a " +
              std::to_string(std::lround(sample_rate)) + " Hz)";
      return false;
    }
    channels_.clear();
    for (int c = 0; c < channels; ++c) {
      channels_.push_back(std::make_unique<Channel>(*model_));
      auto& ch = *channels_.back();
      ch.out.assign(size_t(max_frames) + 2 * kHop, 0.0f);
      ch.ready = extra_;  // silencio inicial: la demora que hace falta para juntar de a 64
      latency_ = extra_ + uint32_t(ch.net.latency());
    }
    return true;
  }

  void process(float* const* io, int channels, uint32_t frames) override {
    const int n = std::min(channels, int(channels_.size()));
    for (int c = 0; c < n; ++c) run(*channels_[size_t(c)], io[c], frames);
  }

  void set_active(bool active) override { active_ = active; }
  uint32_t latency_samples() const override { return latency_; }

 private:
  struct Channel {
    explicit Channel(const defeedback::Model& m) : net(m) {}
    defeedback::Processor net;
    // Después de la red, filtros angostos para las frecuencias que igual acoplan.
    defeedback::Notches<defeedback::RealFft> notches;
    bool notching = false;
    bool odd = false;  // bloque impar: en esos la red no calcula
    float in[kHop] = {};
    uint32_t filled = 0;     // muestras juntadas en `in`
    std::vector<float> out;  // muestras listas: out[0 .. ready)
    uint32_t ready = 0;
  };

  // Desactivado, los filtros paran y olvidan sus cortes: al volver a activar se arranca limpio.
  // Arrancan siempre en un bloque par, así su análisis (cada 8 bloques) cae en uno impar y no se
  // junta con el cálculo de la red.
  void notch(Channel& ch) {
    if (!active_ && ch.notching) {
      ch.notches.reset();
      ch.notching = false;
    }
    if (active_ && !ch.odd) ch.notching = true;
    if (ch.notching) ch.notches.process(ch.in, int(kHop));
    ch.odd = !ch.odd;
  }

  void run(Channel& ch, float* io, uint32_t frames) {
    for (uint32_t pos = 0; pos < frames;) {
      const uint32_t n = std::min(frames - pos, kHop - ch.filled);
      copy_finite(io + pos, ch.in + ch.filled, n);
      ch.filled += n;
      pos += n;
      if (ch.filled < kHop) break;
      ch.net.process(ch.in);
      notch(ch);
      ch.filled = 0;
      if (ch.ready + kHop <= ch.out.size()) {
        std::memcpy(ch.out.data() + ch.ready, ch.in, sizeof ch.in);
        ch.ready += kHop;
      }
    }
    // Si el motor entrega un bloque distinto del anunciado pueden faltar muestras: se completa
    // con silencio una vez y de ahí en más queda con esa demora.
    const uint32_t missing = frames > ch.ready ? frames - ch.ready : 0;
    std::fill(io, io + missing, 0.0f);
    const uint32_t take = frames - missing;
    std::memcpy(io + missing, ch.out.data(), take * sizeof(float));
    ch.ready -= take;
    std::memmove(ch.out.data(), ch.out.data() + take, ch.ready * sizeof(float));
  }

  std::shared_ptr<const defeedback::Model> model_;
  uint32_t extra_;
  uint32_t latency_ = 0;
  bool active_ = true;
  std::vector<std::unique_ptr<Channel>> channels_;
};

}  // namespace

void configure_defeedback(DeFeedbackConfig cfg) {
  std::lock_guard<std::mutex> lk(g_mutex);
  g_config = std::move(cfg);
}

std::unique_ptr<Processor> create_defeedback(std::string& error) {
  DeFeedbackConfig cfg;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    cfg = g_config;
  }
  if (cfg.model_path.empty()) {
    error = "falta elegir el modelo del de-feedback (--defeedback-model)";
    return nullptr;
  }
  auto model = std::make_shared<defeedback::Model>();
  std::string e;
  if (!model->load(cfg.model_path, e)) {
    error = "no se pudo cargar el modelo del de-feedback: " + e;
    return nullptr;
  }
  return std::make_unique<DeFeedbackProcessor>(std::move(model), cfg.block);
}

}  // namespace dspaes::host
