// JSON, handshake WebSocket, mixer (grafo, bypass, mute, grupos de delay) y protocolo.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <cstdio>
#include <string>
#include <thread>

#include "check.hpp"
#include "control/mixer_api.hpp"
#include "control/key_sync.hpp"
#include "control/tempo_sync.hpp"
#include "control/ws_server.hpp"
#include "mixer/mixer.hpp"
#include "util/json.hpp"

using namespace dspaes;
using util::Json;

namespace {

// Procesador de prueba: multiplica por un factor y declara una latencia.
class FakeProc : public host::Processor {
 public:
  FakeProc(float k, uint32_t lat) : k_(k), lat_(lat) {}
  std::string name() const override { return "fake"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const* io, int ch, uint32_t n) override {
    for (int c = 0; c < ch; ++c)
      for (uint32_t i = 0; i < n; ++i) io[c][i] *= k_;
  }
  uint32_t latency_samples() const override { return lat_; }
  std::vector<host::ParamInfo> params() const override {
    host::ParamInfo p;
    p.id = 7;
    p.name = "Factor";
    p.min = 0;
    p.max = 4;
    return {p};
  }
  bool set_param(uint32_t id, float v) override {
    if (id != 7) return false;
    k_ = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id == 7 ? k_ : 0; }

 private:
  float k_;
  uint32_t lat_;
};

// Afinador falso al estilo VST3: valores normalizados 0..1 con texto ("C♯", "Minor").
class FakeTune : public host::Processor {
 public:
  std::string name() const override { return "Fake Tune"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    host::ParamInfo a, b, c;
    a.id = 1, a.name = "Keyboard Mode";
    b.id = 2, b.name = "Key";
    c.id = 3, c.name = "Scale";
    return {a, b, c};
  }
  bool set_param(uint32_t id, float v) override {
    if (id < 1 || id > 3) return false;
    v_[id - 1] = v;
    return true;
  }
  float get_param(uint32_t id) const override { return id >= 1 && id <= 3 ? v_[id - 1] : 0; }
  std::string param_text(uint32_t id, float v) const override {
    static const char* k[12] = {"C", "C\xE2\x99\xAF", "D", "E\xE2\x99\xAD", "E", "F", "F#", "G", "A\xE2\x99\xAD", "A", "Bb", "B"};
    if (id == 2) return k[int(std::lround(v * 11))];
    if (id == 3) return std::lround(v * 2) == 0 ? "Major" : std::lround(v * 2) == 1 ? "Minor" : "Chromatic";
    return "x";
  }
  float v_[3] = {0, 0, 0};
};

// Plugin con estado interno que no está en sus parámetros (como un preset de Waves).
class StateProc : public host::Processor {
 public:
  std::string name() const override { return "State"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  bool get_state(std::string& b) const override { b = hidden; return true; }
  bool set_state(const std::string& b) override { hidden = b; return true; }
  std::string hidden;
};

// Parámetros discretos: uno declarado (3 posiciones), uno que solo se nota por el texto
// ("Off"/"On") y uno continuo.
class StepProc : public host::Processor {
 public:
  std::string name() const override { return "Steps"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    host::ParamInfo a{0, "Mode", 0, 2, 0, ""};
    a.steps = 2;
    return {a, {1, "Switch", 0, 1, 0, ""}, {2, "Level", -10, 10, 0, "dB"}};
  }
  bool set_param(uint32_t, float) override { return true; }
  float get_param(uint32_t) const override { return 0; }
  std::string param_text(uint32_t id, float v) const override {
    if (id == 0) return v < 0.5f ? "A" : v < 1.5f ? "B" : "C";
    if (id == 1) return v < 0.5f ? "Off" : "On";
    return std::to_string(v);
  }
};

// Reverb al estilo VST3: valores 0..1, tiempos solo en el texto (redondeado a ms) y curva no
// lineal. También guarda el tempo que le pasa el host.
class FakeVerb : public host::Processor {
 public:
  std::string name() const override { return "Verb"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    return {{0, "Pre-Delay", 0, 1, 0, ""}, {1, "Time", 0, 1, 0, ""}, {2, "Delay Mix", 0, 1, 0, ""}};
  }
  bool set_param(uint32_t id, float v) override { return id < 3 ? (v_[id] = v, true) : false; }
  float get_param(uint32_t id) const override { return id < 3 ? v_[id] : 0; }
  std::string param_text(uint32_t id, float v) const override {
    if (id == 0) return v == 0 ? "Off" : std::to_string(std::lround(v * v * 200)) + " ms";
    if (id == 1) return std::to_string(v * 8) + " s";
    return std::to_string(std::lround(v * 100));
  }
  void set_tempo(double bpm) override { tempo = bpm; }
  double tempo = 0;

