// Sockets UDP multicast para PTP (puertos 319 y 320) con timestamp de recepción por software.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace dspaes::net {

struct InterfaceInfo {
  std::string name;
  uint32_t ipv4_be = 0;  // dirección IPv4 en orden de red
  std::optional<std::array<uint8_t, 6>> mac;
};

// Busca la IPv4 y la MAC de una interfaz (por ejemplo "en0").
std::optional<InterfaceInfo> lookup_interface(const std::string& name);

struct RxPacket {
  size_t length = 0;
  int64_t rx_local_ns = 0;
  bool kernel_timestamp = false;  // false: se usó el reloj al volver de recvmsg
};

class PtpSockets {
 public:
  PtpSockets() = default;
  ~PtpSockets();
  PtpSockets(const PtpSockets&) = delete;
  PtpSockets& operator=(const PtpSockets&) = delete;

  // Abre 319 y 320, se une a 224.0.1.129 en la interfaz y activa timestamps.
  bool open(const InterfaceInfo& iface, bool multicast_loop, std::string& error);

  int event_fd() const { return event_fd_; }
  int general_fd() const { return general_fd_; }

  // Lee un datagrama sin bloquear. nullopt si no hay nada.
  std::optional<RxPacket> receive(int fd, uint8_t* buf, size_t cap);
  // Envía al grupo multicast por el puerto de eventos (319).
  bool send_event(const uint8_t* data, size_t len);

 private:
  int open_one(uint16_t port, const InterfaceInfo& iface, bool loop, std::string& error);
  int event_fd_ = -1;
  int general_fd_ = -1;
};

}  // namespace dspaes::net
