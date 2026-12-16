// aes67-dsp: el host DSP. Recibe flujos AES67, los procesa con el mixer de plugins y
// envía las salidas como flujos AES67 propios. Se controla desde el navegador.
//
//   ./aes67-dsp --iface en0 --rx "CL5 1-8" --rx "CL5 9-16"     (UI en http://<ip>:8080)
//   ./aes67-dsp --demo                                          (sin red ni consola)
//   ./aes67-dsp --iface en0 --tone 1000                         (tono en las 16 entradas)

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "control/mixer_api.hpp"
#include "control/web_assets.hpp"
#include "control/ws_server.hpp"
#include "demo_plugins.hpp"
#include "engine/aes67_engine.hpp"
#include "engine/discovery.hpp"
#include "host/editor.hpp"
#include "host/plugin_scanner.hpp"
#include "mixer/mixer.hpp"
#include "net/local_clock.hpp"

using namespace dspaes;
namespace dspaes { const char* build_version(); }
using util::Json;

namespace {
volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

void usage() {
  std::fprintf(stderr,
               "uso: aes67-dsp --iface <en0> [--rx <nombre>]... [--rx-sdp <archivo>]...\n"
               "               [--tx-name MacDSP] [--tx-flows 2] [--tx-group 239.69.10.101]\n"
               "               [--link-offset-ms 2.5] [--tone <Hz>]\n"
               "               [--discover-seconds 35] [--duration <s>] [--multicast-loop]\n"
               "               [--http-port 8080] [--http-bind 0.0.0.0] [--state mixer.json]\n"
               "               [--demo-plugins] [--vst3-path <carpeta>]... [--no-plugin-scan]\n"
               "               [--rescan-plugins] [--scan-timeout 20] [--plugin-cache <archivo>]\n"
               "               [--no-gui]\n"
               "       aes67-dsp --demo [--http-port 8080] [--state mixer.json]\n");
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
}  // namespace

int main(int argc, char** argv) {
  // Modo escáner: el programa se relanza a sí mismo para cargar cada plugin aparte.
  int child_code = 0;
  if (host::run_scan_child_if_requested(argc, argv, &child_code)) return child_code;

  engine::EngineConfig cfg;
  std::vector<std::string> rx_names, rx_sdp_files;
  std::string state_file, http_bind = "0.0.0.0";
  int http_port = 8080;
  bool demo = false, demo_plugins = false, plugin_scan = true, rescan = false, gui = true;
  double scan_timeout = 20;
  std::string scan_cache = host::default_scan_cache_path();
  std::vector<std::string> vst3_paths;
  double link_ms = 2.5, tone_hz = 0, discover_s = 35, duration_s = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--iface") cfg.iface = val();
    else if (a == "--rx") rx_names.push_back(val());
    else if (a == "--rx-sdp") rx_sdp_files.push_back(val());
    else if (a == "--tx-name") cfg.tx_name = val();
    else if (a == "--tx-flows") cfg.tx_flows = std::atoi(val().c_str());
    else if (a == "--tx-group") cfg.tx_group_base = val();
    else if (a == "--link-offset-ms") link_ms = std::atof(val().c_str());
    else if (a == "--tone") tone_hz = std::atof(val().c_str());
    else if (a == "--discover-seconds") discover_s = std::atof(val().c_str());
    else if (a == "--duration") duration_s = std::atof(val().c_str());
    else if (a == "--multicast-loop") cfg.multicast_loop = true;
    else if (a == "--http-port") http_port = std::atoi(val().c_str());
    else if (a == "--http-bind") http_bind = val();
    else if (a == "--state") state_file = val();
    else if (a == "--demo") demo = demo_plugins = true;
    else if (a == "--demo-plugins") demo_plugins = true;
    else if (a == "--vst3-path") vst3_paths.push_back(val());
    else if (a == "--no-plugin-scan") plugin_scan = false;
    else if (a == "--rescan-plugins") rescan = true;
    else if (a == "--no-gui") gui = false;
    else if (a == "--scan-timeout") scan_timeout = std::atof(val().c_str());
    else if (a == "--plugin-cache") scan_cache = val();
    else {
      usage();
      return 2;
    }
  }
  std::printf("aes67-dsp versión %s\n", build_version());
  if (cfg.iface.empty() && !demo) {
    usage();
    return 2;
  }
  cfg.link_offset_frames = uint32_t(std::lround(link_ms * 48.0));

