// Direcciones IPv4 de esta máquina, para mostrar dónde conectarse al control web.
#pragma once

#include <string>
#include <vector>

namespace dspaes::app {

struct NetIface {
  std::string name, ip;
  bool point_to_point = false;  // túneles de VPN
};

// Interfaces activas con IPv4, sin loopback.
std::vector<NetIface> list_ifaces();

// Las que sirven para entrar desde otro equipo, la más probable primero: sin túneles, y al final
// las 169.254.x.x (red sin DHCP: solo sirven si el otro equipo está igual).
std::vector<NetIface> reachable_ifaces(std::vector<NetIface> all);

}  // namespace dspaes::app