 private:
  float v_[3] = {0.5f, 0.5f, 0.5f};
};

// Delay al estilo AU: el valor es el tiempo, en segundos.
class FakeDelay : public host::Processor {
 public:
  std::string name() const override { return "Echo"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override { return {{5, "Time", 0.01f, 1, 0.3f, "s"}, {6, "Feedback", 0, 100, 0, "%"}}; }
  bool set_param(uint32_t id, float v) override { return id == 5 ? (v_ = v, true) : id == 6; }
  float get_param(uint32_t id) const override { return id == 5 ? v_ : 0; }

 private:
  float v_ = 0.3f;
};

void setup(mixer::Mixer& m) {
  m.set_catalog({{"x:tune", "Fake Tune", "Test", {}},
                 {"x:state", "State", "Test", {}},
                 {"x:steps", "Steps", "Test", {}},
                 {"x:verb", "Verb", "Test", {}},
                 {"x:delay", "Echo", "Test", {}},
                 {"x:double", "Double", "Test", {}},
                 {"x:lat10", "Lat 10", "Test", {}},
                 {"x:lat30", "Lat 30", "Test", {}},
                 {"x:broken", "Roto", "Test", {}}});
  m.set_factory([](const mixer::CatalogEntry& e, int, std::string& err)
                    -> std::unique_ptr<host::Processor> {
    if (e.id == "x:double") return std::make_unique<FakeProc>(2.0f, 0);
    if (e.id == "x:tune") return std::make_unique<FakeTune>();
    if (e.id == "x:state") return std::make_unique<StateProc>();
    if (e.id == "x:verb") return std::make_unique<FakeVerb>();
    if (e.id == "x:delay") return std::make_unique<FakeDelay>();
    if (e.id == "x:steps") return std::make_unique<StepProc>();
    if (e.id == "x:lat10") return std::make_unique<FakeProc>(1.0f, 10);
    if (e.id == "x:lat30") return std::make_unique<FakeProc>(1.0f, 30);
    err = "no se pudo cargar";
    return nullptr;
  });
}

// Corre un bloque con un impulso en el canal de entrada `ch` y devuelve la salida del strip.
std::vector<float> run_block(mixer::Mixer& m, int in_ch, int strips, int impulse_ch, float amp,
                             int out_strip, uint32_t frames = 48) {
  std::vector<std::vector<float>> in(size_t(in_ch), std::vector<float>(frames, 0.0f));
  std::vector<std::vector<float>> out(size_t(strips), std::vector<float>(frames, 0.0f));
  if (impulse_ch >= 0) in[size_t(impulse_ch)][0] = amp;
  std::vector<const float*> ip;
  std::vector<float*> op;
  for (auto& v : in) ip.push_back(v.data());
  for (auto& v : out) op.push_back(v.data());
  m.process(ip.data(), in_ch, op.data(), strips, frames);
  return out[size_t(out_strip)];
}

int first_nonzero(const std::vector<float>& v) {
  for (size_t i = 0; i < v.size(); ++i)
    if (std::fabs(v[i]) > 1e-6f) return int(i);
  return -1;
}

void test_json() {
  Json j;
  std::string err;
  CHECK(Json::parse(R"({"a":[1,2.5,"x\né"],"b":{"c":true,"d":null}})", j, err));
  CHECK(j.get("a").size() == 3);
  CHECK(j.get("a")[1].as_number() == 2.5);
  CHECK(j.get("a")[2].as_string() == "x\n\xc3\xa9");
  CHECK(j.get("b").get("c").as_bool());
  CHECK(j.get("b").get("d").is_null());
  Json back;
  CHECK(Json::parse(j.dump(), back, err));
  CHECK(back.dump() == j.dump());
  Json copy = j;
  copy["b"]["c"] = false;
  CHECK(j.get("b").get("c").as_bool());  // copia profunda
  CHECK(!Json::parse("{\"a\":}", j, err));
  CHECK(!Json::parse("[1,2", j, err));
}

void test_ws_key() {
  // Ejemplo del RFC 6455, sección 1.3.
  CHECK(control::websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

void test_display_names() {
  CHECK(mixer::display_name("Waves: CLA-76 Mono") == "CLA-76");
  CHECK(mixer::display_name("Waves: F6 Floating-Band Dynamic EQ Stereo") ==
        "F6 Floating-Band Dynamic EQ");
  CHECK(mixer::display_name("Waves: SSLChannel (m)") == "SSLChannel");
  CHECK(mixer::display_name("Apple: AUHipass") == "AUHipass");
  const auto cat = mixer::build_catalog(
      {"Waves: CLA-76 Mono", "Waves: CLA-76 Stereo", "Waves: L2 Stereo", "Apple: AUDelay"});
  CHECK(cat.size() == 3);
  for (const auto& e : cat) {
    if (e.name == "CLA-76") {
      CHECK(e.variants.size() == 2);
      CHECK(mixer::pick_variant(e, 1) == "Waves: CLA-76 Mono");
      CHECK(mixer::pick_variant(e, 2) == "Waves: CLA-76 Stereo");
    }
  }
  // Reverb con tres versiones: "Mono/Stereo" no se confunde con la mono ni con la estéreo.
  const auto rv = mixer::build_catalog({"Waves: H-Reverb Mono/Stereo", "Waves: H-Reverb Stereo", "Waves: H-Reverb Mono"});
  CHECK(rv.size() == 1);
  CHECK(mixer::pick_variant(rv[0], 1) == "Waves: H-Reverb Mono");
  CHECK(mixer::pick_variant(rv[0], 2) == "Waves: H-Reverb Stereo");
  CHECK(mixer::pick_variant(rv[0], mixer::kMonoToStereo) == "Waves: H-Reverb Mono/Stereo");
  const auto rv2 = mixer::build_catalog({"Waves: RVerb Mono/Stereo", "Waves: RVerb Stereo"});
  CHECK(mixer::pick_variant(rv2[0], 2) == "Waves: RVerb Stereo");
  CHECK(mixer::pick_variant(rv2[0], mixer::kMonoToStereo) == "Waves: RVerb Mono/Stereo");
  const auto l2 = mixer::build_catalog({"Waves: L2 Stereo"});
  CHECK(mixer::pick_variant(l2[0], mixer::kMonoToStereo) == "Waves: L2 Stereo");
}

// Plugin "Mono/Stereo": 1 entrada y 2 salidas (L = entrada, R = entrada invertida).
class MonoStereo : public host::Processor {
 public:
  std::string name() const override { return "MS"; }
  bool prepare(double, uint32_t, int ch, std::string& e) override {
    if (ch != 2) { e = "solo estéreo"; return false; }
    return true;
  }
  bool prepare_io(double, uint32_t, int in, int out, std::string&) override {
    io_ = in == 1 && out == 2;
    return true;
  }
  void process(float* const* io, int ch, uint32_t n) override {
    if (io_ && ch == 2)
      for (uint32_t i = 0; i < n; ++i) io[1][i] = -io[0][i];
  }
  bool io_ = false;
};

// Plugin que solo acepta estéreo (como ValhallaVintageVerb): L = entrada, R = 0.
class StereoOnly : public host::Processor {
 public:
  std::string name() const override { return "SO"; }
  bool prepare(double, uint32_t, int ch, std::string& e) override {
    if (ch != 2) { e = "no acepta 1 canal"; return false; }
    return true;
  }
  void process(float* const* io, int ch, uint32_t n) override {
    if (ch == 2) for (uint32_t i = 0; i < n; ++i) io[1][i] = 0;
  }
  uint32_t latency_samples() const override { return 7; }
};

void test_stereo_only_in_mono() {
  mixer::Mixer m(1, 1, 48000, 48);
  m.set_factory([](const mixer::CatalogEntry&, int, std::string&) -> std::unique_ptr<host::Processor> {
    return std::make_unique<StereoOnly>();
  });
  m.set_catalog({{"x:so", "SO", "T", {}, ""}});
  std::string err;
  CHECK(m.insert(0, 0, "x:so", err));
  CHECK(m.info()[0].slots[0].latency == 7);
  CHECK(m.set_output(0, 0, err));
  const auto out = run_block(m, 1, 1, 0, 0.5f, 0);
  CHECK(std::fabs(out[0] - 0.25f) < 1e-6f);  // (L + R) / 2
}

void test_mono_stereo() {
  mixer::Mixer m(2, 2, 48000, 48);
  setup(m);
  std::vector<int> asked;
  m.set_factory([&](const mixer::CatalogEntry& e, int ch, std::string& err) -> std::unique_ptr<host::Processor> {
    asked.push_back(ch);
    if (e.id == "x:ms") return std::make_unique<MonoStereo>();
    if (e.id == "x:double") return std::make_unique<FakeProc>(2.0f, 0);
    err = "no";
    return nullptr;
  });
  m.set_catalog({{"x:ms", "MS", "T", {}, ""}, {"x:double", "Double", "T", {}, ""}});
  std::string err;
  CHECK(m.set_stereo_from(0, 1, err));
  CHECK(m.insert(0, 1, "x:ms", err));
  CHECK(!asked.empty() && asked.back() == mixer::kMonoToStereo);
  auto ms = std::dynamic_pointer_cast<MonoStereo>(m.processor(0, 1));
  CHECK(ms && ms->io_);
  CHECK(m.set_output(0, 0, err) && m.set_output_r(0, 1, err));
  auto out = run_block(m, 2, 2, 0, 0.5f, 1);
  CHECK(std::fabs(out[0] + 0.5f) < 1e-6f);  // R viene del plugin (invertida), no de la copia
  // Si el punto de conversión pasa a otro slot, el plugin se recarga en estéreo común.
  CHECK(m.insert(0, 0, "x:double", err));
  CHECK(m.set_stereo_from(0, 0, err));
  ms = std::dynamic_pointer_cast<MonoStereo>(m.processor(0, 1));
  CHECK(ms && !ms->io_);
}

void test_mixer() {
  mixer::Mixer m(4, 4, 48000, 48);
  setup(m);
  std::string err;

  // Sin plugins: la entrada pasa directo; la entrada elegida manda.
  auto out = run_block(m, 4, 4, 2, 0.5f, 2);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  CHECK(m.set_input(0, 2, err));
  out = run_block(m, 4, 4, 2, 0.5f, 0);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  CHECK(!m.set_input(0, 9, err));

  // Salidas: el canal 0 (entrada 2) a la salida 3; el canal 2 (también entrada 2) se suma ahí.
  CHECK(m.set_output(0, 3, err));
  out = run_block(m, 4, 4, 2, 0.5f, 3);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  out = run_block(m, 4, 4, 2, 0.5f, 0);
  CHECK(std::fabs(out[0]) < 1e-6f);  // la salida 0 quedó libre
  CHECK(m.set_output(2, 3, err));
  out = run_block(m, 4, 4, 2, 0.5f, 3);
  CHECK(std::fabs(out[0] - 1.0f) < 1e-6f);
  CHECK(m.set_output(2, -1, err));
  out = run_block(m, 4, 4, 2, 0.5f, 2);
  CHECK(std::fabs(out[0]) < 1e-6f);  // sin salida
  CHECK(!m.set_output(0, 4, err));
  CHECK(m.info()[0].output == 3);
  CHECK(m.set_output(0, 0, err));
  CHECK(m.set_output(2, 2, err));

  // Estéreo: la entrada mono sale por L y R; el plugin se recarga con 2 canales y conserva
  // su lugar. Volver a mono deja solo L.
  CHECK(m.insert(3, 0, "x:double", err));
  CHECK(m.set_stereo(3, true, err));
  CHECK(m.info()[3].stereo);
  CHECK(m.info()[3].slots[0].used);
  CHECK(m.set_output_r(3, 1, err));
  out = run_block(m, 4, 4, 3, 0.25f, 3);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  out = run_block(m, 4, 4, 3, 0.25f, 1);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  CHECK(m.set_stereo(3, false, err));
  out = run_block(m, 4, 4, 3, 0.25f, 1);
  CHECK(std::fabs(out[0]) < 1e-6f);
  CHECK(m.remove(3, 0, err));

  // Estéreo desde un slot: antes sigue mono (no se recarga), desde ahí en estéreo.
  CHECK(m.insert(3, 0, "x:double", err));
  CHECK(m.insert(3, 2, "x:double", err));
  const auto p0 = m.processor(3, 0), p2 = m.processor(3, 2);
  CHECK(m.set_stereo_from(3, 2, err));
  CHECK(m.info()[3].stereo && m.info()[3].stereo_from == 2);
  CHECK(m.processor(3, 0) == p0 && m.processor(3, 2) != p2);
  out = run_block(m, 4, 4, 3, 0.25f, 3);
  CHECK(std::fabs(out[0] - 1.0f) < 1e-6f);
  out = run_block(m, 4, 4, 3, 0.25f, 1);
  CHECK(std::fabs(out[0] - 1.0f) < 1e-6f);
  // El punto de conversión viaja con el plugin al moverlo.
  CHECK(m.move(3, 2, 5, err));
  CHECK(m.info()[3].stereo_from == 5 && m.info()[3].slots[5].used);
  CHECK(!m.set_stereo_from(3, 9, err));
  CHECK(m.set_stereo_from(3, -1, err));
  CHECK(!m.info()[3].stereo && m.processor(3, 0) == p0);
  CHECK(m.remove(3, 0, err) && m.remove(3, 5, err));

  // Plugin que duplica.
  CHECK(m.insert(1, 3, "x:double", err));
  out = run_block(m, 4, 4, 1, 0.25f, 1);
  CHECK(std::fabs(out[0] - 0.5f) < 1e-6f);
  CHECK(m.set_slot_bypass(1, 3, true, err));
  out = run_block(m, 4, 4, 1, 0.25f, 1);
  CHECK(std::fabs(out[0] - 0.25f) < 1e-6f);
  CHECK(m.set_slot_bypass(1, 3, false, err));
  CHECK(m.set_strip_bypass(1, true, err));
  out = run_block(m, 4, 4, 1, 0.25f, 1);
  CHECK(std::fabs(out[0] - 0.25f) < 1e-6f);
  CHECK(m.set_strip_bypass(1, false, err));

  // Un plugin que no carga deja el slot vacío y devuelve el error.
  CHECK(!m.insert(1, 4, "x:broken", err));
  CHECK(!err.empty());
  CHECK(!m.info()[1].slots[4].used);
  CHECK(!m.insert(1, 4, "x:noexiste", err));

  // Mover y sacar.
  CHECK(m.move(1, 3, 0, err));
  CHECK(m.info()[1].slots[0].used && !m.info()[1].slots[3].used);
  CHECK(m.remove(1, 0, err));
  out = run_block(m, 4, 4, 1, 0.25f, 1);
  CHECK(std::fabs(out[0] - 0.25f) < 1e-6f);

  // Mute con rampa: al bloque siguiente queda en silencio.
  CHECK(m.set_mute(3, true, err));
  run_block(m, 4, 4, 3, 1.0f, 3);
  std::vector<std::vector<float>> in(4, std::vector<float>(48, 0.5f)), o(4, std::vector<float>(48));
  std::vector<const float*> ip;
  std::vector<float*> op;
  for (auto& v : in) ip.push_back(v.data());
  for (auto& v : o) op.push_back(v.data());
  m.process(ip.data(), 4, op.data(), 4, 48);
  m.process(ip.data(), 4, op.data(), 4, 48);
  m.process(ip.data(), 4, op.data(), 4, 48);
  CHECK(std::fabs(o[3][47]) < 1e-6f);
  CHECK(std::fabs(o[2][47] - 0.5f) < 1e-6f);
  CHECK(m.set_mute(3, false, err));

  // Latencia y grupos de delay.
  mixer::Mixer g(3, 3, 48000, 64);
  setup(g);
  CHECK(g.insert(0, 0, "x:lat10", err));
  CHECK(g.insert(1, 0, "x:lat30", err));
  auto info = g.info();
  CHECK(info[0].latency == 10 && info[1].latency == 30 && info[0].comp == 0);
  CHECK(first_nonzero(run_block(g, 3, 3, 0, 1, 0, 64)) == 0);  // FakeProc no retrasa de verdad
  CHECK(g.set_group(0, 1, err) && g.set_group(1, 1, err) && g.set_group(2, 1, err));
  info = g.info();
  CHECK(info[0].comp == 20);
  CHECK(info[1].comp == 0);
  CHECK(info[2].comp == 30);
  CHECK(first_nonzero(run_block(g, 3, 3, 2, 1, 2, 64)) == 30);
  CHECK(first_nonzero(run_block(g, 3, 3, 0, 1, 0, 64)) == 20);
  CHECK(!g.set_group(0, 4, err));
  // Bypass de un plugin con latencia mantiene la latencia (no se desalinea el grupo).
  CHECK(g.set_slot_bypass(1, 0, true, err));
  CHECK(first_nonzero(run_block(g, 3, 3, 1, 1, 1, 64)) == 30);
  CHECK(g.set_slot_bypass(1, 0, false, err));
  CHECK(g.set_group(2, 0, err));
  CHECK(g.info()[2].comp == 0);

  // Carga de DSP: los meters devuelven valores por slot.
  const auto meters = g.read_meters();
  CHECK(meters.in_peak.size() == 3 && meters.load.size() == 3);
}

void test_api() {
  mixer::Mixer m(4, 4, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  const std::string path = "test_state.json";
  std::remove(path.c_str());
  api.set_state_file(path);
  std::string err;
  CHECK(api.load_file(err));  // no existe: está bien

  bool changed = false;
  auto r = api.handle(R"({"cmd":"strip.set","strip":0,"name":"Voz","mute":true,"group":2})", changed);
  CHECK(r.empty() && changed);
  r = api.handle(R"({"cmd":"slot.insert","strip":0,"slot":2,"plugin":"x:double"})", changed);
  CHECK(r.empty() && changed);
  r = api.handle(R"({"cmd":"slot.param","strip":0,"slot":2,"id":7,"value":3})", changed);
  CHECK(r.find("\"type\":\"param\"") != std::string::npos);
  r = api.handle(R"({"cmd":"slot.insert","strip":0,"slot":3,"plugin":"x:broken"})", changed);
  CHECK(r.find("error") != std::string::npos);
  r = api.handle(R"({"cmd":"nada"})", changed);
  CHECK(r.find("desconocido") != std::string::npos);
  r = api.handle("no es json", changed);
  CHECK(r.find("JSON") != std::string::npos);

  Json st;
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("strips")[0].get("name").as_string() == "Voz");
  CHECK(st.get("strips")[0].get("slots")[2].get("name").as_string() == "Double");
  CHECK(st.get("strips")[0].get("slots")[3].is_null());
  CHECK(st.get("inputs").size() == 4);

  r = api.handle(R"({"cmd":"slot.params","strip":0,"slot":2})", changed);
  Json pr;
  CHECK(Json::parse(r, pr, err));
  CHECK(pr.get("params")[0].get("value").as_number() == 3);
  CHECK(pr.get("name").as_string() == "Double");

  // Escenas.
  CHECK(api.handle(R"({"cmd":"scene.save","index":0,"name":"Banda"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"slot.remove","strip":0,"slot":2})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"name":"Otro"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"scene.recall","index":0})", changed).empty());
  auto info = m.info();
  CHECK(info[0].name == "Voz" && info[0].slots[2].used && info[0].group == 2 && info[0].mute);
  CHECK(api.handle(R"({"cmd":"scene.recall","index":5})", changed).find("vacía") != std::string::npos);

  // El archivo de estado se recarga igual en un mixer nuevo.
  mixer::Mixer m2(4, 4, 48000, 48);
  setup(m2);
  control::MixerApi api2(m2);
  api2.set_state_file(path);
  CHECK(api2.load_file(err));
  info = m2.info();
  CHECK(info[0].name == "Voz" && info[0].slots[2].used && info[0].slots[2].id == "x:double");
  std::vector<host::ParamInfo> ps;
  std::vector<float> vals;
  CHECK(m2.params(0, 2, ps, vals, err) && vals[0] == 3.0f);
  Json st2;
  CHECK(Json::parse(api2.state_message(), st2, err));
  CHECK(st2.get("scenes")[0].get("name").as_string() == "Banda");
  std::remove(path.c_str());
}

// Cliente WebSocket mínimo para probar el servidor de punta a punta.
void test_server() {
  control::WsServer srv;
  srv.add_file("/index.html", {"text/html", "<h1>hola</h1>"});
  std::string got;
  std::mutex mu;
  control::WsServer::Callbacks cb;
  cb.on_open = [&](control::WsServer::ClientId id) { srv.send(id, "{\"type\":\"hola\"}"); };
  cb.on_message = [&](control::WsServer::ClientId id, const std::string& t) {
    std::lock_guard<std::mutex> lk(mu);
    got = t;
    srv.send(id, "eco:" + t);
  };
  std::string err;
  CHECK(srv.start("127.0.0.1", 0, cb, 50, err));
  const uint16_t port = srv.port();

  auto connect_to = [&]() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
    timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
  };
  auto read_all = [](int fd, size_t want) {
    std::string s;
    char buf[4096];
    while (s.size() < want) {
      const ssize_t n = recv(fd, buf, sizeof buf, 0);
      if (n <= 0) break;
      s.append(buf, size_t(n));
    }
    return s;
  };

  // HTTP.
  int fd = connect_to();
  const std::string get = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
  send(fd, get.data(), get.size(), 0);
  std::string resp = read_all(fd, 1 << 20);
  CHECK(resp.find("200 OK") != std::string::npos && resp.find("<h1>hola</h1>") != std::string::npos);
  close(fd);

  // WebSocket.
  fd = connect_to();
  const std::string hs =
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  send(fd, hs.data(), hs.size(), 0);
  resp = read_all(fd, 1);
  while (resp.find("\r\n\r\n") == std::string::npos) {
    const auto more = read_all(fd, 1);
    if (more.empty()) break;
    resp += more;
  }
  CHECK(resp.find("101 Switching") != std::string::npos);
  CHECK(resp.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
  std::string rest = resp.substr(resp.find("\r\n\r\n") + 4);
  const std::string hola = "{\"type\":\"hola\"}";
  while (rest.size() < 2 + hola.size()) rest += read_all(fd, 1);
  CHECK(uint8_t(rest[0]) == 0x81 && size_t(uint8_t(rest[1])) == hola.size());
  CHECK(rest.substr(2, hola.size()) == hola);
  rest.erase(0, 2 + hola.size());

  // Mensaje enmascarado del cliente.
  const std::string msg = "{\"cmd\":\"x\"}";
  std::string f;
  f += char(0x81);
  f += char(0x80 | msg.size());
  const uint8_t mask[4] = {1, 2, 3, 4};
  for (uint8_t b : mask) f += char(b);
  for (size_t i = 0; i < msg.size(); ++i) f += char(msg[i] ^ mask[i % 4]);
  send(fd, f.data(), f.size(), 0);
  const std::string echo = "eco:" + msg;
  while (rest.size() < 2 + echo.size()) {
    const auto more = read_all(fd, 1);
    if (more.empty()) break;
    rest += more;
  }
  CHECK(rest.size() >= 2 + echo.size() && rest.substr(2, echo.size()) == echo);
  {
    std::lock_guard<std::mutex> lk(mu);
    CHECK(got == msg);
  }
  CHECK(srv.client_count() == 1);
  close(fd);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  CHECK(srv.client_count() == 0);
  srv.stop();
}

}  // namespace

// Afinador con sostenidos y bemoles por separado: se respeta la escritura elegida.
class SpelledTune : public host::Processor {
 public:
  std::string name() const override { return "Spelled"; }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }
  void process(float* const*, int, uint32_t) override {}
  std::vector<host::ParamInfo> params() const override {
    host::ParamInfo a;
    a.id = 0, a.name = "Key", a.min = 0, a.max = 4;
    return {a};
  }
  std::string param_text(uint32_t, float v) const override {
    static const char* k[5] = {"C", "C#", "Db", "D", "Eb"};
    return k[std::lround(v)];
  }
};

void test_key() {
  {
    SpelledTune t;
    control::Key k;
    k.root = 1;
    k.prefer_flat = true;
    CHECK(control::match_key(t, k).key_value == 2.0f);   // Db
    k.prefer_flat = false;
    CHECK(control::match_key(t, k).key_value == 1.0f);   // C#
    k.root = 3;
    k.prefer_flat = false;
    CHECK(control::match_key(t, k).key_value == 4.0f);   // D# no existe: Eb
  }
  // Nombres de notas.
  CHECK(control::root_from("C", "#") == 1);
  CHECK(control::root_from("D", "b") == 1);
  CHECK(control::root_from("C", "b") == 11);
  CHECK(control::root_from("B", "#") == 0);
  CHECK(!control::root_from("H", ""));

  mixer::Mixer m(4, 4, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  bool changed = false;
  std::string err;
  // El slot de pitch solo acepta afinadores.
  auto r = api.handle(R"({"cmd":"slot.insert","strip":0,"slot":8,"plugin":"x:double"})", changed);
  CHECK(r.find("afinación") != std::string::npos);
  r = api.handle(R"({"cmd":"slot.insert","strip":0,"slot":8,"plugin":"x:tune"})", changed);
  CHECK(r.empty());
  r = api.handle(R"({"cmd":"slot.insert","strip":2,"slot":8,"plugin":"x:tune"})", changed);
  CHECK(r.empty());
  CHECK(!m.move(0, 8, 0, err));

  // Re bemol menor (= C#): "Keyboard Mode" no se toca, "Key" va a C♯ y "Scale" a Minor.
  r = api.handle(R"({"cmd":"key.set","letter":"D","acc":"b","scale":"minor"})", changed);
  CHECK(changed && r.find("key_result") != std::string::npos);
  for (int s : {0, 2}) {
    auto p = m.processor(s, mixer::kPitchSlot);
    CHECK(p && std::lround(p->get_param(2) * 11) == 1);
    CHECK(p && std::lround(p->get_param(3) * 2) == 1);
    CHECK(p && p->get_param(1) == 0.0f);
  }
  // E bemol mayor: texto "E♭".
  api.handle(R"({"cmd":"key.set","letter":"E","acc":"b","scale":"major"})", changed);
  CHECK(std::lround(m.processor(0, mixer::kPitchSlot)->get_param(2) * 11) == 3);
  CHECK(std::lround(m.processor(0, mixer::kPitchSlot)->get_param(3) * 2) == 0);
  // Un afinador nuevo toma la tonalidad al cargarse; la tonalidad viaja en las escenas.
  api.handle(R"({"cmd":"slot.insert","strip":3,"slot":8,"plugin":"x:tune"})", changed);
  CHECK(std::lround(m.processor(3, mixer::kPitchSlot)->get_param(2) * 11) == 3);
  const auto snap = api.snapshot();
  CHECK(snap.get("key").get("letter").as_string() == "E");
  CHECK(snap.get("key").get("acc").as_string() == "b");
  CHECK(api.state_message().find("\"pitch_slot\":8") != std::string::npos);

  // Bypass solo de la afinación: todos los afinadores, los demás plugins no.
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":0,"plugin":"x:double"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"tune.bypass","value":true})", changed).empty());
  auto inf = m.info();
  CHECK(inf[0].slots[8].bypass && inf[2].slots[8].bypass && inf[3].slots[8].bypass);
  CHECK(!inf[0].slots[0].bypass && !inf[0].bypass);
  CHECK(api.handle(R"({"cmd":"tune.bypass","value":false})", changed).empty());
  inf = m.info();
  CHECK(!inf[0].slots[8].bypass && !inf[2].slots[8].bypass && !inf[3].slots[8].bypass);
}

void test_tempo() {
  // Textos de tiempo.
  CHECK(control::parse_ms("250 ms", "") == 250.0);
  CHECK(control::parse_ms("1.5s", "") == 1500.0);
  CHECK(control::parse_ms("0,25 sec", "") == 250.0);
  CHECK(control::parse_ms("40", "ms") == 40.0);
  CHECK(control::parse_ms("40", "", true) == 40.0);
  for (const char* t : {"Off", "", "50 %", "1/4", "120 BPM", "40", "-6 dB", "48 samples"}) CHECK(!control::parse_ms(t, ""));

  mixer::Mixer m(4, 4, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  bool changed = false;
  std::string err;
  auto list = [&] {
    Json j;
    CHECK(Json::parse(api.handle(R"({"cmd":"tap.list"})", changed), j, err));
    return j.get("items");
  };
  auto delay_ms = [&](int s, int j) { return m.processor(s, j)->get_param(5) * 1000.0; };
  auto pre_ms = [&](int s, int j) { const double v = m.processor(s, j)->get_param(0); return v * v * 200; };

  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":0,"plugin":"x:delay"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":1,"slot":2,"plugin":"x:verb"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":1,"slot":3,"plugin":"x:steps"})", changed).empty());
  // Se ofrecen el delay y el predelay; no la cola de la reverb, ni el mix, ni el feedback.
  auto items = list();
  CHECK(items.size() == 2);
  const auto& first = items.items()[0];
  CHECK(first.get("id").as_int() == 5 && first.get("kind").as_string() == "delay" && first.get("ms").as_number() == 300);
  CHECK(items[1].get("id").as_int() == 0 && items[1].get("kind").as_string() == "predelay" && items[1].get("div").as_string().empty());

