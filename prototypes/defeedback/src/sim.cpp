// Simulador del lazo micrófono -> proceso -> PA -> sala -> micrófono, muestra por muestra
// de verdad (en bloques de 64). Biblioteca C para usar desde Python con ctypes.
#include "defeedback.hpp"
#include "notches.hpp"

using namespace defeedback;

namespace {
// Convolución particionada uniforme, bloques de kHop.
class Convolver {
 public:
  Convolver(const float* h, int len) : fft_(2 * kHop), parts_((len + kHop - 1) / kHop), in_(2 * kHop, 0.0f) {
    H_.assign(size_t(parts_) * kB, 0), X_ = H_;
    std::vector<float> t(2 * kHop);
    for (int p = 0; p < parts_; ++p) {
      std::fill(t.begin(), t.end(), 0.0f);
      for (int i = 0; i < kHop && p * kHop + i < len; ++i) t[i] = h[p * kHop + i];
      fft_.forward(t.data(), &H_[size_t(p) * kB]);
    }
  }
  void run(const float* x, float* y) {
    std::copy(in_.begin() + kHop, in_.end(), in_.begin());
    std::copy(x, x + kHop, in_.begin() + kHop);
    pos_ = (pos_ + parts_ - 1) % parts_;
    fft_.forward(in_.data(), &X_[size_t(pos_) * kB]);
    float re[kB] = {}, im[kB] = {};
    for (int p = 0; p < parts_; ++p) {
      const float* a = reinterpret_cast<const float*>(&X_[size_t((pos_ + p) % parts_) * kB]);
      const float* b = reinterpret_cast<const float*>(&H_[size_t(p) * kB]);
      for (int k = 0; k < kB; ++k) {
        re[k] += a[2 * k] * b[2 * k] - a[2 * k + 1] * b[2 * k + 1];
        im[k] += a[2 * k] * b[2 * k + 1] + a[2 * k + 1] * b[2 * k];
      }
    }
    cpx s[kB];
    for (int k = 0; k < kB; ++k) s[k] = {re[k], im[k]};
    float t[2 * kHop];
    fft_.inverse(s, t);
    std::copy(t + kHop, t + 2 * kHop, y);
  }

 private:
  static constexpr int kB = kHop + 1;
  RealFft fft_;
  int parts_, pos_ = 0;
  std::vector<float> in_;
  std::vector<cpx> H_, X_;
};
bool g_notches = false;
NotchTuning g_tuning;
int g_fired = 0;
}  // namespace

extern "C" {

// Filtros de acople después del proceso, para las llamadas que sigan. v: valores de NotchTuning
// en orden (null = los de fábrica).
void df_notches(int on, const float* v) {
  g_notches = on, g_tuning = {};
  if (v)
    g_tuning = {v[0], v[1], v[2], v[3], int(v[4]), int(v[5]), v[6], v[7], v[8], v[9], v[10], v[11]};
}
int df_fired() { return g_fired; }  // cuántas veces actuaron en la última llamada

void* df_load(const char* path) {
  auto* m = new Model;
  std::string e;
  if (m->load(path, e)) return m;
  std::fprintf(stderr, "%s\n", e.c_str());
  delete m;
  return nullptr;
}
void df_free(void* m) { delete static_cast<Model*>(m); }

// voice: voz directa en el micrófono; bleed: escenario y ruido en el micrófono.
// h: camino PA -> micrófono, con la latencia del sistema ya incluida y sin las primeras
// kHop muestras (ese bloque es la causalidad del lazo).
// gain[n]: ganancia del PA. limit: el PA satura ahí (0 = sin límite).
// model: null = sin proceso. Salidas: mic y out (lo que sale por el PA).
void df_closed_loop(void* model, const float* voice, const float* bleed, int n, const float* h, int hlen,
                    const float* gain, float limit, float low, float high, float* mic, float* out) {
  Convolver room(h, hlen);
  Processor* p = model ? new Processor(*static_cast<Model*>(model)) : nullptr;
  if (p) p->set_strength(low, high);
  Notches<RealFft> notch(g_tuning);
  float fb[kHop] = {}, x[kHop];
  for (int t = 0; t + kHop <= n; t += kHop) {
    for (int i = 0; i < kHop; ++i) mic[t + i] = x[i] = voice[t + i] + bleed[t + i] + fb[i];
    if (p) p->process(x);
    if (g_notches) notch.process(x, kHop);
    for (int i = 0; i < kHop; ++i) {
      float v = x[i] * gain[t + i];
      if (limit > 0) v = limit * std::tanh(v / limit);
      out[t + i] = v;
    }
    room.run(out + t, fb);
  }
  g_fired = notch.fired();
  delete p;
}

// Lazo abierto: pasa un audio por el proceso (o lo filtra con h si no hay modelo).
void df_process(void* model, const float* in, int n, float low, float high, float* out) {
  Processor p(*static_cast<Model*>(model));
  p.set_strength(low, high);
  Notches<RealFft> notch(g_tuning);
  for (int t = 0; t + kHop <= n; t += kHop) {
    std::copy(in + t, in + t + kHop, out + t);
    p.process(out + t);
    if (g_notches) notch.process(out + t, kHop);
  }
  g_fired = notch.fired();
}
void df_convolve(const float* in, int n, const float* h, int hlen, float* out) {
  Convolver c(h, hlen);
  for (int t = 0; t + kHop <= n; t += kHop) c.run(in + t, out + t);
}
}
