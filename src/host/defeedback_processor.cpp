#include "host/defeedback_processor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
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

// Lo que el hilo de audio deja a la vista para dibujar el espectro. Son atómicos sueltos: escribir
// no espera a nadie. El análisis lo hace el hilo de control, solo cuando alguien mira.
class Scope {
 public:
  explicit Scope(const defeedback::Model& m)
      : model_(m), gain_(size_t(m.bands), 1.0f), shared_gain_(size_t(m.bands)), fft_(kN), win_(kN), buf_(kN),
        sin_(kN / 2 + 1), sout_(kN / 2 + 1) {
    for (auto& g : shared_gain_) g.store(1.0f, std::memory_order_relaxed);
    for (int n = 0; n < kN; ++n) {
      win_[size_t(n)] = 0.5f - 0.5f * float(std::cos(2 * defeedback::kPi * (n + 0.5) / kN));
      sum_ += win_[size_t(n)];
    }
  }

  // Audio: un bloque de kHop, antes y después del de-feedback.
  void before(const float* x) { put(in_, x); }
  void after(const float* x, const std::vector<float>& gains, const defeedback::Notches<defeedback::RealFft>& notches) {
    put(out_, x);
    for (size_t b = 0; b < gain_.size(); ++b) {
      gain_[b] += kSmooth * (gains[b] - gain_[b]);
      shared_gain_[b].store(gain_[b], std::memory_order_relaxed);
    }
    Notches::Active act[Notches::kMax];
    const int n = notches.active(act);
    for (int i = 0; i < Notches::kMax; ++i) {
      uint64_t v = 0;  // frecuencia y nivel juntos, así nunca se leen cruzados
      if (i < n) std::memcpy(&v, &act[i], sizeof v);
      notch_[size_t(i)].store(v, std::memory_order_relaxed);
    }
    pos_.store(pos_.load(std::memory_order_relaxed) + kHop, std::memory_order_release);
  }

  // Control.
  void read(FeedbackView& v) {
    std::lock_guard<std::mutex> lk(mutex_);
    const uint32_t pos = pos_.load(std::memory_order_acquire);
    spectrum(in_, pos, sin_);
    spectrum(out_, pos, sout_);
    for (int k = 0; k < defeedback::kBins; ++k) {
      const float* row = &model_.to_bin[size_t(k) * size_t(model_.bands)];
      float g = 0;
      for (int b = 0; b < model_.bands; ++b) g += row[b] * shared_gain_[size_t(b)].load(std::memory_order_relaxed);
      bin_gain_[size_t(k)] = std::clamp(g, defeedback::kMinGain, 1.0f);
    }

    v = {};
    const float ratio = std::pow(kHigh / kLow, 1.0f / (kPoints - 1)), half = std::sqrt(ratio);
    float hz = kLow;
    for (int i = 0; i < kPoints; ++i, hz *= ratio) {
      v.hz.push_back(hz);
      v.in.push_back(db(peak(sin_, hz / half, hz, hz * half)));
      v.out.push_back(db(peak(sout_, hz / half, hz, hz * half)));
      v.cut.push_back(2 * db(net_gain(hz)));
    }
    for (const auto& a : notch_) {
      const uint64_t bits = a.load(std::memory_order_relaxed);
      FeedbackView::Notch n;
      std::memcpy(&n, &bits, sizeof n);
      if (n.hz > 0 && n.db < -0.5f) v.notches.push_back(n);
    }
    std::sort(v.notches.begin(), v.notches.end(), [](const auto& a, const auto& b) { return a.hz < b.hz; });

    // La voz está abierta si la red deja pasar una buena parte de la zona de la voz y eso tiene
    // nivel. Se cuentan frecuencias y no energía: con un acople fuerte encima, casi toda la energía
    // es del acople y se la baja, aunque la voz esté pasando.
    float kept = 0;
    for (int k = int(150 / kBinHz); k < int(8000 / kBinHz); ++k) {
      const float g = net_gain(float(k) * kBinHz);
      kept += sin_[size_t(k)] * g * g;
    }
    v.level = db(kept / 1.5f);  // 1,5: ancho de la ventana, para que un seno dé su nivel
    int open = 0, total = 0;
    for (size_t i = 0; i < v.hz.size(); ++i) {
      if (v.hz[i] < 200 || v.hz[i] > 5000) continue;
      ++total;
      open += v.cut[i] > -6 && v.in[i] > -75;
    }
    const float part = float(open) / float(total);
    voice_ = v.level > (voice_ ? kLevel - 5 : kLevel) && part > (voice_ ? kOpen / 2 : kOpen);
    v.voice = voice_;
  }

