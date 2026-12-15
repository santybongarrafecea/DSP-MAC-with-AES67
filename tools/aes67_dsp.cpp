// aes67-dsp: el host DSP sin plugins todavía. Recibe flujos AES67, los pasa (con ganancia)
// a sus salidas y las envía como flujos AES67 propios. Sirve para medir el sistema completo.
//
//   ./aes67-dsp --iface en0 --rx "CL5 1-8" --rx "CL5 9-16" [--link-offset-ms 2.5]
//   ./aes67-dsp --iface en0 --tone 1000            (genera un tono en las 16 salidas)

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "engine/aes67_engine.hpp"
#include "engine/discovery.hpp"
#include "host/rack.hpp"

using namespace dspaes;

namespace {
volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

void usage() {
  std::fprintf(stderr,
               "uso: aes67-dsp --iface <en0> [--rx <nombre>]... [--rx-sdp <archivo>]...\n"
               "               [--tx-name MacDSP] [--tx-flows 2] [--tx-group 239.69.10.101]\n"
               "               [--link-offset-ms 2.5] [--gain-db 0] [--tone <Hz>]\n"
               "               [--discover-seconds 35] [--duration <s>] [--multicast-loop]\n"
               "               [--rack rack.txt] [--no-latency-comp]\n");
}

double to_db(float x) { return x > 0 ? 20.0 * std::log10(double(x)) : -120.0; }
}  // namespace

