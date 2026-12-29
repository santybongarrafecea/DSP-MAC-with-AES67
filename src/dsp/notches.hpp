// Filtros angostos para el acople que se le escapa a la red.
//
// Escuchan lo que sale hacia el PA. Un acople se reconoce por tres cosas juntas: es un pico
// angosto, se queda clavado en la misma frecuencia y no se cae. Una nota cantada también es un
// pico, pero la afinación de una voz siempre se mueve un poco. Cuando un pico cumple, se baja
// solo esa frecuencia, de a pasos, hasta que deja de sostenerse; después el filtro se va soltando.
//
// Son filtros IIR: no agregan latencia. process() no reserva memoria.
#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

namespace defeedback {

struct NotchTuning {
  float prominence_db = 15;  // cuánto sobresale el pico de lo que tiene alrededor
  float floor_db = -60;      // por debajo de este nivel no se mira
  float drift_cents = 4;     // cuánto se puede mover y seguir siendo acople
  float drift_hz = 0.8f;     // lo mismo para graves, donde un cent es muy poco
  int frames = 14;           // cuadros seguidos (10,7 ms cada uno) para decidir
  int harmonic = 2;          // si parece parte de una nota (tiene armónicos vecinos), cuántas veces más espera
  float fall_db = 3;         // si en ese tiempo cae más que esto, se está apagando solo
  float step_db = 6, max_db = 24;
  float q = 14;              // ancho: 1/10 de octava
  float hold_s = 10, release_db_s = 1;
};

template <class RealFft>
class Notches {
 public:
  static constexpr int kN = 4096, kStep = 512, kMax = 20, kTracks = 24;

  explicit Notches(NotchTuning t = {}) : t_(t), fft_(kN), ring_(kN, 0.0f), win_(kN), buf_(kN), spec_(kN / 2 + 1), db_(kN / 2 + 1) {
    for (int n = 0; n < kN; ++n) win_[n] = 0.5f - 0.5f * float(std::cos(2 * M_PI * (n + 0.5) / kN));
    for (float w : win_) sum_ += w;
  }

  // Un bloque, en el lugar. n tiene que dividir a kStep.
  void process(float* io, int n) {
    for (auto& f : f_)
      if (f.on) filter(f, io, n);
    for (int i = 0; i < n; ++i) ring_[size_t(pos_ + i)] = io[i];
    pos_ = (pos_ + n) % kN;
    if (pos_ % kStep == 0) analyze();
  }

  // Olvida los cortes y lo escuchado. Tampoco reserva memoria.
  void reset() {
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    std::fill(f_, f_ + kMax, Filter{});
    std::fill(tr_, tr_ + kTracks, Track{});
    pos_ = 0;
  }

  struct Active { float hz, db; };
  int active(Active* out) const {
    int c = 0;
    for (const auto& f : f_)
      if (f.on) out[c++] = {f.hz, f.target};
    return c;
  }
  int fired() const { return fired_; }  // cuántas veces actuó, para medir

 private:
  struct Filter {
    bool on = false;
    float hz = 0, target = 0, now = 0, idle = 0;
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  };
  struct Track {
    int age = 0;
    float hz = 0, lo = 0, hi = 0, start_db = 0, db = 0;
    bool seen = false;
  };

  void filter(Filter& f, float* io, int n) {
    if (f.now != f.target) {
      f.now += std::clamp(f.target - f.now, -1.0f, 0.2f);  // baja en unos 8 ms, sube despacio
      const double a = std::pow(10.0, f.now / 40.0), w = 2 * M_PI * f.hz / 48000.0;
      const double al = std::sin(w) / (2 * t_.q), c = std::cos(w), d = 1 + al / a;
      // Corte con ancho fijo aunque cambie la profundidad.
      f.b0 = float((1 + al * a) / d), f.b1 = float(-2 * c / d), f.b2 = float((1 - al * a) / d);
      f.a1 = f.b1, f.a2 = float((1 - al / a) / d);
    }
    for (int i = 0; i < n; ++i) {
      const float x = io[i], y = f.b0 * x + f.z1;
      f.z1 = f.b1 * x - f.a1 * y + f.z2;
      f.z2 = f.b2 * x - f.a2 * y;
      io[i] = y;
    }
    if (std::fabs(f.z1) + std::fabs(f.z2) < 1e-15f) f.z1 = f.z2 = 0;
    if (f.now > -0.05f && f.target > -0.05f) f.on = false;
  }

