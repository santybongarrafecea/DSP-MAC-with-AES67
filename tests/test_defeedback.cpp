// De-feedback propio y su slot al principio de la cadena: latencia exacta con cualquier tamaño de
// bloque, paso sin clicks entre activo e inactivo, errores claros y protocolo.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "check.hpp"
#include "control/mixer_api.hpp"
#include "host/defeedback_processor.hpp"
#include "mixer/mixer.hpp"

using namespace dspaes;

namespace {
constexpr int kBins = 513;
constexpr const char* kModel = "test_defeedback.bin";

// Modelo mínimo (DFF3, una banda) que da siempre la misma ganancia: sigmoide(bias).
void write_model(float bias) {
  std::FILE* f = std::fopen(kModel, "wb");
  const int32_t hd[4] = {0x33464644, 1, 1, 1};
  std::fwrite(hd, 4, 4, f);
  auto put = [&](size_t n, float v) {
    for (size_t i = 0; i < n; ++i) std::fwrite(&v, 4, 1, f);
  };
  put(kBins, 1.0f / kBins);  // to_band
  put(kBins, 1.0f);          // to_bin
  put(1 + 1, 0);             // in
  for (int g = 0; g < 2; ++g) put(3 + 3 + 3 + 3, 0);  // GRU 1 y 2
  put(2, 0);                 // out: pesos
  put(1, bias);              // out: bias
  const int32_t s[3] = {1, 1, 0};
  std::fwrite(s, 4, 3, f);
  put(4 * 3 + 3 + 3 + 3, 0);  // GRU compartida (4 entradas)
  put(2, 0);                  // sub_out
  std::fclose(f);
}

// Ruido repetible: sin tonos fijos, que los filtros de acople bajarían.
float signal(int i) {
  uint32_t x = uint32_t(i) * 2654435761u;
  x ^= x >> 15, x *= 2246822519u, x ^= x >> 13;
  return 0.4f * (float(x >> 8) / 8388608.0f - 1.0f);
}

// Pasa 9600 muestras por el procesador en los bloques dados y mide el error contra la entrada
// demorada lo que declara.
float delayed_error(uint32_t announced, const std::vector<uint32_t>& blocks, uint32_t* latency) {
  host::configure_defeedback({kModel, announced});
  std::string err;
  auto p = host::create_defeedback(err);
  if (!p || !p->prepare(48000, 256, 1, err)) return 1e9f;
  *latency = p->latency_samples();
  float worst = 0;
  std::vector<float> buf;
  int pos = 0;
  for (size_t b = 0; pos < 9600; ++b) {
    const uint32_t n = blocks[b % blocks.size()];
    buf.resize(n);
    for (uint32_t i = 0; i < n; ++i) buf[i] = signal(pos + int(i));
    float* io[1] = {buf.data()};
    p->process(io, 1, n);
    for (uint32_t i = 0; i < n; ++i) {
      const int t = pos + int(i);
      if (t > 2048) worst = std::max(worst, std::fabs(buf[i] - signal(t - int(*latency))));
    }
    pos += int(n);
  }
  return worst;
}

void test_processor() {
  std::string err;
  host::configure_defeedback({"no-existe.bin", 64});
  CHECK(!host::create_defeedback(err) && err.find("no-existe.bin") != std::string::npos);

  write_model(30.0f);  // ganancia 1: sale lo mismo que entra, demorado
  uint32_t lat = 0;
  CHECK(delayed_error(64, {64}, &lat) < 1e-3f && lat == 64);
  CHECK(delayed_error(128, {128}, &lat) < 1e-3f && lat == 64);
  CHECK(delayed_error(48, {48}, &lat) < 1e-3f && lat == 112);
  CHECK(delayed_error(32, {32}, &lat) < 1e-3f && lat == 96);
  CHECK(delayed_error(0, {48, 7, 256, 64, 1}, &lat) < 1e-3f && lat == 128);

  auto p = host::create_defeedback(err);
  CHECK(p && p->params().empty());
  CHECK(p && !p->prepare(44100, 64, 1, err) && err.find("48 kHz") != std::string::npos);

  // Un NaN de otro plugin no queda dando vueltas en la red.
  host::configure_defeedback({kModel, 64});
  p = host::create_defeedback(err);
  CHECK(p && p->prepare(48000, 64, 1, err));
  float buf[64];
  float* io[1] = {buf};
  for (int b = 0; b < 40; ++b) {
    for (float& v : buf) v = b == 3 ? std::numeric_limits<float>::quiet_NaN() : 0.1f;
    p->process(io, 1, 64);
  }
  CHECK(std::fabs(buf[63] - 0.1f) < 1e-3f);
}

// Un tono por el canal 1 en bloques de 48; devuelve el nivel del final y el mayor salto.
struct Run {
  float peak = 0, jump = 0;
};
Run run(mixer::Mixer& m, int blocks, int& pos, float& last) {
  Run r;
  std::vector<float> in(48), out(48), out2(48);
  for (int b = 0; b < blocks; ++b) {
    for (auto& v : in) v = 0.5f * std::sin(2.0f * 3.14159265f * 200.0f * float(pos++) / 48000.0f);
    const float* ip[1] = {in.data()};
    float* op[2] = {out.data(), out2.data()};
    m.process(ip, 1, op, 2, 48);
    for (float v : out) {
      r.jump = std::max(r.jump, std::fabs(v - last));
      last = v;
      if (b >= blocks - 10) r.peak = std::max(r.peak, std::fabs(v));
    }
  }
  return r;
}

void test_slot() {
  write_model(-30.0f);  // ganancia 0: activo se nota porque calla todo
  host::configure_defeedback({kModel, 48});
  mixer::Mixer m(2, 1, 48000, 64);
  m.set_catalog(mixer::builtin_catalog());
  control::MixerApi api(m);
  bool changed = false;
  int pos = 0;
  float last = 0;
  const int fb = mixer::kFeedbackSlot;
  CHECK(std::fabs(run(m, 50, pos, last).peak - 0.5f) < 0.01f);

  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":9,"plugin":"builtin:defeedback"})", changed).empty());
  CHECK(m.info()[0].slots[size_t(fb)].used && !m.info()[0].slots[size_t(fb)].bypass);
  CHECK(m.info()[0].latency == 112);
  CHECK(run(m, 60, pos, last).peak < 1e-3f);

  // Desactivar y activar: vuelve la señal, sin saltos y sin cambiar la latencia.
  const float smooth = 0.5f * 2.0f * 3.14159265f * 200.0f / 48000.0f + 0.5f / 480.0f + 1e-3f;
  CHECK(api.handle(R"({"cmd":"slot.bypass","strip":0,"slot":9,"value":true})", changed).empty());
  Run r = run(m, 60, pos, last);
  CHECK(std::fabs(r.peak - 0.5f) < 0.01f && r.jump < smooth);
  CHECK(m.info()[0].latency == 112);
  CHECK(api.handle(R"({"cmd":"slot.bypass","strip":0,"slot":9,"value":false})", changed).empty());
  r = run(m, 60, pos, last);
  CHECK(r.peak < 1e-3f && r.jump < smooth);

  // El BYPASS del canal también lo saca.
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"bypass":true})", changed).empty());
  CHECK(std::fabs(run(m, 60, pos, last).peak - 0.5f) < 0.01f);
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"bypass":false})", changed).empty());

  // También con el canal en estéreo.
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"stereo":true})", changed).empty());
  CHECK(run(m, 60, pos, last).peak < 1e-3f);

  // Se guarda y se recupera, y no se mezcla con los slots comunes.
  const auto snap = api.snapshot();
  std::string err;
  CHECK(!m.move(0, fb, 0, err));
  CHECK(m.remove(0, fb, err) && m.info()[0].latency == 0);
  CHECK(api.apply(snap, err) && m.info()[0].slots[size_t(fb)].id == mixer::kDeFeedbackId);

  // Otro plugin en el mismo lugar.
  CHECK(m.insert(0, fb, "builtin:gain", err));
  CHECK(std::fabs(run(m, 60, pos, last).peak - 0.5f) < 0.01f);

  host::configure_defeedback({"no-existe.bin", 48});
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":1,"slot":9,"plugin":"builtin:defeedback"})", changed)
            .find("no-existe.bin") != std::string::npos);
  CHECK(!m.info()[1].slots[size_t(fb)].used);
}

