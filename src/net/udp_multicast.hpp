// Socket UDP multicast genérico (RTP y SAP).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "net/ptp_sockets.hpp"

namespace dspaes::net {

class UdpMulticast {
 public:
  UdpMulticast() = default;
  ~UdpMulticast();
  UdpMulticast(const UdpMulticast&) = delete;
  UdpMulticast& operator=(const UdpMulticast&) = delete;

  // Recibir: se une al grupo y se enlaza a grupo:puerto (filtra otros grupos del mismo puerto).
  bool open_receiver(const InterfaceInfo& iface, const std::string& group, uint16_t port,
                     bool loop, std::string& error);
  // Enviar: socket sin enlazar, con interfaz, TTL y DSCP configurados.
  bool open_sender(const InterfaceInfo& iface, const std::string& group, uint16_t port,
                   uint8_t ttl, int dscp, bool loop, std::string& error);

  int fd() const { return fd_; }
  // Recepción sin bloquear. Devuelve bytes leídos o -1 si no hay nada.
  long receive(uint8_t* buf, size_t cap, uint32_t* source_be = nullptr);
  bool send(const uint8_t* data, size_t len);

 private:
  int fd_ = -1;
  uint32_t dst_be_ = 0;
  uint16_t port_ = 0;
};

uint32_t parse_ipv4(const std::string& s);  // orden de red; 0 si es inválida
std::string format_ipv4(uint32_t be);

}  // namespace dspaes::net
