// ptpmon: se engancha al master PTPv2 de la red (por ejemplo una Yamaha CL5 en modo AES67)
// y muestra cada segundo qué tan bien sigue la Mac a ese reloj.
//
//   ./ptpmon --iface en0 [--domain 0] [--csv salida.csv] [--duration 600]

#include <poll.h>

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <array>

#include "net/local_clock.hpp"
#include "net/ptp_sockets.hpp"
#include "ptp/slave.hpp"

using namespace dspaes;

namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

const char* state_name(ptp::Slave::State s) {
  switch (s) {
    case ptp::Slave::State::Listening: return "BUSCANDO";
    case ptp::Slave::State::Uncalibrated: return "CALIBRANDO";
    case ptp::Slave::State::Locked: return "ENGANCHADO";
  }
  return "?";
}

void usage() {
  std::fprintf(stderr,
               "uso: ptpmon --iface <en0> [--domain 0] [--csv archivo.csv] [--duration segundos]\n"
               "             [--multicast-loop]\n");
}

}  // namespace

int main(int argc, char** argv) {
  std::string iface_name, csv_path;
  int domain = 0;
  double duration_s = 0;
  bool multicast_loop = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    const char* v = nullptr;
    if (a == "--iface" && (v = next())) iface_name = v;
    else if (a == "--domain" && (v = next())) domain = std::atoi(v);
    else if (a == "--csv" && (v = next())) csv_path = v;
    else if (a == "--duration" && (v = next())) duration_s = std::atof(v);
    else if (a == "--multicast-loop") multicast_loop = true;  // pruebas con master en la misma máquina
    else {
      usage();
      return 2;
    }
  }
  if (iface_name.empty()) {
    usage();
    return 2;
  }

  const auto iface = net::lookup_interface(iface_name);
  if (!iface) {
    std::fprintf(stderr, "No encuentro una IPv4 en la interfaz %s\n", iface_name.c_str());
    return 1;
  }

  ptp::Slave::Config cfg;
  cfg.domain = static_cast<uint8_t>(domain);
  const bool mac_ok = iface->mac && *iface->mac != std::array<uint8_t, 6>{};
  if (mac_ok) {
    cfg.self.clock = ptp::ClockIdentity::from_mac(*iface->mac);
  } else {
    std::random_device rd;
    for (auto& b : cfg.self.clock.bytes) b = static_cast<uint8_t>(rd());
  }
  cfg.self.port = 1;
  ptp::Slave slave(cfg);

  net::PtpSockets sockets;
  std::string err;
  if (!sockets.open(*iface, multicast_loop, err)) {
    std::fprintf(stderr, "No pude abrir los sockets PTP: %s\n", err.c_str());
    std::fprintf(stderr, "¿Hay otro programa usando los puertos 319/320?\n");
    return 1;
  }

  FILE* csv = nullptr;
  if (!csv_path.empty()) {
    csv = std::fopen(csv_path.c_str(), "w");
    if (csv) std::fprintf(csv, "t_s,state,residual_us,sigma_us,delay_us,rate_ppm,outliers\n");
  }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  std::printf("ptpmon en %s, identidad %s, dominio %d\n", iface_name.c_str(),
              cfg.self.str().c_str(), domain);
  bool warned_no_kernel_ts = false;

  const int64_t start = net::local_now_ns();
  int64_t next_report = start + 1000000000LL;
  uint8_t buf[1500];

  while (!g_stop) {
    pollfd fds[2] = {{sockets.event_fd(), POLLIN, 0}, {sockets.general_fd(), POLLIN, 0}};
    ::poll(fds, 2, 50);

    if (fds[0].revents & POLLIN) {
      while (auto p = sockets.receive(sockets.event_fd(), buf, sizeof buf)) {
        if (!p->kernel_timestamp && !warned_no_kernel_ts) {
          std::fprintf(stderr, "Aviso: el sistema no entregó timestamp de recepción; uso el reloj.\n");
          warned_no_kernel_ts = true;
        }
        if (auto req = slave.on_event(buf, p->length, p->rx_local_ns)) {
          const int64_t t3 = net::local_now_ns();
          if (sockets.send_event(req->data(), req->size())) slave.delay_req_sent(t3);
        }
      }
    }
    if (fds[1].revents & POLLIN) {
      while (auto p = sockets.receive(sockets.general_fd(), buf, sizeof buf)) {
        slave.on_general(buf, p->length, p->rx_local_ns);
      }
    }

    const int64_t now = net::local_now_ns();
    slave.tick(now);
    if (now >= next_report) {
      next_report += 1000000000LL;
      const auto s = slave.status();
      const double t = (now - start) / 1e9;
      std::printf("[%7.1fs] %-10s master=%s  error=%8.1f us  jitter=%7.1f us  delay=%7.1f us  "
                  "deriva=%+7.2f ppm  outliers=%llu\n",
                  t, state_name(s.state), s.master ? s.master->str().c_str() : "-",
                  s.last_residual_ns / 1e3, s.samples ? s.sigma_ns / 1e3 : 0.0,
                  s.path_delay_ns / 1e3, s.rate_ppm, static_cast<unsigned long long>(s.outliers));
      std::fflush(stdout);
      if (csv) {
        std::fprintf(csv, "%.1f,%s,%.2f,%.2f,%.2f,%.4f,%llu\n", t, state_name(s.state),
                     s.last_residual_ns / 1e3, s.samples ? s.sigma_ns / 1e3 : 0.0,
                     s.path_delay_ns / 1e3, s.rate_ppm, static_cast<unsigned long long>(s.outliers));
        std::fflush(csv);
      }
      if (duration_s > 0 && t >= duration_s) break;
    }
  }
  if (csv) std::fclose(csv);
  return 0;
}
