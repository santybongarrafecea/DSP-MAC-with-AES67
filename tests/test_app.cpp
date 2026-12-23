// Configuración de la app (ida y vuelta por JSON) y, en macOS, la placa por Core Audio si
// la máquina tiene alguna (en CI puede no haber ninguna).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "app/app_config.hpp"
#include "app/latency_scan.hpp"
#include "app/net_ifaces.hpp"
#include "engine/coreaudio_engine.hpp"
#include "engine/midi_input.hpp"

using namespace dspaes;

static int failures = 0;
#define CHECK(c)                                                  \
  do {                                                            \
    if (!(c)) {                                                   \
      std::fprintf(stderr, "falló: %s (línea %d)\n", #c, __LINE__); \
      ++failures;                                                 \
    }                                                             \
  } while (0)

// Medición de latencias en procesos aparte (relanza el programa principal en modo medidor).
void test_latency(const char* exe) {
  std::vector<dspaes::mixer::CatalogEntry> es = {
      {"builtin:delay", "Retardo", "DSP", {}, ""}, {"builtin:gain", "Ganancia", "DSP", {}, ""},
      {"au:nada", "Nada", "X", {"Nada"}, "AU"}, {"builtin:hpf", "Pasa altos", "DSP", {}, ""}};
  dspaes::app::LatencyScanOptions o;
  o.self_exe = exe;
  o.parallel = 2;
  o.timeout_s = 10;
  int last = 0;
  o.progress = [&](int d, int) { last = d; };
  const auto r = dspaes::app::measure_latencies(es, o, nullptr);
  CHECK(r.members().size() == 4);
  CHECK(r.get("builtin:delay").get("samples").as_int(-1) == 0);
  CHECK(r.get("au:nada").has("error"));
  CHECK(last == 4);
}

int main(int argc, char** argv) {
  if (argc > 1) test_latency(argv[1]);
  app::AppConfig c;
  c.audio = "aes67";
  c.device = "uid-1";
  c.buffer = 32;
  c.sample_rate = 96000;
  c.iface = "en7";
  c.rx = {"CL5 1-8", "CL5 9-16"};
  c.midi_input = "*";
  c.http_port = 8090;
  const std::string path = "test_app_config.json";
  std::string e;
  CHECK(c.save(path, e));
  app::AppConfig d;
  CHECK(d.load(path, e));
  CHECK(d.audio == "aes67" && d.device == "uid-1" && d.buffer == 32 && d.sample_rate == 96000);
  CHECK(d.iface == "en7" && d.rx.size() == 2 && d.rx[1] == "CL5 9-16");
  CHECK(d.midi_input == "*" && d.http_port == 8090);
  std::remove(path.c_str());

  // Dónde conectarse: placas reales primero, sin DHCP al final, túneles de VPN afuera.
  const auto ifs = app::reachable_ifaces({{"en5", "169.254.10.2"},
                                          {"bridge100", "192.168.64.1"},
                                          {"utun3", "10.8.0.2", true},
                                          {"en0", "192.168.1.35"}});
  CHECK(ifs.size() == 3);
  CHECK(ifs.size() == 3 && ifs[0].name == "en0" && ifs[1].name == "bridge100" && ifs[2].name == "en5");

  // Valores inválidos vuelven a los de por defecto.
  util::Json j;
  CHECK(util::Json::parse("{\"audio\":\"xx\",\"buffer\":3,\"http_port\":-1,\"tx_flows\":99}", j, e));
  const auto f = app::AppConfig::from_json(j);
  CHECK(f.audio == "coreaudio" && f.buffer == 64 && f.http_port == 8080 && f.tx_flows == 2);

  const auto devs = engine::list_audio_devices();
  std::printf("Core Audio: %s, %zu placas\n", engine::coreaudio_supported() ? "sí" : "no", devs.size());
  for (const auto& dv : devs) std::printf("  %s: %d in / %d out, %.0f Hz\n", dv.name.c_str(), dv.inputs, dv.outputs, dv.rate);
  for (const auto& m : engine::list_midi_inputs()) std::printf("  MIDI: %s\n", m.c_str());

  const engine::AudioDeviceInfo* out = nullptr;
  for (const auto& dv : devs)
    if (dv.outputs > 0) {
      out = &dv;
      break;
    }
  if (out) {
    engine::CoreAudioEngine ca;
    engine::CoreAudioConfig cfg;
    cfg.device = out->uid;
    cfg.sample_rate = out->rate > 0 ? out->rate : 48000;
    cfg.buffer = 256;
    std::atomic<uint64_t> frames{0};
    const bool ok = ca.start(cfg,
                             [&](const float* const*, int, float* const* o, int oc, uint32_t n, uint64_t) {
                               for (int ch = 0; ch < oc; ++ch)
                                 if (o[ch])
                                   for (uint32_t i = 0; i < n; ++i) o[ch][i] = 0.0f;
                               frames += n;
                             },
                             e);
    if (!ok) {
      std::printf("  aviso: no arrancó %s: %s\n", out->name.c_str(), e.c_str());
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      const auto s = ca.stats();
      std::printf("  %s: %llu callbacks, %llu muestras, ida y vuelta %.2f ms\n", s.device.c_str(),
                  (unsigned long long)s.callbacks, (unsigned long long)frames.load(), s.round_trip_ms());
      ca.stop();
      if (s.callbacks == 0) std::printf("  aviso: la placa no pidió audio (máquina virtual sin audio real)\n");
    }
  } else if (!engine::coreaudio_supported()) {
    engine::CoreAudioEngine ca;
    CHECK(!ca.start({}, nullptr, e));
  }

  if (failures) return 1;
  std::printf("test_app: OK\n");
  return 0;
}