 private:
  using Notches = defeedback::Notches<defeedback::RealFft>;
  static_assert(sizeof(Notches::Active) == sizeof(uint64_t) && sizeof(FeedbackView::Notch) == sizeof(uint64_t));
  static constexpr int kN = 4096, kPoints = 160;
  static constexpr uint32_t kRing = 4 * kN;  // de sobra: mientras se copia, el audio sigue escribiendo
  static constexpr float kBinHz = 48000.0f / kN, kLow = 60, kHigh = 20000;
  static constexpr float kSmooth = 0.05f;  // unos 25 ms
  static constexpr float kLevel = -55, kOpen = 0.2f;  // para abrir; para cerrar, un poco menos
  using Ring = std::array<std::atomic<float>, kRing>;

  static float db(float power) { return 10 * std::log10(power + 1e-12f); }

  void put(Ring& r, const float* x) {
    const uint32_t p = pos_.load(std::memory_order_relaxed) % kRing;
    for (uint32_t i = 0; i < kHop; ++i) r[p + i].store(x[i], std::memory_order_relaxed);
  }

  void spectrum(const Ring& r, uint32_t pos, std::vector<float>& power) {
    for (uint32_t n = 0; n < uint32_t(kN); ++n)
      buf_[n] = r[(pos - uint32_t(kN) + n) % kRing].load(std::memory_order_relaxed) * win_[n];
    fft_.forward(buf_.data(), spec_.data());
    const float scale = 4.0f / (sum_ * sum_);  // un seno de amplitud 1 da 0 dB
    for (size_t k = 0; k < power.size(); ++k) power[k] = std::norm(spec_[k]) * scale;
  }

  // El pico entre dos frecuencias; en graves, donde no entra un bin entero, se interpola.
  static float peak(const std::vector<float>& p, float lo, float mid, float hi) {
    const int a = int(std::ceil(lo / kBinHz)), b = int(std::floor(hi / kBinHz));
    const float x = mid / kBinHz;
    const size_t k = size_t(x);
    float m = p[k] + (x - float(k)) * (p[k + 1] - p[k]);
    for (int i = a; i <= b; ++i) m = std::max(m, p[size_t(i)]);
    return m;
  }

  float net_gain(float hz) const {
    const float x = hz * defeedback::kFft / 48000.0f;
    const size_t k = size_t(x);
    return bin_gain_[k] + (x - float(k)) * (bin_gain_[k + 1] - bin_gain_[k]);
  }

  const defeedback::Model& model_;
  Ring in_{}, out_{};
  std::atomic<uint32_t> pos_{0};
  std::vector<float> gain_;  // solo audio
  std::vector<std::atomic<float>> shared_gain_;
  std::array<std::atomic<uint64_t>, size_t(Notches::kMax)> notch_{};

  std::mutex mutex_;  // solo entre lectores
  defeedback::RealFft fft_;
  std::vector<float> win_, buf_, sin_, sout_;
  std::vector<defeedback::cpx> spec_ = std::vector<defeedback::cpx>(kN / 2 + 1);
  std::array<float, defeedback::kBins> bin_gain_{};
  float sum_ = 0;
  bool voice_ = false;
};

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

  bool feedback_view(FeedbackView& view) override {
    if (channels_.empty()) return false;
    channels_[0]->scope.read(view);
    return true;
  }
  uint32_t latency_samples() const override { return latency_; }

 private:
  struct Channel {
    explicit Channel(const defeedback::Model& m) : net(m), scope(m) {}
    defeedback::Processor net;
    // Después de la red, filtros angostos para las frecuencias que igual acoplan.
    defeedback::Notches<defeedback::RealFft> notches;
    Scope scope;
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
      ch.scope.before(ch.in);
      ch.net.process(ch.in);
      notch(ch);
      ch.scope.after(ch.in, ch.net.band_gains(), ch.notches);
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