// Nivel (dB) de un tono de 3 kHz a -20 dBFS después de `seconds`, medido en los últimos 50 ms.
// cents: vibrato a 5,5 Hz.
float tone_level(host::Processor& p, double seconds, double cents) {
  const int blocks = int(seconds * 48000 / 64);
  static double phase = 0;
  double sum = 0;
  float buf[64];
  float* io[1] = {buf};
  for (int b = 0; b < blocks; ++b) {
    for (int i = 0; i < 64; ++i) {
      const double t = (b * 64 + i) / 48000.0;
      const double hz = 3000 * std::pow(2.0, cents / 1200 * std::sin(2 * 3.14159265358979 * 5.5 * t));
      phase += 2 * 3.14159265358979 * hz / 48000;
      buf[i] = 0.1f * float(std::sin(phase));
    }
    p.process(io, 1, 64);
    if (b >= blocks - 37)
      for (float v : buf) sum += double(v) * v;
  }
  return float(10 * std::log10(2 * sum / (37 * 64) + 1e-12));
}

// Los filtros después de la red (acá, una red que deja pasar todo).
void test_notches() {
  write_model(30.0f);
  host::configure_defeedback({kModel, 64});
  std::string err;
  auto make = [&] {
    auto p = host::create_defeedback(err);
    CHECK(p && p->prepare(48000, 64, 1, err));
    return p;
  };
  auto p = make();
  CHECK(p->latency_samples() == 64);
  CHECK(tone_level(*p, 1.5, 0) < -40.0f);  // tono fijo: 20 dB menos o más
  // Desactivado no filtra, y al volver arranca sin los cortes de antes.
  p->set_active(false);
  CHECK(std::fabs(tone_level(*p, 1.5, 0) + 20.0f) < 0.2f);
  p->set_active(true);
  CHECK(std::fabs(tone_level(*p, 0.1, 0) + 20.0f) < 0.2f);
  CHECK(tone_level(*p, 1.5, 0) < -40.0f);
  // Una nota con vibrato no se toca.
  p = make();
  CHECK(std::fabs(tone_level(*p, 3, 20) + 20.0f) < 0.2f);
}