  // Sin vincular, el tempo no toca nada.
  CHECK(api.handle(R"({"cmd":"tempo.set","bpm":100})", changed).empty() && changed);
  CHECK(std::fabs(delay_ms(0, 0) - 300) < 0.01);
  CHECK(std::dynamic_pointer_cast<FakeVerb>(m.processor(1, 2))->tempo == 100);

  // Al vincular toma el tiempo enseguida, y después sigue al tempo.
  CHECK(api.handle(R"({"cmd":"tap.link","strip":0,"slot":0,"id":5,"div":"1/8D"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"tap.link","strip":1,"slot":2,"id":0,"div":"1/64"})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 0) - 450) < 0.01);
  CHECK(std::fabs(pre_ms(1, 2) - 37.5) < 0.6);
  CHECK(api.handle(R"({"cmd":"tempo.set","bpm":126})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 0) - 357.143) < 0.01);
  CHECK(std::fabs(pre_ms(1, 2) - 29.762) < 0.6);
  // No entra en el rango (máximo 1 s): a la mitad, y se informa.
  CHECK(api.handle(R"({"cmd":"tap.link","strip":0,"slot":0,"id":5,"div":"1/1"})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 0) - 952.381) < 0.01);
  CHECK(list().items()[0].get("factor").as_number() == 0.5);
  CHECK(api.handle(R"({"cmd":"tap.link","strip":0,"slot":0,"id":5,"div":"1/4"})", changed).empty());

  // Errores.
  CHECK(api.handle(R"({"cmd":"tempo.set","bpm":5})", changed).find("tempo inválido") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"tap.link","strip":0,"slot":0,"id":6,"div":"1/4"})", changed).find("no es un tiempo") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"tap.link","strip":0,"slot":0,"id":5,"div":"1/5"})", changed).find("figura") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"tap.link","strip":3,"slot":0,"id":5,"div":"1/4"})", changed).find("vacío") != std::string::npos);

  // El vínculo viaja con el plugin: al moverlo, al copiarlo y al pasar el canal a estéreo.
  CHECK(api.handle(R"({"cmd":"slot.move","strip":0,"from":0,"to":3})", changed).empty());
  CHECK(api.handle(R"({"cmd":"slot.copy","strip":0,"slot":3,"to_strip":2,"to_slot":1})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"stereo":true})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.set","strip":1,"stereo":true})", changed).empty());
  CHECK(std::dynamic_pointer_cast<FakeVerb>(m.processor(1, 2))->tempo == 126);
  CHECK(api.handle(R"({"cmd":"tempo.set","bpm":80})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 3) - 750) < 0.01 && std::fabs(delay_ms(2, 1) - 750) < 0.01);

  // Cada escena recuerda su tempo y sus vínculos.
  CHECK(api.handle(R"({"cmd":"scene.save","index":0})", changed).empty());
  CHECK(api.handle(R"({"cmd":"tap.link","strip":2,"slot":1,"id":5,"div":""})", changed).empty());
  CHECK(api.handle(R"({"cmd":"tempo.set","bpm":120})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 3) - 500) < 0.01 && std::fabs(delay_ms(2, 1) - 750) < 0.01);
  CHECK(api.handle(R"({"cmd":"scene.save","index":1})", changed).empty());
  CHECK(api.handle(R"({"cmd":"scene.recall","index":0})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 3) - 750) < 0.01 && m.info()[2].slots[1].taps.size() == 1);
  CHECK(api.handle(R"({"cmd":"scene.recall","index":1})", changed).empty());
  CHECK(std::fabs(delay_ms(0, 3) - 500) < 0.01 && m.info()[2].slots[1].taps.empty());

  // Cambiar el plugin del slot borra el vínculo. Nuevo: tempo por defecto.
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":3,"plugin":"x:delay"})", changed).empty());
  CHECK(m.info()[0].slots[3].taps.empty());
  CHECK(api.handle(R"({"cmd":"show.new"})", changed).empty());
  Json st;
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("tempo").get("bpm").as_number() == 120 && !st.get("tempo").get("set").as_bool());
}

void test_steps() {
  mixer::Mixer m(2, 2, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  bool changed = false;
  std::string err;
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":0,"plugin":"x:steps"})", changed).empty());
  Json r;
  CHECK(Json::parse(api.handle(R"({"cmd":"slot.params","strip":0,"slot":0})", changed), r, err));
  const auto& ps = r.get("params");
  CHECK(ps[0].get("steps").as_int() == 2 && ps[0].get("choices")[2].get("label").as_string() == "C");
  CHECK(ps[1].get("steps").as_int() == 1 && ps[1].get("choices")[0].get("value").as_number() == 0 &&
        ps[1].get("choices")[1].get("label").as_string() == "On" && ps[1].get("choices")[1].get("value").as_number() == 1);
  CHECK(ps[2].get("steps").as_int() == 0 && !ps[2].has("choices"));
}

void test_copy() {
  mixer::Mixer m(3, 3, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  bool changed = false;
  std::string err;
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":0,"slot":1,"plugin":"x:state"})", changed).empty());
  auto sp = std::dynamic_pointer_cast<StateProc>(m.processor(0, 1));
  if (sp) sp->hidden = "ajuste-1";
  CHECK(api.handle(R"({"cmd":"slot.bypass","strip":0,"slot":1,"value":true})", changed).empty());
  // Option + arrastrar: copia con el estado, a otro canal.
  CHECK(api.handle(R"({"cmd":"slot.copy","strip":0,"slot":1,"to_strip":2,"to_slot":4})", changed).empty());
  auto c = std::dynamic_pointer_cast<StateProc>(m.processor(2, 4));
  CHECK(c && c->hidden == "ajuste-1" && m.info()[2].slots[4].bypass);
  CHECK(m.processor(0, 1) != nullptr);
  // Arrastrar a otro canal: mueve.
  CHECK(api.handle(R"({"cmd":"slot.move","strip":2,"from":4,"to":0,"to_strip":1})", changed).empty());
  CHECK(!m.info()[2].slots[4].used && m.info()[1].slots[0].used);
  c = std::dynamic_pointer_cast<StateProc>(m.processor(1, 0));
  CHECK(c && c->hidden == "ajuste-1");
  CHECK(api.handle(R"({"cmd":"slot.copy","strip":2,"slot":3,"to_strip":0,"to_slot":0})", changed).find("vacío") != std::string::npos);

  // Copiar y pegar un canal: plugins y estéreo; el destino conserva nombre y ruteo.
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"name":"Voz","stereo_from":1,"group":2})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.set","strip":2,"name":"Coro","input":1,"output":2})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.paste","strip":2})", changed).find("copiá") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"strip.copy","strip":0})", changed).find("strip_copied") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"strip.paste","strip":2})", changed).empty());
  const auto i2 = m.info()[2];
  CHECK(i2.name == "Coro" && i2.input == 1 && i2.output == 2);
  CHECK(i2.stereo_from == 1 && i2.group == 2 && i2.slots[1].used && !i2.slots[4].used);
  c = std::dynamic_pointer_cast<StateProc>(m.processor(2, 1));
  CHECK(c && c->hidden == "ajuste-1");

  // Borrar todos los plugins de un canal: queda vacío y en mono.
  CHECK(api.handle(R"({"cmd":"strip.clear","strip":2})", changed).empty());
  const auto i3 = m.info()[2];
  bool any = false;
  for (const auto& sl : i3.slots) any = any || sl.used;
  CHECK(!any && i3.stereo_from == -1 && i3.name == "Coro");

  // El medidor informa el uso del motor y los cortes.
  const std::string mm = api.meters_message();
  CHECK(mm.find("\"engine\"") != std::string::npos && mm.find("\"overruns\"") != std::string::npos &&
        mm.find("\"process_cpu\"") != std::string::npos);
}