  void analyze() {
    for (int n = 0; n < kN; ++n) buf_[n] = ring_[size_t((pos_ + n) % kN)] * win_[n];
    fft_.forward(buf_.data(), spec_.data());
    const float scale = 4.0f / (sum_ * sum_);  // un seno de amplitud 1 da 0 dB
    for (int k = 0; k <= kN / 2; ++k) db_[k] = 10 * std::log10(std::norm(spec_[k]) * scale + 1e-12f);

    const float dt = float(kStep) / 48000;
    for (auto& f : f_)
      if (f.on && (f.idle += dt) > t_.hold_s) f.target = std::min(0.0f, f.target + t_.release_db_s * dt);

    for (auto& t : tr_) t.seen = false;
    for (int k = 8; k < 1500; ++k) {  // 94 Hz a 17,6 kHz
      const float p = db_[k];
      if (p < t_.floor_db || p < db_[k - 1] || p <= db_[k + 1]) continue;
      float side = 0;
      for (int d = 4; d <= 8; ++d) side += db_[k - std::min(d, k - 1)] + db_[k + d];
      if (p - side / 10 < t_.prominence_db) continue;
      const float l = db_[k - 1], r = db_[k + 1];
      const float hz = (k + 0.5f * (l - r) / (l - 2 * p + r - 1e-9f)) * 48000.0f / kN;
      follow(hz, p);
    }
    for (auto& t : tr_) {
      if (!t.seen) t.age = 0;
      if (t.age < t_.frames) continue;
      if (t.age < t_.frames * t_.harmonic && in_a_note(t.hz)) continue;
      if (t.db > t.start_db - t_.fall_db) cut(t.hz);
      t.age = t_.frames / 2;  // si sigue, se baja otro paso más pronto
      t.lo = t.hi = t.hz, t.start_db = t.db;
    }
  }

  bool peak_near(float hz, float min_db) const {
    const int k = int(std::lround(hz * kN / 48000.0f));
    if (k < 3 || k > kN / 2 - 10) return false;
    const int m = int(std::max_element(&db_[size_t(k - 2)], &db_[size_t(k + 3)]) - db_.data());
    const float side = 0.5f * (db_[size_t(std::max(0, m - 5))] + db_[size_t(m + 5)]);
    return db_[size_t(m)] > min_db && db_[size_t(m)] - side > 10;
  }

  // Una voz da una escalera de picos parejos. Si a los dos lados hay picos a la misma distancia,
  // y esa distancia divide a la frecuencia, es muy probable que sea una nota.
  bool in_a_note(float hz) const {
    const float ref = db_[size_t(std::lround(hz * kN / 48000.0f))] - 30;
    for (int m = 1; m <= 12; ++m) {
      const float f0 = hz / m;
      if (f0 < 80) break;
      if (f0 > 1100) continue;
      if (peak_near(hz + f0, ref) && peak_near(m > 1 ? hz - f0 : hz + 2 * f0, ref)) return true;
    }
    return false;
  }

  void follow(float hz, float db) {
    const float tol = std::max(t_.drift_hz, hz * t_.drift_cents * 0.000578f);
    Track* spare = nullptr;
    for (auto& t : tr_) {
      if (!t.age) {
        spare = &t;
        continue;
      }
      if (t.seen || std::fabs(hz - t.hz) > tol) continue;
      const float lo = std::min(t.lo, hz), hi = std::max(t.hi, hz);
      if (hi - lo > tol) continue;
      t.lo = lo, t.hi = hi, t.hz += 0.3f * (hz - t.hz), t.db = db, t.seen = true, ++t.age;
      return;
    }
    if (spare) *spare = {1, hz, hz, hz, db, db, true};
  }

  void cut(float hz) {
    ++fired_;
    Filter* best = nullptr;
    for (auto& f : f_)
      if (f.on && std::fabs(f.hz - hz) < hz * 0.25f / t_.q) best = &f;
    if (!best) {
      for (auto& f : f_)
        if (!f.on) best = &f;
      if (!best) {
        // No quedan: se va soltando el que menos hace, sin salto. Si el pico sigue, en el próximo
        // aviso ya hay lugar.
        std::max_element(f_, f_ + kMax, [](const Filter& a, const Filter& b) { return a.target < b.target; })->target = 0;
        return;
      }
      *best = {};
      best->on = true, best->hz = hz;
    }
    best->target = std::max(-t_.max_db, best->target - t_.step_db);
    best->idle = 0;
  }

  NotchTuning t_;
  RealFft fft_;
  std::vector<float> ring_, win_, buf_;
  std::vector<std::complex<float>> spec_;
  std::vector<float> db_;
  float sum_ = 0;
  int pos_ = 0, fired_ = 0;
  Filter f_[kMax];
  Track tr_[kTracks];
};

}  // namespace defeedback