// La vista: espectro, lo que baja la red, los filtros y si la voz está abierta.
void test_view() {
  std::string err;
  host::FeedbackView v;
  const auto at = [&](const std::vector<float>& x, float hz) {
    size_t best = 0;
    for (size_t i = 0; i < v.hz.size(); ++i)
      if (std::fabs(v.hz[i] - hz) < std::fabs(v.hz[best] - hz)) best = i;
    return x[best];
  };
  const auto noise = [](host::Processor& p, int blocks) {
    float buf[64];
    float* io[1] = {buf};
    for (int b = 0, n = 0; b < blocks; ++b) {
      for (float& x : buf) x = signal(n++);
      p.process(io, 1, 64);
    }
  };
  // Red abierta y un tono fijo: entra a -20, sale más bajo, y el filtro está en su lugar.
  write_model(30.0f);
  host::configure_defeedback({kModel, 64});
  auto p = host::create_defeedback(err);
  CHECK(p && !p->feedback_view(v));  // sin preparar no hay nada
  CHECK(p->prepare(48000, 64, 1, err) && p->feedback_view(v));
  CHECK(!v.voice && v.notches.empty() && at(v.in, 3000) < -100);
  tone_level(*p, 1.5, 0);
  CHECK(p->feedback_view(v) && v.hz.size() == v.in.size() && v.hz.size() == v.out.size() && v.hz.size() == v.cut.size());
  CHECK(std::fabs(at(v.in, 3000) + 20) < 1 && at(v.out, 3000) < -38 && at(v.in, 300) < -80);
  CHECK(v.notches.size() == 1 && std::fabs(v.notches[0].hz - 3000) < 3 && v.notches[0].db < -15);
  CHECK(std::fabs(at(v.cut, 3000)) < 0.5f && !v.voice);  // un tono solo no es voz
  noise(*p, 200);
  CHECK(p->feedback_view(v) && v.voice && v.level > -20);
  // Red cerrada: la misma señal entra, no sale y la voz figura cerrada.
  write_model(-30.0f);
  p = host::create_defeedback(err);
  CHECK(p && p->prepare(48000, 64, 1, err));
  noise(*p, 400);
  CHECK(p->feedback_view(v) && !v.voice && at(v.cut, 1000) < -50 && at(v.in, 1000) > -60 && at(v.out, 1000) < -100);

  // Por el protocolo: el canal que lo tiene y los que no.
  host::configure_defeedback({kModel, 48});
  mixer::Mixer m(2, 1, 48000, 64);
  m.set_catalog(mixer::builtin_catalog());
  control::MixerApi api(m);
  CHECK(m.insert(0, mixer::kFeedbackSlot, mixer::kDeFeedbackId, err) && m.insert(1, mixer::kFeedbackSlot, "builtin:gain", err));
  util::Json j;
  CHECK(util::Json::parse(api.feedback_message(0), j, err) && j.get("ok").as_bool() && j.get("cut").size() == v.hz.size());
  for (int s : {1, 7, -1}) CHECK(util::Json::parse(api.feedback_message(s), j, err) && !j.get("ok").as_bool());
}