int main(int argc, char** argv) {
  engine::EngineConfig cfg;
  std::vector<std::string> rx_names, rx_sdp_files;
  std::string rack_path;
  bool latency_comp = true;
  double link_ms = 2.5, gain_db = 0, tone_hz = 0, discover_s = 35, duration_s = 0;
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
    else if (a == "--gain-db") gain_db = std::atof(val().c_str());
    else if (a == "--tone") tone_hz = std::atof(val().c_str());
    else if (a == "--discover-seconds") discover_s = std::atof(val().c_str());
    else if (a == "--duration") duration_s = std::atof(val().c_str());
    else if (a == "--multicast-loop") cfg.multicast_loop = true;
    else if (a == "--rack") rack_path = val();
    else if (a == "--no-latency-comp") latency_comp = false;
    else {
      usage();
      return 2;
    }
  }
  if (cfg.iface.empty()) {
    usage();
    return 2;
  }
  cfg.link_offset_frames = uint32_t(std::lround(link_ms * 48.0));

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
  if (!rx_names.empty()) {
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

  // Rack de plugins (se arma antes de arrancar el audio: cargar plugins puede tardar).
  auto rack = std::make_shared<host::Rack>();
  if (!rack_path.empty()) {
    std::ifstream f(rack_path);
    if (!f) {
      std::fprintf(stderr, "No pude abrir %s\n", rack_path.c_str());
      return 1;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    std::vector<host::StripSpec> specs;
    std::string err;
    if (!host::parse_rack(ss.str(), specs, err) ||
        !rack->build(specs, cfg.tx_flows * cfg.tx_channels_per_flow, 48000.0, 48, latency_comp,
                     err)) {
      std::fprintf(stderr, "Rack: %s\n", err.c_str());
      return 1;
    }
    for (const auto& s : rack->strips()) {
      std::printf("Canales %d-%d:", s.first + 1, s.first + s.count);
      for (const auto& p : s.chain) std::printf(" [%s]", p->name().c_str());
      std::printf("  latencia %.2f ms\n", s.latency / 48.0);
    }
    if (rack->total_latency() > 0) {
      std::printf("Los plugins suman %.2f ms%s\n", rack->total_latency() / 48.0,
                  latency_comp ? " (todos los canales alineados a esa latencia)" : "");
    }
  }

  // Medidores de pico por canal de entrada.
  const size_t max_in = 64;
  auto peaks = std::make_shared<std::vector<std::atomic<float>>>(max_in);
  const float gain = float(std::pow(10.0, gain_db / 20.0));
  const double tone_inc = 2.0 * M_PI * tone_hz / 48000.0;

  engine::ProcessFn process = [peaks, gain, tone_hz, tone_inc, rack](
                                  const float* const* in, int in_ch, float* const* out, int out_ch,
                                  uint32_t frames, uint64_t sample_time) {
    for (int c = 0; c < in_ch && size_t(c) < peaks->size(); ++c) {
      float pk = (*peaks)[size_t(c)].load(std::memory_order_relaxed);
      for (uint32_t i = 0; i < frames; ++i) pk = std::max(pk, std::fabs(in[c][i]));
      (*peaks)[size_t(c)].store(pk, std::memory_order_relaxed);
    }
    if (tone_hz > 0) {
      // Fase calculada desde el tiempo PTP: todas las salidas y equipos quedan en fase.
      for (uint32_t i = 0; i < frames; ++i) {
        const double ph = std::fmod(double(sample_time + i) * tone_inc, 2.0 * M_PI);
        const float v = 0.25f * float(std::sin(ph));  // -12 dBFS
        for (int c = 0; c < out_ch; ++c) out[c][i] = v;
      }
    } else {
      const int n = std::min(in_ch, out_ch);
      for (int c = 0; c < n; ++c) {
        for (uint32_t i = 0; i < frames; ++i) out[c][i] = in[c][i] * gain;
      }
    }
    rack->process(out, out_ch, frames);
  };

  engine::Aes67Engine eng;
  std::string err;
  if (!eng.start(cfg, process, err)) {
    std::fprintf(stderr, "No pude arrancar el motor: %s\n", err.c_str());
    return 1;
  }
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  std::printf("Salidas AES67 (aparecen en Dante Controller cuando hay reloj PTP):\n");
  for (const auto& d : eng.tx_streams()) {
    std::printf("  \"%s\" en %s:%u, %d canales\n", d.name.c_str(), d.group_ip.c_str(), d.port,
                d.channels);
  }
  std::printf("Latencia del sistema estimada: %.2f ms (buffer %.2f ms + bloque 1 ms + Dante 2 ms)\n",
              link_ms + 1.0 + 2.0, link_ms);
  if (rack->total_latency() > 0) {
    std::printf("Con plugins: %.2f ms\n", link_ms + 3.0 + rack->total_latency() / 48.0);
  }

  const auto start = std::chrono::steady_clock::now();
  while (!g_stop) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const auto s = eng.stats();
    const double t =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const char* state = s.ptp.state == ptp::Slave::State::Locked
                            ? "ENGANCHADO"
                            : (s.ptp.state == ptp::Slave::State::Uncalibrated ? "CALIBRANDO"
                                                                               : "BUSCANDO");
    std::printf("[%6.0fs] PTP %-10s jitter %5.1f us | audio: ticks %llu, tarde %llu (máx %.0f us)%s"
                " | tx %llu paq\n",
                t, state, s.ptp.sigma_ns / 1e3, (unsigned long long)s.ticks,
                (unsigned long long)s.late_wakeups, s.max_wake_late_us,
                s.realtime ? "" : " [sin tiempo real]", (unsigned long long)s.tx_packets);
    size_t ch = 0;
    for (size_t i = 0; i < s.rx.size(); ++i) {
      const auto& r = s.rx[i];
      const int nch = cfg.rx[i].channels;
      std::printf("          rx \"%s\": %llu paq, faltan %llu muestras, tarde %llu, margen %.2f ms,"
                  " pico ch1 %.1f dBFS\n",
                  r.name.c_str(), (unsigned long long)r.packets,
                  (unsigned long long)r.missing_frames, (unsigned long long)r.late_packets,
                  r.margin_frames / 48.0,
                  ch < max_in ? to_db((*peaks)[ch].exchange(0.0f)) : -120.0);
      for (int c = 1; c < nch && ch + size_t(c) < max_in; ++c) (*peaks)[ch + size_t(c)].store(0.0f);
      ch += size_t(nch);
    }
    std::fflush(stdout);
    if (duration_s > 0 && t >= duration_s) break;
  }
  eng.stop();
  return 0;
}
