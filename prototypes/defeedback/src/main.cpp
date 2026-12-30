// Pasa un WAV por el de-feedback, o mide latencia y costo de CPU.
//
//   defeedback <modelo.bin> entrada.wav salida.wav [graves 0..2] [agudos 0..2]
//   defeedback <modelo.bin> --medir
#include <chrono>
#include <random>

#include "defeedback.hpp"

using namespace defeedback;

namespace {
uint32_t u32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }

struct Wav {
  int channels = 0;
  uint32_t rate = 0;
  std::vector<float> x;  // intercalado
};

bool read_wav(const std::string& path, Wav& w, std::string& err) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return err = "no se pudo abrir " + path, false;
  std::vector<uint8_t> d;
  uint8_t tmp[65536];
  for (size_t n; (n = std::fread(tmp, 1, sizeof tmp, f)) > 0;) d.insert(d.end(), tmp, tmp + n);
  std::fclose(f);
  if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) || std::memcmp(&d[8], "WAVE", 4))
    return err = path + " no es un WAV", false;
  int fmt = 0, bits = 0;
  for (size_t p = 12; p + 8 <= d.size();) {
    const size_t len = std::min<size_t>(u32(&d[p + 4]), d.size() - p - 8);
    const uint8_t* b = d.data() + p + 8;
    if (!std::memcmp(&d[p], "fmt ", 4) && len >= 16) {
      fmt = u16(b), w.channels = u16(b + 2), w.rate = u32(b + 4), bits = u16(b + 14);
      if (fmt == 0xFFFE && len >= 26) fmt = u16(b + 24);
    } else if (!std::memcmp(&d[p], "data", 4)) {
      const bool ok = w.channels > 0 && ((fmt == 1 && (bits == 16 || bits == 24 || bits == 32)) ||
                                         (fmt == 3 && bits == 32));
      if (!ok) return err = "formato no soportado (usar PCM de 16, 24 o 32 bits, o float de 32)", false;
      const size_t bytes = bits / 8, n = len / bytes / w.channels * w.channels;
      w.x.resize(n);
      for (size_t i = 0; i < n; ++i) {
        const uint8_t* s = b + i * bytes;
        if (bits == 16) w.x[i] = int16_t(u16(s)) / 32768.0f;
        else if (bits == 24) w.x[i] = int32_t(uint32_t(s[0]) << 8 | s[1] << 16 | uint32_t(s[2]) << 24) / 2147483648.0f;
        else if (fmt == 1) w.x[i] = int32_t(u32(s)) / 2147483648.0f;
        else { const uint32_t v = u32(s); std::memcpy(&w.x[i], &v, 4); }
      }
      return true;
    }
    p += 8 + len + (len & 1);
  }
  return err = path + " no tiene audio", false;
}

bool write_wav(const std::string& path, const Wav& w) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  std::vector<uint8_t> o;
  auto p4 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i))); };
  auto p2 = [&](uint32_t v) { for (int i = 0; i < 2; ++i) o.push_back(uint8_t(v >> (8 * i))); };
  auto tag = [&](const char* t) { o.insert(o.end(), t, t + 4); };
  const uint32_t bytes = uint32_t(w.x.size() * 3), ch = uint32_t(w.channels);
  tag("RIFF"), p4(36 + bytes), tag("WAVE"), tag("fmt "), p4(16), p2(1), p2(ch), p4(w.rate), p4(w.rate * ch * 3), p2(ch * 3), p2(24);
  tag("data"), p4(bytes);
  for (float v : w.x) {
    const int32_t s = int32_t(std::lrint(std::clamp(v, -1.0f, 1.0f) * 8388607.0f));
    o.push_back(uint8_t(s)), o.push_back(uint8_t(s >> 8)), o.push_back(uint8_t(s >> 16));
  }
  const bool ok = std::fwrite(o.data(), 1, o.size(), f) == o.size();
  return std::fclose(f) == 0 && ok;
}

void measure(const Model& m) {
  // Latencia: ruido con el proceso en 0 y correlación contra la entrada.
  std::mt19937 rng(1);
  std::normal_distribution<float> nd(0, 0.1f);
  std::vector<float> x(48000), y;
  for (float& v : x) v = nd(rng);
  y = x;
  Processor p(m);
  p.set_strength(0, 0);  // sin limpiar: el filtro queda plano
  for (size_t t = 0; t + kHop <= y.size(); t += kHop) p.process(&y[t]);
  int best = 0;
  double top = -1;
  for (int d = 0; d < 2000; ++d) {
    double c = 0;
    for (size_t i = 4000; i < 40000; ++i) c += double(x[i - d]) * y[i];
    if (c > top) top = c, best = d;
  }
  std::printf("latencia: %d muestras agregadas + %d del bloque = %.2f ms a 48 kHz\n", best, kHop,
              (best + kHop) / 48.0);
  // Costo por bloque de 64 (1333 us disponibles).
  Processor q(m);
  std::vector<double> us;
  for (int r = 0; r < 10; ++r)
    for (size_t t = 0; t + kHop <= x.size(); t += kHop) {
      float b[kHop];
      std::copy(&x[t], &x[t] + kHop, b);
      const auto a = std::chrono::steady_clock::now();
      q.process(b);
      us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - a).count());
    }
  double sum = 0;
  for (double u : us) sum += u;
  std::sort(us.begin(), us.end());
  std::printf("CPU por bloque de 64 (hay 1333 us): promedio %.0f us, 99,9%% bajo %.0f us, peor %.0f us\n",
              sum / us.size(), us[size_t(us.size() * 0.999)], us.back());
  std::printf("un canal usa %.1f%% de un núcleo\n", sum / us.size() / 1333.3 * 100);
}
}  // namespace

int main(int argc, char** argv) {
  Model m;
  std::string err;
  const bool bench = argc == 3 && std::string(argv[2]) == "--medir";
  if (!bench && argc < 4) {
    std::fprintf(stderr, "uso: %s modelo.bin entrada.wav salida.wav [graves 0..2] [agudos 0..2]\n"
                         "     %s modelo.bin --medir\n", argv[0], argv[0]);
    return 2;
  }
  if (!m.load(argv[1], err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
  if (bench) return measure(m), 0;
  Wav w;
  if (!read_wav(argv[2], w, err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
  if (w.rate != 48000) return std::fprintf(stderr, "el WAV tiene que estar a 48 kHz (este: %u)\n", w.rate), 1;
  const float low = argc > 4 ? std::strtof(argv[4], nullptr) : 1.0f;
  const float high = argc > 5 ? std::strtof(argv[5], nullptr) : low;
  const size_t frames = w.x.size() / w.channels;
  for (int c = 0; c < w.channels; ++c) {
    Processor p(m);
    p.set_strength(low, high);
    // Se compensa el retardo para que entrada y salida queden alineadas.
    const size_t late = size_t(p.latency());
    std::vector<float> b((frames + late + kHop - 1) / kHop * kHop, 0.0f);
    for (size_t i = 0; i < frames; ++i) b[i] = w.x[i * w.channels + c];
    for (size_t t = 0; t + kHop <= b.size(); t += kHop) p.process(&b[t]);
    for (size_t i = 0; i < frames; ++i) w.x[i * w.channels + c] = b[i + late];
  }
  if (!write_wav(argv[3], w)) return std::fprintf(stderr, "no se pudo escribir %s\n", argv[3]), 1;
  return 0;
}
