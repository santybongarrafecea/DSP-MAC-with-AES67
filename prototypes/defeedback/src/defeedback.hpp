// De-feedback por aislamiento de voz, de baja latencia.
//
// Cada 128 muestras (a 48 kHz) una red recurrente chica mira el espectro de las últimas 1024
// y estima cuánto de cada banda es voz directa; el resto (PA, sala, escenario) se baja.
//
// Hay dos formas de aplicar esas ganancias, según el modelo:
//  - Síntesis corta (DFF3): se multiplica la STFT y se reconstruye con una ventana de 128.
//    Agrega 64 muestras (1,3 ms) y respeta la fase de la voz: con ganancias tipo Wiener calculadas con la voz
//    conocida y una banda 8 dB más baja, deja unos 17 dB de voz contra error.
//  - Ecualizador de fase mínima (DFF1 y DFF2): no agrega latencia y corta más profundo un tono
//    angosto, pero al mover rápido los cortes gira la fase y deforma la voz: con esas
//    mismas ganancias deja unos 8 dB. Una red que corta más suave pierde bastante menos: con los
//    pesos de la versión 1 la diferencia entre las dos formas es de menos de 1 dB.
//
// No depende de nada externo y process() no reserva memoria, así que sirve para el hilo
// de audio.
#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace defeedback {

constexpr int kFft = 1024, kHop = 64, kBins = kFft / 2 + 1;
constexpr int kNetEvery = 2;  // la red corre cada 2 hops (128 muestras)
constexpr int kTaps = kFft - kHop;   // largo del ecualizador
constexpr float kMinGain = 1e-3f;    // -60 dB
constexpr double kPi = 3.14159265358979323846;
using cpx = std::complex<float>;

// Producto escrito a mano: el operador de std::complex controla NaN y es mucho más lento.
inline cpx mul(cpx a, cpx b) {
  return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}

// FFT compleja radix-2 en el lugar.
class Fft {
 public:
  explicit Fft(int n) : n_(n), rev_(n), tw_(n / 2) {
    int bits = 0;
    while ((1 << bits) < n) ++bits;
    for (int i = 0; i < n; ++i) {
      int r = 0;
      for (int b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
      rev_[i] = r;
    }
    for (int i = 0; i < n / 2; ++i) {
      const double a = -2 * kPi * i / n;
      tw_[i] = {float(std::cos(a)), float(std::sin(a))};
    }
  }
  void run(cpx* x, bool inverse) const {
    for (int i = 0; i < n_; ++i)
      if (i < rev_[i]) std::swap(x[i], x[rev_[i]]);
    for (int len = 2; len <= n_; len <<= 1) {
      const int half = len / 2, step = n_ / len;
      for (int i = 0; i < n_; i += len)
        for (int k = 0; k < half; ++k) {
          const cpx w = inverse ? std::conj(tw_[k * step]) : tw_[k * step];
          const cpx t = mul(x[i + k + half], w);
          x[i + k + half] = x[i + k] - t;
          x[i + k] += t;
        }
    }
  }

 private:
  int n_;
  std::vector<int> rev_;
  std::vector<cpx> tw_;
};

// FFT real de n puntos usando una compleja de n/2.
class RealFft {
 public:
  explicit RealFft(int n) : n_(n), fft_(n / 2), z_(n / 2), tw_(n / 2 + 1) {
    for (int i = 0; i <= n / 2; ++i) {
      const double a = -2 * kPi * i / n;
      tw_[i] = {float(std::cos(a)), float(std::sin(a))};
    }
  }
  void forward(const float* x, cpx* out) {
    const int m = n_ / 2;
    for (int i = 0; i < m; ++i) z_[i] = {x[2 * i], x[2 * i + 1]};
    fft_.run(z_.data(), false);
    for (int k = 0; k <= m; ++k) {
      const cpx a = z_[k % m], b = std::conj(z_[(m - k) % m]);
      const cpx even = 0.5f * (a + b), d = 0.5f * (a - b);
      out[k] = even + mul(tw_[k], cpx(d.imag(), -d.real()));
    }
  }
  void inverse(const cpx* in, float* x) {
    const int m = n_ / 2;
    for (int k = 0; k < m; ++k) {
      const cpx a = in[k], b = std::conj(in[m - k]);
      const cpx even = 0.5f * (a + b), odd = mul(0.5f * (a - b), std::conj(tw_[k]));
      z_[k] = even + cpx(-odd.imag(), odd.real());
    }
    fft_.run(z_.data(), true);
    const float s = 1.0f / m;
    for (int i = 0; i < m; ++i) {
      x[2 * i] = z_[i].real() * s;
      x[2 * i + 1] = z_[i].imag() * s;
    }
  }