// Suma una constante, o calla todo: el resultado depende del orden en que se procesan.
class Mark : public host::Processor {
 public:
  explicit Mark(float add) : add_(add) {}
  std::string name() const override { return "mark"; }
  bool prepare(double, uint32_t, int channels, std::string&) override {
    prepared = channels;
    return true;
  }
  void process(float* const* io, int ch, uint32_t n) override {
    for (int c = 0; c < ch; ++c)
      for (uint32_t i = 0; i < n; ++i) io[c][i] = add_ > 0 ? io[c][i] + add_ : 0.0f;
  }
  int prepared = 0;

 private:
  float add_;
};

// El de-feedback va primero: lo que agregan la afinación y los plugins pasa entero.
void test_order() {
  mixer::Mixer m(2, 1, 48000, 64);
  m.set_catalog({{"x:tune", "Tune", "", {}, {}}, {"x:add", "Add", "", {}, {}}, {"x:zero", "Zero", "", {}, {}}});
  m.set_factory([](const mixer::CatalogEntry& e, int, std::string&) -> std::unique_ptr<host::Processor> {
    return std::make_unique<Mark>(e.id == "x:zero" ? 0.0f : e.id == "x:tune" ? 0.25f : 0.5f);
  });
  std::string err;
  CHECK(m.insert(0, mixer::kFeedbackSlot, "x:zero", err));
  CHECK(m.insert(0, mixer::kPitchSlot, "x:tune", err));
  CHECK(m.insert(0, 0, "x:add", err));
  int pos = 0;
  float last = 0;
  CHECK(std::fabs(run(m, 60, pos, last).peak - 0.75f) < 1e-3f);
  // Con el canal en estéreo sigue siendo mono: está antes de abrir a L/R.
  CHECK(m.set_stereo_from(0, 0, err));
  const auto p = std::dynamic_pointer_cast<Mark>(m.processor(0, mixer::kFeedbackSlot));
  CHECK(p && p->prepared == 1);
  CHECK(std::fabs(run(m, 60, pos, last).peak - 0.75f) < 1e-3f);
}
}  // namespace

int main() {
  test_processor();
  test_notches();
  test_view();
  test_order();
  test_slot();
  std::remove(kModel);
  CHECK(mixer::is_feedback_plugin({"au:Waves: X-FDBK", "X-FDBK", "Waves", {}, "AU"}));
  CHECK(!mixer::is_feedback_plugin({"au:Waves: CLA-76", "CLA-76", "Waves", {}, "AU"}));
  TEST_MAIN_END();
}
