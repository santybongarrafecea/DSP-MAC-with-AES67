// El programa completo: motor de audio (AES67, placa por Core Audio o demo), mixer de
// plugins y control web. Lo usan aes67-dsp (línea de comandos), DSP Server y DSP Local.
#include "app/app_main.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>

#include "app/app_config.hpp"
#include "app/latency_scan.hpp"
#include "control/mixer_api.hpp"
#include "control/web_assets.hpp"
#include "control/ws_server.hpp"
#include "demo_plugins.hpp"
#include "engine/aes67_engine.hpp"
#include "engine/coreaudio_engine.hpp"
#include "engine/discovery.hpp"
#include "engine/midi_input.hpp"
#include "host/editor.hpp"
#include "host/plugin_scanner.hpp"
#include "host/defeedback_processor.hpp"
#include "mixer/mixer.hpp"
#include "net/local_clock.hpp"

namespace dspaes { const char* build_version(); }

namespace dspaes::app {

using util::Json;

namespace {
volatile std::sig_atomic_t g_stop = 0;
std::atomic<bool> g_restart{false};
void on_signal(int) { g_stop = 1; }

void usage() {
  std::fprintf(stderr,
               "uso: aes67-dsp [--audio coreaudio|aes67|demo] [--config <archivo>]\n"
               "  placa (Core Audio): [--device <nombre o uid>] [--sample-rate 48000] [--buffer 64]\n"
               "  red AES67:          --iface <en0> [--rx <nombre>]... [--rx-sdp <archivo>]...\n"
               "                      [--tx-name MacDSP] [--tx-flows 2] [--tx-group 239.69.10.101]\n"
               "                      [--link-offset-ms 2.5] [--tone <Hz>] [--discover-seconds 35]\n"
               "                      [--multicast-loop]\n"
               "  MIDI:               [--midi <nombre>|*]\n"
               "  general:            [--http-port 8080] [--http-bind 0.0.0.0] [--state mixer.json]\n"
               "                      [--shows-dir carpeta]  (archivos .dspshow; por defecto en la carpeta de soporte)\n"
               "                      [--defeedback-model archivo]  (por defecto defeedback.bin en la carpeta de soporte)\n"
               "                      [--duration <s>] [--demo] [--demo-plugins] [--no-gui]\n"
               "                      [--vst3-path <carpeta>]... [--no-plugin-scan] [--rescan-plugins]\n"
               "                      [--scan-timeout 20] [--plugin-cache <archivo>]\n"
               "       aes67-dsp --list-devices\n");
}

// Entradas de prueba para el modo demo: cada canal con un nivel y un ritmo distinto.
void demo_inputs(std::vector<std::vector<float>>& in, uint64_t t0, uint32_t frames) {
  for (size_t c = 0; c < in.size(); ++c) {
    const double f = 110.0 * double(c + 1);
    const double base = std::pow(10.0, (-30.0 + 2.0 * double(c % 10)) / 20.0);
    for (uint32_t i = 0; i < frames; ++i) {
      const double t = double(t0 + i) / 48000.0;
      const double env = 0.55 + 0.45 * std::sin(2 * M_PI * (0.3 + 0.07 * double(c)) * t);
      in[c][i] = float(base * env * std::sin(2 * M_PI * f * t));
    }
  }
}


struct NetIface {
  std::string name, ip;
};
std::vector<NetIface> list_ifaces() {
  std::vector<NetIface> out;
  ifaddrs* ifa = nullptr;
  if (getifaddrs(&ifa) != 0) return out;
  for (auto* p = ifa; p; p = p->ifa_next) {
    if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
    if (p->ifa_flags & IFF_LOOPBACK) continue;
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(p->ifa_addr)->sin_addr, buf, sizeof buf);
    out.push_back({p->ifa_name, buf});
  }
  freeifaddrs(ifa);
  return out;
}

void print_devices() {
  const auto devs = engine::list_audio_devices();
  if (!engine::coreaudio_supported()) std::printf("Placas: Core Audio solo está en macOS.\n");
  for (const auto& d : devs) {
    std::printf("%s %-40s %2d in / %2d out, %.0f Hz  uid=%s\n", d.is_default ? "*" : " ", d.name.c_str(),
                d.inputs, d.outputs, d.rate, d.uid.c_str());
  }
  for (const auto& m : engine::list_midi_inputs()) std::printf("MIDI: %s\n", m.c_str());
  for (const auto& i : list_ifaces()) std::printf("Red: %s %s\n", i.name.c_str(), i.ip.c_str());
}

// Flags que eligen el audio: al reiniciar desde la UI se sacan para que mande la configuración nueva.
bool is_audio_flag(const std::string& a, bool& takes_value) {
  static const char* with_value[] = {"--audio", "--iface", "--rx", "--rx-sdp", "--device", "--sample-rate",
                                     "--buffer", "--midi", "--tx-name", "--tx-flows", "--tx-group",
                                     "--link-offset-ms", "--config"};
  for (const char* f : with_value) {
    if (a == f) {
      takes_value = true;
      return true;
    }
  }
  takes_value = false;
  return a == "--demo";
}
}  // namespace