 private:
  int n_;
  Fft fft_;
  std::vector<cpx> z_, tw_;
};

// Capa densa y GRU (misma convención que PyTorch). Pesos guardados por columna para que
// el compilador vectorice el producto.
struct Dense {
  int in = 0, out = 0;
  std::vector<float> w, b;  // w[in][out]
  void add(const float* x, float* y) const {
    for (int i = 0; i < in; ++i) {
      const float v = x[i];
      const float* c = &w[size_t(i) * out];
      for (int j = 0; j < out; ++j) y[j] += v * c[j];
    }
    for (int j = 0; j < out; ++j) y[j] += b[j];
  }
};

struct Gru {
  Dense ih, hh;  // salidas: [reset | update | new]
  std::vector<float> h, a, c;
  void init() {
    h.assign(hh.in, 0.0f);
    a.assign(3 * hh.in, 0.0f);
    c = a;
  }
  void step(const float* x) { step(x, h.data()); }
  // Con el estado afuera: una misma GRU para varias bandas.
  void step(const float* x, float* h) {
    const int n = hh.in;
    std::fill(a.begin(), a.end(), 0.0f);
    std::fill(c.begin(), c.end(), 0.0f);
    ih.add(x, a.data());
    hh.add(h, c.data());
    for (int j = 0; j < n; ++j) {
      const float r = 1.0f / (1.0f + std::exp(-(a[j] + c[j])));
      const float z = 1.0f / (1.0f + std::exp(-(a[n + j] + c[n + j])));
      const float nw = std::tanh(a[2 * n + j] + r * c[2 * n + j]);
      h[j] = (1 - z) * nw + z * h[j];
    }
  }
};

// Modelo cargado del archivo que escribe train/export.py.
struct Model {
  int bands = 0, hidden_in = 0, hidden = 0;
  std::vector<float> to_band;  // [bands][bins]: potencia por banda
  std::vector<float> to_bin;   // [bins][bands]: ganancia por bin
  Dense in, out;
  Gru g1, g2;
  bool min_phase = true;  // cómo se aplican las ganancias (ver arriba)
  // Parte compartida entre bandas (desde DFF2): cada banda con sus vecinas.
  int side = 0, sub = 0, pos_dim = 0;
  std::vector<float> pos;  // [bandas][pos_dim]
  Gru gs;
  Dense sub_out;

  bool load(const std::string& path, std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
      error = "no se pudo abrir " + path;
      return false;
    }
    int32_t hd[4] = {};
    bool ok = std::fread(hd, 4, 4, f) == 4 && (hd[0] == 0x31464644 || hd[0] == 0x32464644 || hd[0] == 0x33464644);  // "DFF1" a "DFF3"
    min_phase = hd[0] != 0x33464644;
    bands = hd[1], hidden_in = hd[2], hidden = hd[3];
    ok = ok && bands > 0 && bands <= kBins && hidden_in > 0 && hidden_in <= 4096 && hidden > 0 &&
         hidden <= 4096;
    auto rd = [&](std::vector<float>& v, size_t n) {
      if (!ok) return;
      v.resize(n);
      ok = std::fread(v.data(), 4, n, f) == n;
    };
    auto dense = [&](Dense& d, int i, int o) {
      d.in = i, d.out = o;
      rd(d.w, size_t(i) * o);
      rd(d.b, o);
    };
    rd(to_band, size_t(bands) * kBins);
    rd(to_bin, size_t(bands) * kBins);
    dense(in, bands, hidden_in);
    dense(g1.ih, hidden_in, 3 * hidden);
    dense(g1.hh, hidden, 3 * hidden);
    dense(g2.ih, hidden, 3 * hidden);
    dense(g2.hh, hidden, 3 * hidden);
    dense(out, 2 * hidden, bands);
    if (ok && hd[0] != 0x31464644) {
      int32_t s[3] = {};
      ok = std::fread(s, 4, 3, f) == 3 && s[0] > 0 && s[0] <= 32 && s[1] > 0 && s[1] <= 1024 && s[2] >= 0 &&
           s[2] <= 64;
      if (ok) {
        side = s[0], sub = s[1], pos_dim = s[2];
        const int n = 2 * side + 2 + pos_dim;
        rd(pos, size_t(bands) * pos_dim);
        dense(gs.ih, n, 3 * sub);
        dense(gs.hh, sub, 3 * sub);
        dense(sub_out, sub, 1);
      }
    }
    std::fclose(f);
    if (!ok) error = "modelo inválido: " + path;
    return ok;
  }
};

