// aes67-sapls: lista los flujos AES67 anunciados por SAP en la red.
//   ./aes67-sapls --iface en0 [--seconds 35] [--sdp]

#include <cstdio>
#include <cstdlib>
#include <string>

#include "engine/discovery.hpp"

int main(int argc, char** argv) {
  std::string iface_name;
  double seconds = 35;
  bool show_sdp = false, loop = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--iface" && i + 1 < argc) iface_name = argv[++i];
    else if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
    else if (a == "--sdp") show_sdp = true;
    else if (a == "--multicast-loop") loop = true;
    else {
      std::fprintf(stderr, "uso: aes67-sapls --iface <en0> [--seconds 35] [--sdp] [--multicast-loop]\n");
      return 2;
    }
  }
  if (iface_name.empty()) {
    std::fprintf(stderr, "falta --iface\n");
    return 2;
  }
  const auto iface = dspaes::net::lookup_interface(iface_name);
  if (!iface) {
    std::fprintf(stderr, "No encuentro una IPv4 en %s\n", iface_name.c_str());
    return 1;
  }
  std::printf("Escuchando anuncios SAP en %s durante %.0f s...\n", iface_name.c_str(), seconds);
  std::string err;
  const auto streams = dspaes::engine::discover_streams(*iface, seconds, loop, err);
  if (!err.empty()) {
    std::fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }
  if (streams.empty()) {
    std::printf("No se vio ningún flujo. ¿Está activo AES67 y hay flujos multicast AES67 creados?\n");
    return 0;
  }
  for (const auto& s : streams) {
    const auto& d = s.desc;
    std::printf("\"%s\"  %s:%u  %d canales L%d/%u  ptime %.3f ms  PTP %s dominio %d  (de %s)\n",
                d.name.c_str(), d.group_ip.c_str(), d.port, d.channels, d.bits, d.sample_rate,
                d.ptime_us / 1000.0, d.ptp_gmid.c_str(), d.ptp_domain, s.announcer_ip.c_str());
    if (show_sdp) std::printf("%s\n", s.sdp.c_str());
  }
  return 0;
}