void test_shows() {
  // base64 ida y vuelta con bytes binarios.
  std::string bin;
  for (int i = 0; i < 300; ++i) bin.push_back(char(i * 7));
  std::string back;
  CHECK(control::base64_decode(control::base64_encode(reinterpret_cast<const uint8_t*>(bin.data()), bin.size()), back));
  CHECK(back == bin);
  CHECK(!control::base64_decode("no*válido", back));

  const std::string dir = "test_shows_dir";
  std::filesystem::remove_all(dir);
  mixer::Mixer m(4, 4, 48000, 48);
  setup(m);
  control::MixerApi api(m);
  api.set_shows_dir(dir);
  std::string err;
  CHECK(api.load_file(err));
  bool changed = false;
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":1,"slot":0,"plugin":"x:state"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"slot.insert","strip":1,"slot":8,"plugin":"x:tune"})", changed).empty());
  CHECK(api.handle(R"({"cmd":"strip.set","strip":1,"name":"Voz","output":2,"stereo":true})", changed).empty());
  CHECK(api.handle(R"({"cmd":"key.set","letter":"D","acc":"b","scale":"minor"})", changed).find("error") == std::string::npos);
  CHECK(api.handle(R"({"cmd":"scene.save","index":0,"name":"Tema 1"})", changed).empty());
  auto sp = std::dynamic_pointer_cast<StateProc>(m.processor(1, 0));
  CHECK(sp != nullptr);
  if (sp) sp->hidden = bin;  // cambio hecho en la ventana del plugin, sin pasar por parámetros

  Json st;
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("show").as_string().empty() && st.get("show_dirty").as_bool());
  CHECK(api.handle(R"({"cmd":"show.save","name":"../malo"})", changed).find("inválido") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"show.save","name":"Fecha Rosario"})", changed).empty());
  CHECK(std::filesystem::exists(dir + "/Fecha Rosario.dspshow"));
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("show").as_string() == "Fecha Rosario" && !st.get("show_dirty").as_bool());
  CHECK(st.get("shows").size() == 1);

  // Nuevo: vacía todo.
  CHECK(api.handle(R"({"cmd":"show.new"})", changed).empty());
  auto info = m.info();
  CHECK(!info[1].slots[0].used && !info[1].slots[mixer::kPitchSlot].used && info[1].name != "Voz");
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("show").as_string().empty() && !st.get("key").get("set").as_bool());
  CHECK(st.get("scenes").size() == 0 || st.get("scenes")[0].get("empty").as_bool(true));

  // Abrir: vuelve todo, incluido el estado interno del plugin y el slot de afinación.
  CHECK(api.handle(R"({"cmd":"show.open","name":"Fecha Rosario"})", changed).empty());
  info = m.info();
  CHECK(info[1].name == "Voz" && info[1].stereo && info[1].output == 2);
  CHECK(info[1].slots[0].used && info[1].slots[mixer::kPitchSlot].used);
  sp = std::dynamic_pointer_cast<StateProc>(m.processor(1, 0));
  CHECK(sp && sp->hidden == bin);
  CHECK(Json::parse(api.state_message(), st, err));
  CHECK(st.get("key").get("letter").as_string() == "D" && st.get("key").get("acc").as_string() == "b");
  CHECK(st.get("scenes")[0].get("name").as_string() == "Tema 1");
  CHECK(!st.get("show_dirty").as_bool());

  // Un cambio marca el show como modificado.
  CHECK(api.handle(R"({"cmd":"strip.set","strip":0,"mute":true})", changed).empty());
  CHECK(Json::parse(api.state_message(), st, err) && st.get("show_dirty").as_bool());

  // Exportar e importar con otro nombre (pasar el show a otra compu).
  Json ex;
  CHECK(Json::parse(api.handle(R"({"cmd":"show.export","name":"Fecha Rosario"})", changed), ex, err));
  CHECK(ex.get("type").as_string() == "show_data" && ex.get("name").as_string() == "Fecha Rosario");
  CHECK(api.handle(R"({"cmd":"show.new"})", changed).empty());
  Json imp = Json::object();
  imp["cmd"] = "show.import";
  imp["name"] = "Copia";
  imp["data"] = ex.get("data").as_string();
  CHECK(api.handle(imp.dump(), changed).empty());
  sp = std::dynamic_pointer_cast<StateProc>(m.processor(1, 0));
  CHECK(sp && sp->hidden == bin);
  CHECK(api.list_shows().size() == 2);
  imp["data"] = "{\"nada\":1}";
  CHECK(api.handle(imp.dump(), changed).find("válido") != std::string::npos);
  CHECK(api.handle(R"({"cmd":"show.delete","name":"Copia"})", changed).empty());
  CHECK(api.list_shows().size() == 1);
  CHECK(api.handle(R"({"cmd":"show.open","name":"No existe"})", changed).find("no existe") != std::string::npos);
  std::filesystem::remove_all(dir);
}

int main() {
  test_json();
  test_ws_key();
  test_display_names();
  test_mixer();
  test_mono_stereo();
  test_stereo_only_in_mono();
  test_api();
  test_key();
  test_shows();
  test_copy();
  test_steps();
  test_tempo();
  test_server();
  TEST_MAIN_END();
}