class Processor {
 public:
  explicit Processor(const Model& m)
      : m_(m), fft_(kFft), hist_(kFft, 0.0f), wa_(kFft), buf_(kFft), old_(kFft), spec_(kBins),
        raw_(kBins), h_(kBins, cpx(1, 0)), hprev_(h_), feat_(m.bands), hid_(m.hidden_in), cat_(2 * m.hidden), band_(m.bands, 1.0f),
        gain_(kBins, 1.0f), lo_(m.bands), hi_(m.bands), slo_(kBins), shi_(kBins), weight_(kBins),
        sub_h_(size_t(m.bands) * m.sub, 0.0f), sub_x_(2 * m.side + 2 + m.pos_dim), sub_g_(m.bands, 0.0f), ws_(2 * kHop), ola_(kHop, 0.0f) {
    m_.g1.init();
    m_.g2.init();
    if (m.sub) m_.gs.init();
    make_window(wa_.data());
    for (int n = 0; n < 2 * kHop; ++n) {  // con wa_, el producto es una Hann: suma 1
      const double q = std::sin(kPi * (n + 0.5) / (2.0 * kHop));
      ws_[n] = float(q * q / wa_[kFft - 2 * kHop + n]);
    }
    auto range = [](const float* row, int n, int& lo, int& hi) {
      lo = n, hi = 0;
      for (int i = 0; i < n; ++i)
        if (row[i] != 0) lo = std::min(lo, i), hi = i + 1;
      if (lo > hi) lo = hi = 0;
    };
    for (int b = 0; b < m.bands; ++b) range(&m_.to_band[size_t(b) * kBins], kBins, lo_[b], hi_[b]);
    for (int k = 0; k < kBins; ++k) range(&m_.to_bin[size_t(k) * m.bands], m.bands, slo_[k], shi_[k]);
    set_strength(1, 1);
  }

  // Ventana de análisis larga hacia el pasado, que cae rápido en las últimas 64 muestras:
  // la red ve lo más reciente casi sin demora.
  static void make_window(float* wa) {
    const int k = kFft - kHop;
    for (int n = 0; n < kFft; ++n)
      wa[n] = n < k ? float(std::sin(kPi * (n + 0.5) / (2.0 * k)))
                    : float(std::cos(kPi * (n - k + 0.5) / (2.0 * kHop)));
  }

  // Los dos controles: cuánto se limpia en graves y en agudos. 0 = nada, 1 = lo que
  // estima la red, 2 = más agresivo. Transición entre 500 Hz y 3 kHz.
  void set_strength(float low, float high) {
    for (int k = 0; k < kBins; ++k) {
      const float hz = k * 48000.0f / kFft;
      const float t = std::clamp(std::log2(std::max(hz, 1.0f) / 500.0f) / std::log2(6.0f), 0.0f, 1.0f);
      weight_[k] = low + (high - low) * t;
    }
  }

  // Procesa exactamente kHop muestras, en el lugar.
  void process(float* io) {
    std::memmove(hist_.data(), hist_.data() + kHop, sizeof(float) * (kFft - kHop));
    std::memcpy(hist_.data() + kFft - kHop, io, sizeof(float) * kHop);
    if (m_.min_phase) equalize(io);
    else synthesize(io);
  }

  // Latencia que agrega el proceso, además del bloque de 64.
  int latency() const { return m_.min_phase ? 0 : kHop; }

  const std::vector<float>& band_gains() const { return band_; }

 private:
  void synthesize(float* io) {
    for (int n = 0; n < kFft; ++n) buf_[n] = hist_[n] * wa_[n];
    fft_.forward(buf_.data(), spec_.data());
    if (tick_++ % kNetEvery == 0) infer();
    for (int k = 0; k < kBins; ++k) spec_[k] *= gain_[k];
    fft_.inverse(spec_.data(), buf_.data());
    const float* y = buf_.data() + kFft - 2 * kHop;
    for (int n = 0; n < kHop; ++n) {
      io[n] = ola_[n] + y[n] * ws_[n];
      ola_[n] = y[kHop + n] * ws_[kHop + n];
    }
  }

