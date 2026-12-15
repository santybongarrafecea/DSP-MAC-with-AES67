// Escucha anuncios SAP para descubrir flujos AES67 en la red (por ejemplo los de la CL5).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "aes67/sdp.hpp"
#include "net/ptp_sockets.hpp"

namespace dspaes::engine {

struct DiscoveredStream {
  aes67::StreamDesc desc;
  std::string sdp;
  std::string announcer_ip;
};

// Escucha hasta `seconds` y devuelve los flujos vistos (sin los borrados).
// Si `done` devuelve true con lo visto hasta el momento, termina antes.
std::vector<DiscoveredStream> discover_streams(
    const net::InterfaceInfo& iface, double seconds, bool multicast_loop, std::string& error,
    const std::function<bool(const std::vector<DiscoveredStream>&)>& done = {});

}  // namespace dspaes::engine