  // ---- Flujos de entrada ----
  for (const auto& path : rx_sdp_files) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    const auto d = aes67::parse_sdp(ss.str());
    if (!d) {
      std::fprintf(stderr, "No pude leer el SDP de %s\n", path.c_str());
      return 1;
    }
    cfg.rx.push_back(*d);
  }
  if (!rx_names.empty() && !demo) {
    const auto iface = net::lookup_interface(cfg.iface);
    if (!iface) {
      std::fprintf(stderr, "No encuentro una IPv4 en %s\n", cfg.iface.c_str());
      return 1;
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
        return 1;
      }
      std::printf("Recibo \"%s\" (%s, %d canales)\n", match->desc.name.c_str(),
                  match->desc.group_ip.c_str(), match->desc.channels);
      cfg.rx.push_back(match->desc);
    }
  }

  // ---- Mixer ----
  const int strips = cfg.tx_flows * cfg.tx_channels_per_flow;
  std::vector<std::string> input_labels;
  if (demo || tone_hz > 0) {
    for (int c = 0; c < strips; ++c) {
      input_labels.push_back((demo ? "Demo " : "Tono ") + std::to_string(c + 1));
    }
  } else {
    for (const auto& r : cfg.rx) {
      for (int c = 0; c < r.channels; ++c) input_labels.push_back(r.name + " · " + std::to_string(c + 1));
    }
  }
  const int inputs = int(input_labels.size());
  mixer::Mixer mix(strips, inputs, 48000.0, 64);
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
  api.set_failed_plugins(failed_plugins);
  Json info = Json::object();
  info["block"] = 48;
  info["demo"] = demo;
  info["editor"] = host::editor_supported() && gui;
  info["version"] = build_version();
  api.set_info(info);
  api.set_state_file(state_file);
  {
    std::string err;
    if (!api.load_file(err)) std::fprintf(stderr, "Estado: %s (sigo con lo que se pudo cargar)\n", err.c_str());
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

  engine::Aes67Engine eng;
  std::thread demo_thread;
  std::atomic<bool> demo_run{true};
  if (demo) {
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
  } else {
    std::string err;
    if (!eng.start(cfg, process, err)) {
      std::fprintf(stderr, "No pude arrancar el motor: %s\n", err.c_str());
      return 1;
    }
    std::printf("Salidas AES67 (aparecen en Dante Controller cuando hay reloj PTP):\n");
    for (const auto& d : eng.tx_streams()) {
      std::printf("  \"%s\" en %s:%u, %d canales\n", d.name.c_str(), d.group_ip.c_str(), d.port,
                  d.channels);
    }
    std::printf("Latencia del sistema estimada: %.2f ms (buffer %.2f ms + bloque 1 ms + Dante 2 ms)\n",
                link_ms + 1.0 + 2.0, link_ms);
  }

  // ---- Control web ----
  control::WsServer server;
  std::mutex views_mu;
  std::map<control::WsServer::ClientId, std::pair<int, int>> views;  // quién mira qué ventana
  // Cuando el usuario cierra la ventana de un plugin en la Mac: guardar lo que cambió en ella.
  host::set_editor_closed_callback([&] {
    std::string e;
    api.save_file(e);
    server.broadcast(api.state_message());
  });
  std::atomic<int> status_tick{0};
  auto status_message = [&]() {
    Json j = Json::object();
    j["type"] = "status";
    if (demo) {
      j["ok"] = true;
      j["label"] = "DEMO";
      j["detail"] = "Modo demo: sin red ni consola";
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
  if (http_port > 0) {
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
      {
        std::lock_guard<std::mutex> lk(views_mu);
        v = views;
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
      if (server.client_count() == 0) {
        api.meters_message();  // igual se leen para que la carga no se acumule
        return;
      }
      server.broadcast(api.meters_message());
      if (++status_tick % 20 == 0) server.broadcast(status_message());
    };
    std::string err;
    if (!server.start(http_bind, uint16_t(http_port), cb, 50, err)) {
      std::fprintf(stderr,
                   "Control web: %s\n"
                   "  ¿Quedó otro aes67-dsp abierto? Cerralo, o usá otro puerto con --http-port 8081.\n",
                   err.c_str());
      // Cerrar ordenado el audio antes de salir.
      if (demo) {
        demo_run = false;
        demo_thread.join();
      } else {
        eng.stop();
      }
      return 1;
    }
    std::printf("Control web: http://localhost:%u (desde otro equipo, con la IP de esta Mac)\n",
                server.port());
  }
  std::fflush(stdout);

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  const auto start = std::chrono::steady_clock::now();
  // En macOS el hilo principal atiende las ventanas de los plugins y los comandos.
  host::run_main_loop([&]() -> bool {
    if (g_stop) return false;
    const double t =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!demo) {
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
  }, gui);
  server.stop();
  if (demo) {
    demo_run = false;
    demo_thread.join();
  } else {
    eng.stop();
  }
  return 0;
}