  void equalize(float* io) {
    std::swap(h_, hprev_);  // hprev_ = filtro del bloque anterior
    if (tick_++ % kNetEvery == 0) {
      for (int n = 0; n < kFft; ++n) buf_[n] = hist_[n] * wa_[n];
      fft_.forward(buf_.data(), spec_.data());
      infer();
      design();
    } else {
      h_ = hprev_;
    }
    // Overlap-save: con kTaps coeficientes, las últimas kHop muestras son exactas. Se filtra
    // con el ecualizador anterior y con el nuevo, y se pasa de uno a otro en el bloque.
    fft_.forward(hist_.data(), raw_.data());
    for (int k = 0; k < kBins; ++k) spec_[k] = mul(raw_[k], h_[k]);
    fft_.inverse(spec_.data(), buf_.data());
    for (int k = 0; k < kBins; ++k) spec_[k] = mul(raw_[k], hprev_[k]);
    fft_.inverse(spec_.data(), old_.data());
    for (int n = 0; n < kHop; ++n) {
      const float a = (n + 1.0f) / kHop;
      io[n] = a * buf_[kFft - kHop + n] + (1 - a) * old_[kFft - kHop + n];
    }
  }

  // Ganancia por bin -> respuesta de fase mínima, por cepstrum.
  void design() {
    for (int k = 0; k < kBins; ++k) spec_[k] = std::log(std::max(gain_[k], kMinGain));
    fft_.inverse(spec_.data(), buf_.data());
    for (int n = 1; n < kFft / 2; ++n) buf_[n] *= 2;
    std::fill(buf_.begin() + kFft / 2 + 1, buf_.end(), 0.0f);
    fft_.forward(buf_.data(), spec_.data());
    for (int k = 0; k < kBins; ++k) {
      const float m = std::exp(spec_[k].real()), p = spec_[k].imag();
      spec_[k] = {m * std::cos(p), m * std::sin(p)};
    }
    fft_.inverse(spec_.data(), buf_.data());
    constexpr int kFade = 256;
    for (int n = 0; n < kFade; ++n)
      buf_[kTaps - kFade + n] *= 0.5f + 0.5f * float(std::cos(kPi * (n + 1) / kFade));
    std::fill(buf_.begin() + kTaps, buf_.end(), 0.0f);
    fft_.forward(buf_.data(), h_.data());
  }

  void per_band() {
    for (int b = 0; b < m_.bands; ++b) {
      float* x = sub_x_.data();
      for (int d = -m_.side; d <= m_.side; ++d) *x++ = feat_[std::clamp(b + d, 0, m_.bands - 1)];
      *x++ = band_[b] * 0.2f;
      for (int i = 0; i < m_.pos_dim; ++i) *x++ = m_.pos[size_t(b) * m_.pos_dim + i];
      float* h = &sub_h_[size_t(b) * m_.sub];
      m_.gs.step(sub_x_.data(), h);
      sub_g_[b] = 0;
      m_.sub_out.add(h, &sub_g_[b]);
    }
    for (int b = 0; b < m_.bands; ++b) band_[b] += sub_g_[b];
  }

  void infer() {
    for (int b = 0; b < m_.bands; ++b) {
      const float* row = &m_.to_band[size_t(b) * kBins];
      float p = 0;
      for (int k = lo_[b]; k < hi_[b]; ++k) p += row[k] * std::norm(spec_[k]);
      feat_[b] = (std::log10(p + 1e-8f) + 3.0f) * 0.5f;
    }
    std::fill(hid_.begin(), hid_.end(), 0.0f);
    m_.in.add(feat_.data(), hid_.data());
    for (float& v : hid_) v = std::tanh(v);
    m_.g1.step(hid_.data());
    m_.g2.step(m_.g1.h.data());
    std::copy(m_.g1.h.begin(), m_.g1.h.end(), cat_.begin());
    std::copy(m_.g2.h.begin(), m_.g2.h.end(), cat_.begin() + m_.hidden);
    std::fill(band_.begin(), band_.end(), 0.0f);
    m_.out.add(cat_.data(), band_.data());
    if (m_.sub) per_band();
    for (float& v : band_) v = 1.0f / (1.0f + std::exp(-v));
    for (int k = 0; k < kBins; ++k) {
      const float* row = &m_.to_bin[size_t(k) * m_.bands];
      float g = 0;
      for (int b = slo_[k]; b < shi_[k]; ++b) g += row[b] * band_[b];
      gain_[k] = weight_[k] == 1.0f ? g : std::pow(std::max(g, 1e-4f), weight_[k]);
    }
  }

  Model m_;
  RealFft fft_;
  std::vector<float> hist_, wa_, buf_, old_;
  std::vector<cpx> spec_, raw_, h_, hprev_;
  std::vector<float> feat_, hid_, cat_, band_, gain_;
  std::vector<int> lo_, hi_, slo_, shi_;
  std::vector<float> weight_;
  std::vector<float> sub_h_, sub_x_, sub_g_;
  std::vector<float> ws_, ola_;
  uint32_t tick_ = 0;
};

}  // namespace defeedback