int run_app(Edition edition, int argc, char** argv) {
  // Modo escáner: el programa se relanza a sí mismo para cargar cada plugin aparte.
  int child_code = 0;
  if (host::run_scan_child_if_requested(argc, argv, &child_code)) return child_code;
  if (run_latency_child_if_requested(argc, argv, &child_code)) return child_code;
  g_stop = 0;
  g_restart = false;

  std::printf("DSP versión %s\n", build_version());
  // ---- Configuración: archivo + flags ----
  std::string config_path = default_config_path();
  for (int i = 1; i + 1 < argc; ++i)
    if (std::string(argv[i]) == "--config") config_path = argv[i + 1];
  AppConfig conf;
  {
    std::string e;
    conf.load(config_path, e);  // si no existe, valores por defecto (placa por defecto de la Mac)
  }

  engine::EngineConfig cfg;
  std::vector<std::string> rx_sdp_files;
  std::string state_file = edition == Edition::Cli ? "" : default_state_path();
  std::string shows_dir = support_dir() + "/shows";
  std::string defeedback_model = support_dir() + "/defeedback.bin";
  std::string http_bind = "0.0.0.0";
  bool demo_plugins = false, plugin_scan = true, rescan = false, gui = true, iface_flag = false;
  double scan_timeout = 20;
  std::string scan_cache = host::default_scan_cache_path();
  std::vector<std::string> vst3_paths;
  double tone_hz = 0, discover_s = 35, duration_s = 0;
  std::vector<std::string> rx_flag;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a.rfind("-psn_", 0) == 0) continue;  // macOS lo agrega al abrir desde el Finder
    if (a == "--config") val();
    else if (a == "--audio") conf.audio = val();
    else if (a == "--device") conf.device = val();
    else if (a == "--sample-rate") conf.sample_rate = std::atof(val().c_str());
    else if (a == "--buffer") conf.buffer = std::atoi(val().c_str());
    else if (a == "--midi") conf.midi_input = val();
    else if (a == "--iface") conf.iface = val(), iface_flag = true;
    else if (a == "--rx") rx_flag.push_back(val());
    else if (a == "--rx-sdp") rx_sdp_files.push_back(val());
    else if (a == "--tx-name") conf.tx_name = val();
    else if (a == "--tx-flows") conf.tx_flows = std::atoi(val().c_str());
    else if (a == "--tx-group") cfg.tx_group_base = val();
    else if (a == "--link-offset-ms") conf.link_ms = std::atof(val().c_str());
    else if (a == "--tone") tone_hz = std::atof(val().c_str());
    else if (a == "--discover-seconds") discover_s = std::atof(val().c_str());
    else if (a == "--duration") duration_s = std::atof(val().c_str());
    else if (a == "--multicast-loop") cfg.multicast_loop = true;
    else if (a == "--http-port") conf.http_port = std::atoi(val().c_str());
    else if (a == "--http-bind") http_bind = val();
    else if (a == "--state") state_file = val();
    else if (a == "--shows-dir") shows_dir = val();
    else if (a == "--defeedback-model") defeedback_model = val();
    else if (a == "--demo") conf.audio = "demo";
    else if (a == "--demo-plugins") demo_plugins = true;
    else if (a == "--vst3-path") vst3_paths.push_back(val());
    else if (a == "--no-plugin-scan") plugin_scan = false;
    else if (a == "--rescan-plugins") rescan = true;
    else if (a == "--no-gui") gui = false;
    else if (a == "--scan-timeout") scan_timeout = std::atof(val().c_str());
    else if (a == "--plugin-cache") scan_cache = val();
    else if (a == "--list-devices") {
      print_devices();
      return 0;
    } else {
      usage();
      return 2;
    }
  }
  // Compatibilidad: --iface sin --audio quiere decir AES67.
  if (iface_flag && conf.audio == "coreaudio") {
    bool explicit_audio = false;
    for (int i = 1; i < argc; ++i) explicit_audio |= std::string(argv[i]) == "--audio";
    if (!explicit_audio) conf.audio = "aes67";
  }
  if (!rx_flag.empty()) conf.rx = rx_flag;
  if (conf.audio != "coreaudio" && conf.audio != "aes67" && conf.audio != "demo") {
    usage();
    return 2;
  }
  const std::string mode = conf.audio;
  if (mode == "demo") demo_plugins = true;
  cfg.iface = conf.iface;
  cfg.tx_name = conf.tx_name;
  cfg.tx_flows = conf.tx_flows;
  cfg.link_offset_frames = uint32_t(std::lround(conf.link_ms * 48.0));
  const std::vector<std::string>& rx_names = conf.rx;

  // Si el audio no arranca (placa desconectada, red sin AES67...), el programa sigue con el
  // control web y la ventana de configuración para poder elegir otra cosa.
  std::string start_error;
  auto fail_start = [&](const std::string& e) -> int {
    start_error = e;
    std::fprintf(stderr, "Audio: %s\n", e.c_str());
    return 0;
  };
  if (mode == "aes67" && cfg.iface.empty()) fail_start("falta elegir la interfaz de red (por ejemplo en0)");

  // ---- Flujos de entrada (AES67) ----
  if (start_error.empty() && mode == "aes67") [&] {
  for (const auto& path : rx_sdp_files) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    const auto d = aes67::parse_sdp(ss.str());
    if (!d) {
      std::fprintf(stderr, "No pude leer el SDP de %s\n", path.c_str());
      return fail_start("no pude leer el SDP de " + path);
    }
    cfg.rx.push_back(*d);
  }
  if (!rx_names.empty() && mode == "aes67") {
    const auto iface = net::lookup_interface(cfg.iface);
    if (!iface) {
      return fail_start("no encuentro una IPv4 en " + cfg.iface);
    }
    std::printf("Buscando flujos por SAP (hasta %.0f s)...\n", discover_s);
    std::fflush(stdout);
    auto all_found = [&](const std::vector<engine::DiscoveredStream>& seen) {
      for (const auto& name : rx_names) {
        bool ok = false;
        for (const auto& s : seen) ok |= s.desc.name.find(name) != std::string::npos;
        if (!ok) return false;
      }
      return true;
    };
    std::string err;
    const auto found =
        engine::discover_streams(*iface, discover_s, cfg.multicast_loop, err, all_found);
    for (const auto& name : rx_names) {
      const engine::DiscoveredStream* match = nullptr;
      for (const auto& s : found) {
        if (s.desc.name.find(name) != std::string::npos) {
          match = &s;
          break;
        }
      }
      if (!match) {
        std::fprintf(stderr, "No encontré un flujo que contenga \"%s\". Flujos vistos:\n", name.c_str());
        for (const auto& s : found) std::fprintf(stderr, "  \"%s\"\n", s.desc.name.c_str());
        return fail_start("no encontré el flujo \"" + name + "\" (¿la consola está en modo AES67?)");
      }
      std::printf("Recibo \"%s\" (%s, %d canales)\n", match->desc.name.c_str(),
                  match->desc.group_ip.c_str(), match->desc.channels);
      cfg.rx.push_back(match->desc);
    }
  }

    return 0;
  }();

  // ---- Placa (Core Audio): se abre antes del mixer para saber cuántos canales tiene ----
  engine::CoreAudioEngine ca;
  engine::CoreAudioConfig ca_cfg;
  ca_cfg.device = conf.device;
  ca_cfg.sample_rate = conf.sample_rate;
  ca_cfg.buffer = uint32_t(conf.buffer);
  int ca_inputs = 0, ca_outputs = 0;
  std::string ca_name;
  if (mode == "coreaudio") {
    if (!engine::coreaudio_supported()) {
      fail_start("las placas por Core Audio solo funcionan en macOS; elegí AES67 o demo");
    } else {
      // Se cuentan los canales sin arrancar: el mixer tiene que existir antes que el audio.
      const auto devs = engine::list_audio_devices();
      const engine::AudioDeviceInfo* found = nullptr;
      for (const auto& d : devs) {
        if (conf.device.empty() ? d.is_default : (d.uid == conf.device)) found = &d;
      }
      if (!found && !conf.device.empty()) {
        for (const auto& d : devs)
          if (d.name.find(conf.device) != std::string::npos) {
            found = &d;
            break;
          }
      }
      if (!found) {
        fail_start("no encuentro la placa \"" + (conf.device_name.empty() ? conf.device : conf.device_name) +
                   "\" (¿está conectada?)");
      } else {
        ca_inputs = found->inputs;
        ca_outputs = found->outputs;
        ca_name = found->name;
      }
    }
  }

  // ---- Mixer ----
  const int strips = cfg.tx_flows * cfg.tx_channels_per_flow;
  const double rate = mode == "coreaudio" ? conf.sample_rate : 48000.0;
  const uint32_t mix_block = mode == "coreaudio" ? uint32_t(std::max(64, std::min(conf.buffer, 1024))) : 64;
  std::vector<std::string> input_labels;
  if (mode == "demo" || tone_hz > 0) {
    for (int c = 0; c < strips; ++c) {
      input_labels.push_back((mode == "demo" ? "Demo " : "Tono ") + std::to_string(c + 1));
    }
  } else if (mode == "coreaudio") {
    for (int c = 0; c < ca_inputs; ++c) input_labels.push_back("Entrada " + std::to_string(c + 1));
  } else {
    for (const auto& r : cfg.rx) {
      for (int c = 0; c < r.channels; ++c) input_labels.push_back(r.name + " · " + std::to_string(c + 1));
    }
  }
  const int inputs = int(input_labels.size());
  host::configure_defeedback({defeedback_model, mode == "coreaudio" ? uint32_t(conf.buffer) : 48u});
  mixer::Mixer mix(strips, inputs, rate, mix_block);
  std::vector<mixer::CatalogEntry> catalog;
  std::vector<std::pair<std::string, std::string>> failed_plugins;
  if (plugin_scan) {
    // Cada VST3 se carga en un proceso aparte con tiempo límite: uno que se cuelga o se cae
    // se saltea y no frena el arranque. Los AU solo se listan (no se cargan).
    host::ScanOptions so;
    so.self_exe = host::self_executable_path(argv[0]);
    so.extra_dirs = vst3_paths;
    so.cache_file = scan_cache;
    so.rescan = rescan;
    so.timeout_s = scan_timeout;
    so.progress = [](const std::string& path, int done, int total) {
      std::printf("  [%d/%d] %s\n", done, total, path.substr(path.find_last_of('/') + 1).c_str());
      std::fflush(stdout);
    };
    std::printf("Buscando plugins VST3...\n");
    std::fflush(stdout);
    const auto rep = host::scan_plugins(so);
    std::vector<mixer::Vst3Found> found;
    for (const auto& p : rep.plugins) found.push_back({p.path, p.cid, p.name, p.vendor});
    catalog = mixer::catalog_with(found);
    std::printf("VST3: %d escaneados, %d del caché (%s)\n", rep.scanned, rep.from_cache,
                scan_cache.empty() ? "sin caché" : scan_cache.c_str());
    for (const auto& f : rep.failed) {
      std::fprintf(stderr, "  salteado: %s: %s\n", f.path.c_str(), f.reason.c_str());
      failed_plugins.push_back({f.path, f.reason});
    }
  } else {
    catalog = mixer::builtin_catalog();
  }
  if (demo_plugins) {
    auto d = demo::demo_catalog();
    catalog.insert(catalog.end(), d.begin(), d.end());
    mix.set_factory([](const mixer::CatalogEntry& e, int ch, std::string& err) {
      if (auto p = demo::create_demo(e.id)) return p;
      return mixer::default_factory(e, ch, err);
    });
  }
  std::printf("Plugins disponibles: %zu\n", catalog.size());
  mix.set_catalog(std::move(catalog));

  control::MixerApi api(mix);
  api.set_input_labels(input_labels);
  // Salidas: AES67 y demo, una por canal enviado; placa, las salidas que tenga.
  {
    const int outs = mode == "coreaudio" ? ca_outputs : strips;
    if (mode == "coreaudio") mix.set_output_count(outs);
    std::vector<std::string> labels;
    for (int o = 0; o < outs; ++o) {
      if (mode == "aes67") {
        const int flow = o / cfg.tx_channels_per_flow;
        labels.push_back(cfg.tx_name + " " + std::to_string(flow * cfg.tx_channels_per_flow + 1) + "-" +
                         std::to_string((flow + 1) * cfg.tx_channels_per_flow) + " · " +
                         std::to_string(o % cfg.tx_channels_per_flow + 1));
      } else {
        labels.push_back("Salida " + std::to_string(o + 1));
      }
    }
    api.set_output_labels(labels);
  }
  api.set_failed_plugins(failed_plugins);
  {
    Json lat;
    if (load_latencies(default_latency_path(), lat)) api.set_plugin_latencies(lat);
  }
  Json info = Json::object();
  info["block"] = mode == "coreaudio" ? double(conf.buffer) : 48.0;
  info["rate"] = rate;
  info["demo"] = mode == "demo";
  info["audio"] = mode;
  info["editor"] = host::editor_supported() && gui;
  info["version"] = build_version();
  info["edition"] = edition == Edition::Server ? "server" : edition == Edition::Local ? "local" : "cli";
  api.set_info(info);
  api.set_state_file(state_file);
  api.set_shows_dir(shows_dir);
  {
    std::string err;
    if (!api.load_file(err)) std::fprintf(stderr, "Estado: %s (sigo con lo que se pudo cargar)\n", err.c_str());
  }

  // ---- MIDI ----
  engine::MidiInput midi;
  if (!conf.midi_input.empty()) {
    std::string e;
    if (!midi.open(conf.midi_input, e)) std::fprintf(stderr, "MIDI: %s\n", e.c_str());
  }

  // ---- Audio ----
  const double tone_inc = 2.0 * M_PI * tone_hz / 48000.0;
  std::vector<std::vector<float>> tone_buf(size_t(strips), std::vector<float>(64, 0.0f));
  std::vector<const float*> tone_ptr;
  for (auto& v : tone_buf) tone_ptr.push_back(v.data());

  engine::ProcessFn process = [&](const float* const* in, int in_ch, float* const* out, int out_ch,
                                  uint32_t frames, uint64_t sample_time) {
    if (tone_hz > 0) {
      // Fase calculada desde el tiempo PTP: todas las salidas y equipos quedan en fase.
      for (uint32_t i = 0; i < frames; ++i) {
        const double ph = std::fmod(double(sample_time + i) * tone_inc, 2.0 * M_PI);
        const float v = 0.25f * float(std::sin(ph));  // -12 dBFS
        for (auto& b : tone_buf) b[i] = v;
      }
      mix.process(tone_ptr.data(), int(tone_ptr.size()), out, out_ch, frames);
    } else {
      mix.process(in, in_ch, out, out_ch, frames);
    }
  };

  // Placa: el mixer procesa los 16 canales y cada uno suma en la salida de la placa que tenga
  // elegida. Si la placa entrega bloques más grandes, se procesa en partes.
  std::vector<std::vector<float>> ca_out(size_t(std::max(ca_outputs, 1)), std::vector<float>(mix_block, 0.0f));
  std::vector<float*> ca_out_ptr;
  for (auto& v : ca_out) ca_out_ptr.push_back(v.data());
  std::vector<const float*> ca_in_ptr(size_t(std::max(ca_inputs, 1)), nullptr);
  engine::ProcessFn ca_process = [&](const float* const* in, int in_ch, float* const* out, int out_ch,
                                     uint32_t frames, uint64_t) {
    in_ch = std::min(in_ch, int(ca_in_ptr.size()));
    for (uint32_t pos = 0; pos < frames;) {
      const uint32_t n = std::min(frames - pos, mix_block);
      for (int c = 0; c < in_ch; ++c) ca_in_ptr[size_t(c)] = in[c] + pos;
      mix.process(ca_in_ptr.data(), in_ch, ca_out_ptr.data(), ca_outputs, n);
      for (int c = 0; c < out_ch; ++c) {
        if (!out[c]) continue;
        if (c < ca_outputs) std::memcpy(out[c] + pos, ca_out[size_t(c)].data(), n * sizeof(float));
        else std::memset(out[c] + pos, 0, n * sizeof(float));
      }
      pos += n;
    }
  };

  engine::Aes67Engine eng;
  bool eng_running = false;
  std::thread demo_thread;
  std::atomic<bool> demo_run{true};
  auto stop_audio = [&] {
    if (demo_thread.joinable()) {
      demo_run = false;
      demo_thread.join();
    }
    if (eng_running) eng.stop();
    eng_running = false;
    ca.stop();
  };
  if (!start_error.empty()) {
    // Sin audio: solo control web y configuración.
  } else if (mode == "demo") {
    // Sin red: un hilo llama al mixer cada 1 ms, como lo haría el motor AES67.
    demo_thread = std::thread([&] {
      net::make_current_thread_realtime(1000000);
      std::vector<std::vector<float>> in(size_t(inputs), std::vector<float>(48)),
          out(size_t(strips), std::vector<float>(48));
      std::vector<const float*> ip;
      std::vector<float*> op;
      for (auto& v : in) ip.push_back(v.data());
      for (auto& v : out) op.push_back(v.data());
      uint64_t t = 0;
      auto next = std::chrono::steady_clock::now();
      while (demo_run) {
        demo_inputs(in, t, 48);
        mix.process(ip.data(), inputs, op.data(), strips, 48);
        t += 48;
        next += std::chrono::milliseconds(1);
        std::this_thread::sleep_until(next);
        if (std::chrono::steady_clock::now() - next > std::chrono::milliseconds(50)) {
          next = std::chrono::steady_clock::now();
        }
      }
    });
    std::printf("Modo demo: sin red, con entradas de prueba y plugins simulados.\n");
  } else if (mode == "coreaudio") {
    std::string err;
    if (!ca.start(ca_cfg, ca_process, err)) {
      fail_start(err);
    } else {
      const auto s = ca.stats();
      std::printf("Placa: %s, %d entradas / %d salidas, %.0f Hz, buffer %u\n", s.device.c_str(), s.inputs,
                  s.outputs, s.rate, s.buffer);
      std::printf("Latencia ida y vuelta según el driver: %.2f ms (entrada %.2f + salida %.2f)\n",
                  s.round_trip_ms(), s.input_latency_ms, s.output_latency_ms);
    }
  } else {
    std::string err;
    if (!eng.start(cfg, process, err)) {
      fail_start("no pude arrancar el motor AES67: " + err);
    } else {
      eng_running = true;
      std::printf("Salidas AES67 (aparecen en Dante Controller cuando hay reloj PTP):\n");
      for (const auto& d : eng.tx_streams()) {
        std::printf("  \"%s\" en %s:%u, %d canales\n", d.name.c_str(), d.group_ip.c_str(), d.port,
                    d.channels);
      }
      std::printf("Latencia del sistema estimada: %.2f ms (buffer %.2f ms + bloque 1 ms + Dante 2 ms)\n",
                  conf.link_ms + 1.0 + 2.0, conf.link_ms);
    }
  }

  // ---- Configuración desde la UI (web o ventana) ----
  auto devices_json = [&]() {
    Json j = Json::object();
    j["type"] = "audio_devices";
    j["config"] = conf.to_json();
    j["coreaudio"] = engine::coreaudio_supported();
    Json a = Json::array();
    for (const auto& d : engine::list_audio_devices()) {
      Json o = Json::object();
      o["uid"] = d.uid;
      o["name"] = d.name;
      o["inputs"] = d.inputs;
      o["outputs"] = d.outputs;
      o["rate"] = d.rate;
      o["default"] = d.is_default;
      Json r = Json::array();
      for (double x : d.rates) r.push_back(Json(x));
      o["rates"] = r;
      o["min_buffer"] = d.min_buffer;
      o["max_buffer"] = d.max_buffer;
      a.push_back(o);
    }
    j["audio"] = a;
    Json mi = Json::array();
    for (const auto& n : engine::list_midi_inputs()) mi.push_back(Json(n));
    j["midi"] = mi;
    Json ifs = Json::array();
    for (const auto& i : list_ifaces()) {
      Json o = Json::object();
      o["name"] = i.name;
      o["ip"] = i.ip;
      ifs.push_back(o);
    }
    j["ifaces"] = ifs;
    return j;
  };
  control::WsServer server;
  auto apply_config = [&](AppConfig c) {
    // El nombre de la placa se guarda para mostrarlo aunque no esté conectada.
    for (const auto& d : engine::list_audio_devices())
      if (d.uid == c.device) c.device_name = d.name;
    std::string e;
    if (!c.save(config_path, e)) {
      Json j = Json::object();
      j["type"] = "error";
      j["message"] = e;
      server.broadcast(j.dump());
      return;
    }
    Json j = Json::object();
    j["type"] = "restarting";
    j["http_port"] = c.http_port;
    server.broadcast(j.dump());
    std::printf("Configuración nueva guardada en %s; reinicio el audio.\n", config_path.c_str());
    g_restart = true;
    g_stop = 1;
  };

  // ---- Control web ----
  std::mutex views_mu;
  std::map<control::WsServer::ClientId, std::pair<int, int>> views;  // quién mira qué ventana
  std::map<control::WsServer::ClientId, int> fb_views;  // quién mira el de-feedback de qué canal (con views_mu)
  // Cuando el usuario cierra la ventana de un plugin en la Mac: guardar lo que cambió en ella.
  host::set_editor_closed_callback([&] {
    std::string e;
    api.save_file(e);
    server.broadcast(api.state_message());
  });
  std::atomic<int> status_tick{0};
  // ---- Medición de latencias de todos los plugins (a pedido, en segundo plano) ----
  std::thread lat_thread;
  std::atomic<bool> lat_running{false}, lat_cancel{false};
  std::atomic<int> lat_done{0}, lat_total{0};
  const std::string self_exe = host::self_executable_path(argv[0]);
  auto status_message = [&]() {
    Json j = Json::object();
    j["type"] = "status";
    j["midi"] = midi.is_open() ? midi.last() : std::string();
    if (!start_error.empty()) {
      j["ok"] = false;
      j["label"] = "SIN AUDIO";
      j["detail"] = start_error;
      return j.dump();
    }
    if (mode == "demo") {
      j["ok"] = true;
      j["label"] = "DEMO";
      j["detail"] = "Modo demo: sin red ni consola";
      return j.dump();
    }
    if (mode == "coreaudio") {
      const auto s = ca.stats();
      j["ok"] = s.running;
      j["label"] = "PLACA";
      char detail[256];
      std::snprintf(detail, sizeof detail, "%s, %.0f kHz, buffer %u, ida y vuelta ~%.1f ms, cortes %llu",
                    s.device.c_str(), s.rate / 1000.0, s.buffer, s.round_trip_ms(),
                    (unsigned long long)s.overloads);
      j["detail"] = detail;
      return j.dump();
    }
    const auto s = eng.stats();
    const bool locked = s.ptp.state == ptp::Slave::State::Locked;
    j["ok"] = locked;
    j["ptp"] = locked ? "LOCK" : (s.ptp.state == ptp::Slave::State::Uncalibrated ? "CALIBRANDO" : "BUSCANDO");
    j["label"] = std::string("PTP ") + j.get("ptp").as_string();
    char detail[160];
    std::snprintf(detail, sizeof detail, "jitter %.1f us, audio tarde %llu veces",
                  s.ptp.sigma_ns / 1e3, (unsigned long long)s.late_wakeups);
    j["detail"] = detail;
    Json rx = Json::array();
    for (const auto& r : s.rx) {
      Json o = Json::object();
      o["name"] = r.name;
      o["packets"] = r.packets;
      o["missing"] = r.missing_frames;
      o["margin_ms"] = r.margin_frames / 48.0;
      rx.push_back(o);
    }
    j["rx"] = rx;
    return j.dump();
  };
  if (conf.http_port > 0) {
    for (const auto& f : control::web_assets()) server.add_file(f.path, {f.content_type, f.body});
    control::WsServer::Callbacks cb;
    cb.on_open = [&](control::WsServer::ClientId id) {
      server.send(id, api.state_message());
      server.send(id, api.catalog_message());
      server.send(id, status_message());
    };
    cb.on_message = [&](control::WsServer::ClientId id, const std::string& text) {
      Json m;
      std::string perr;
      const bool parsed = Json::parse(text, m, perr);
      const std::string cmd = parsed ? m.get("cmd").as_string() : "";
      if (cmd == "audio.devices") {
        server.send(id, devices_json().dump());
        return;
      }
      if (cmd == "audio.apply") {
        apply_config(AppConfig::from_json(m.get("config")));
        return;
      }
      if (cmd == "editor.view") {
        // Ver la ventana del plugin en el navegador: se abre en la Mac y se transmite.
        const int st = m.get("strip").as_int(-1), sl = m.get("slot").as_int(-1);
        const bool on = m.get("on").as_bool(true);
        std::string reply, warning;
        host::run_on_main([&] {
          auto p = mix.processor(st, sl);
          if (!p) {
            reply = "el slot está vacío";
            return;
          }
          std::string e;
          if (on) {
            bool changed = false;
            const std::string r = api.handle(
                "{\"cmd\":\"slot.editor\",\"strip\":" + std::to_string(st) + ",\"slot\":" + std::to_string(sl) + "}",
                changed);
            if (!r.empty()) {
              reply = Json::parse(r, m, e) ? m.get("message").as_string() : r;
              return;
            }
            if (!host::start_editor_stream(p.get(), m.get("fps").as_int(15), m.get("max_width").as_int(1280),
                                           0.6f, e)) {
              reply = e;
              return;
            }
            warning = e;  // por ejemplo, falta el permiso de grabación de pantalla
          }
          std::lock_guard<std::mutex> lk(views_mu);
          if (on) views[id] = {st, sl};
          else views.erase(id);
          bool still = false;
          for (const auto& [c, v] : views) still |= v.first == st && v.second == sl;
          if (!still) host::stop_editor_stream(p.get());
        });
        if (!reply.empty()) {
          Json j = Json::object();
          j["type"] = "error";
          j["message"] = reply;
          server.send(id, j.dump());
        }
        if (!warning.empty()) {
          Json j = Json::object();
          j["type"] = "error";
          j["message"] = warning;
          server.send(id, j.dump());
        }
        if (on && reply.empty()) server.broadcast(api.state_message());
        return;
      }
      if (cmd == "feedback.view") {
        std::lock_guard<std::mutex> lk(views_mu);
        if (m.get("on").as_bool(true)) fb_views[id] = m.get("strip").as_int(-1);
        else fb_views.erase(id);
        return;
      }
      if (cmd == "latency.scan" || cmd == "latency.cancel") {
        if (cmd == "latency.cancel") {
          lat_cancel = true;
          return;
        }
        if (lat_running.exchange(true)) return;  // ya está midiendo
        if (lat_thread.joinable()) lat_thread.join();
        lat_cancel = false;
        lat_done = 0;
        lat_total = 0;
        lat_thread = std::thread([&, demo_plugins] {
          LatencyScanOptions lo;
          lo.self_exe = self_exe;
          lo.sample_rate = rate;
          lo.max_frames = mix_block;
          lo.cancel = &lat_cancel;
          lo.progress = [&](int d, int t) {
            lat_done = d;
            lat_total = t;
          };
          const auto entries = mix.catalog();
          Json res = measure_latencies(entries, lo, [&](const mixer::CatalogEntry& e, Json& r) {
            // Los propios y los de demostración se miden acá mismo (no cargan nada externo).
            if (e.id.rfind("builtin:", 0) != 0 && e.id.rfind("demo:", 0) != 0) return false;
            std::string err;
            std::unique_ptr<host::Processor> p = demo_plugins ? demo::create_demo(e.id) : nullptr;
            if (!p) p = mixer::default_factory(e, 1, err);
            r = Json::object();
            if (p && p->prepare(rate, mix_block, 1, err)) r["samples"] = int(p->latency_samples());
            else r["error"] = err.empty() ? "no se pudo cargar" : err;
            return true;
          });
          Json data = Json::object();
          data["sample_rate"] = rate;
          data["measured_at"] = double(std::time(nullptr));
          data["complete"] = !lat_cancel.load();
          data["plugins"] = res;
          save_latencies(default_latency_path(), data);
          api.set_plugin_latencies(data);
          lat_running = false;
          Json j = Json::object();
          j["type"] = "latency_progress";
          j["running"] = false;
          j["done"] = lat_done.load();
          j["total"] = lat_total.load();
          server.broadcast(j.dump());
          server.broadcast(api.catalog_message());
        });
        return;
      }
      if (cmd == "editor.input") {
        host::EditorInput in;
        in.type = m.get("type").as_string();
        in.x = m.get("x").as_number();
        in.y = m.get("y").as_number();
        in.dx = m.get("dx").as_number();
        in.dy = m.get("dy").as_number();
        in.button = m.get("button").as_int(0);
        in.clicks = m.get("clicks").as_int(1);
        in.key = m.get("key").as_string();
        in.keycode = uint16_t(m.get("keycode").as_int(0));
        in.shift = m.get("shift").as_bool();
        in.alt = m.get("alt").as_bool();
        in.ctrl = m.get("ctrl").as_bool();
        in.meta = m.get("meta").as_bool();
        const int st = m.get("strip").as_int(-1), sl = m.get("slot").as_int(-1);
        host::run_on_main([&] {
          if (auto p = mix.processor(st, sl)) host::send_editor_input(p.get(), in);
        });
        return;
      }
      bool changed = false;
      std::string reply;
      host::run_on_main([&] { reply = api.handle(text, changed); });
      if (!reply.empty()) server.send(id, reply);
      if (changed) server.broadcast(api.state_message());
    };
    cb.on_close = [&](control::WsServer::ClientId id) {
      {
        std::lock_guard<std::mutex> lk(views_mu);
        fb_views.erase(id);
      }
      host::run_on_main([&] {
        std::lock_guard<std::mutex> lk(views_mu);
        const auto it = views.find(id);
        if (it == views.end()) return;
        const auto v = it->second;
        views.erase(it);
        bool still = false;
        for (const auto& [c, w] : views) still |= w == v;
        if (!still)
          if (auto p = mix.processor(v.first, v.second)) host::stop_editor_stream(p.get());
      });
    };
    cb.on_tick = [&]() {
      // Cuadros de las ventanas que alguien está mirando en el navegador.
      std::map<control::WsServer::ClientId, std::pair<int, int>> v;
      std::map<control::WsServer::ClientId, int> fv;
      {
        std::lock_guard<std::mutex> lk(views_mu);
        v = views;
        fv = fb_views;
      }
      if (!v.empty()) {
        std::map<std::pair<int, int>, host::EditorFrame> frames;
        host::run_on_main([&] {
          for (const auto& [c, k] : v) {
            if (frames.count(k)) continue;
            host::EditorFrame f;
            if (auto p = mix.processor(k.first, k.second); p && host::take_editor_frame(p.get(), f)) frames[k] = std::move(f);
          }
        });
        for (const auto& [c, k] : v) {
          const auto it = frames.find(k);
          if (it == frames.end()) continue;
          std::string msg;
          msg += char(k.first);
          msg += char(k.second);
          msg += char((it->second.width >> 8) & 0xFF);
          msg += char(it->second.width & 0xFF);
          msg += char((it->second.height >> 8) & 0xFF);
          msg += char(it->second.height & 0xFF);
          msg += it->second.jpeg;
          server.send_binary(c, msg);
        }
      }
      std::map<int, std::string> fb_msgs;  // un análisis por canal, aunque lo miren varios
      for (const auto& [c, strip] : fv) {
        auto& msg = fb_msgs[strip];
        if (msg.empty()) msg = api.feedback_message(strip);
        server.send(c, msg);
      }
      if (server.client_count() == 0) {
        api.meters_message();  // igual se leen para que la carga no se acumule
        return;
      }
      server.broadcast(api.meters_message());
      if (++status_tick % 20 == 0) {
        server.broadcast(status_message());
        if (lat_running) {
          Json j = Json::object();
          j["type"] = "latency_progress";
          j["running"] = true;
          j["done"] = lat_done.load();
          j["total"] = lat_total.load();
          server.broadcast(j.dump());
        }
      }
    };
    std::string err;
    if (!server.start(http_bind, uint16_t(conf.http_port), cb, 50, err)) {
      std::fprintf(stderr,
                   "Control web: %s\n"
                   "  ¿Quedó otro aes67-dsp abierto? Cerralo, o usá otro puerto con --http-port 8081.\n",
                   err.c_str());
      // Cerrar ordenado el audio antes de salir.
      stop_audio();
      return 1;
    }
    std::printf("Control web: http://localhost:%u (desde otro equipo, con la IP de esta Mac)\n",
                server.port());
  }
  std::fflush(stdout);

  std::fflush(stdout);

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  const auto start = std::chrono::steady_clock::now();

  // Ventanas de la app (DSP Server / DSP Local).
  std::string local_ip = "localhost";
  for (const auto& i : list_ifaces()) {
    local_ip = i.ip;
    break;
  }
  UiHooks hooks;
  hooks.edition = edition;
  hooks.url = "http://" + local_ip + ":" + std::to_string(server.port());
  hooks.config = [&] { return conf; };
  hooks.devices = devices_json;
  hooks.apply = apply_config;
  hooks.quit = [] { g_stop = 1; };
  hooks.status = [&]() -> std::string {
    if (!start_error.empty()) return "Sin audio: " + start_error;
    if (mode == "demo") return "Modo demo: sin placa ni red.";
    if (mode == "coreaudio") {
      const auto s = ca.stats();
      char b[256];
      std::snprintf(b, sizeof b, "%s · %.0f kHz · buffer %u · ida y vuelta ~%.1f ms · cortes %llu",
                    s.device.c_str(), s.rate / 1000.0, s.buffer, s.round_trip_ms(),
                    (unsigned long long)s.overloads);
      return b;
    }
    const auto s = eng.stats();
    const bool locked = s.ptp.state == ptp::Slave::State::Locked;
    char b[256];
    std::snprintf(b, sizeof b, "AES67 en %s · PTP %s · jitter %.1f us", cfg.iface.c_str(),
                  locked ? "enganchado" : "buscando reloj", s.ptp.sigma_ns / 1e3);
    return b;
  };
  const bool app_windows = edition != Edition::Cli && gui && app_ui_supported();

  // En macOS el hilo principal atiende las ventanas de los plugins y los comandos.
  host::run_main_loop([&]() -> bool {
    if (g_stop) return false;
    if (app_windows) refresh_app_ui();
    api.flush_save();
    const double t =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (mode == "aes67" && eng_running) {
      const auto s = eng.stats();
      const char* state = s.ptp.state == ptp::Slave::State::Locked
                              ? "ENGANCHADO"
                              : (s.ptp.state == ptp::Slave::State::Uncalibrated ? "CALIBRANDO"
                                                                                 : "BUSCANDO");
      std::printf("[%6.0fs] PTP %-10s jitter %5.1f us | audio: ticks %llu, tarde %llu (máx %.0f us)%s"
                  " | tx %llu paq\n",
                  t, state, s.ptp.sigma_ns / 1e3, (unsigned long long)s.ticks,
                  (unsigned long long)s.late_wakeups, s.max_wake_late_us,
                  s.realtime ? "" : " [sin tiempo real]", (unsigned long long)s.tx_packets);
      for (const auto& r : s.rx) {
        std::printf("          rx \"%s\": %llu paq, faltan %llu muestras, tarde %llu, margen %.2f ms\n",
                    r.name.c_str(), (unsigned long long)r.packets,
                    (unsigned long long)r.missing_frames, (unsigned long long)r.late_packets,
                    r.margin_frames / 48.0);
      }
      std::fflush(stdout);
    }
    if (duration_s > 0 && t >= duration_s) return false;
    return true;
  }, gui, [&] { if (app_windows) start_app_ui(hooks); }, app_windows);
  if (app_windows) stop_app_ui();
  lat_cancel = true;
  if (lat_thread.joinable()) lat_thread.join();
  server.stop();
  stop_audio();
  midi.close();
  {
    std::string e;
    api.save_file(e);
  }

  if (g_restart) {
    // Reinicio con la configuración nueva: mismo programa, sin los flags de audio viejos.
    std::vector<std::string> args{argv[0]};
    for (int i = 1; i < argc; ++i) {
      bool takes = false;
      if (is_audio_flag(argv[i], takes)) {
        if (takes) ++i;
        continue;
      }
      args.push_back(argv[i]);
    }
    args.push_back("--config");
    args.push_back(config_path);
    std::vector<char*> cargs;
    for (auto& s : args) cargs.push_back(s.data());
    cargs.push_back(nullptr);
    const std::string self = host::self_executable_path(argv[0]);
    std::fflush(nullptr);
    execv(self.c_str(), cargs.data());
    std::fprintf(stderr, "No pude reiniciar (%s); abrilo de nuevo.\n", std::strerror(errno));
    return 1;
  }
  return 0;
}

}  // namespace dspaes::app
