#include "net/udp_multicast.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

namespace dspaes::net {

uint32_t parse_ipv4(const std::string& s) {
  in_addr a{};
  if (inet_pton(AF_INET, s.c_str(), &a) != 1) return 0;
  return a.s_addr;
}

std::string format_ipv4(uint32_t be) {
  in_addr a{};
  a.s_addr = be;
  char buf[INET_ADDRSTRLEN] = {};
  inet_ntop(AF_INET, &a, buf, sizeof buf);
  return buf;
}

UdpMulticast::~UdpMulticast() {
  if (fd_ >= 0) ::close(fd_);
}

namespace {
bool set_common(int fd, const InterfaceInfo& iface, bool loop, std::string& error) {
  in_addr ifaddr{};
  ifaddr.s_addr = iface.ipv4_be;
  if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr) != 0) {
    error = std::string("IP_MULTICAST_IF: ") + std::strerror(errno);
    return false;
  }
  unsigned char l = loop ? 1 : 0;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &l, sizeof l);
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  return true;
}
}  // namespace

bool UdpMulticast::open_receiver(const InterfaceInfo& iface, const std::string& group,
                                 uint16_t port, bool loop, std::string& error) {
  fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) {
    error = std::string("socket: ") + std::strerror(errno);
    return false;
  }
  int one = 1;
  setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
  setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
  int rcvbuf = 1 << 20;
  setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);

  const uint32_t g = parse_ipv4(group);
  if (!g) {
    error = "dirección multicast inválida: " + group;
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = g;
  if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    error = std::string("bind: ") + std::strerror(errno);
    return false;
  }
  ip_mreq mreq{};
  mreq.imr_multiaddr.s_addr = g;
  mreq.imr_interface.s_addr = iface.ipv4_be;
  if (setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0) {
    error = std::string("IP_ADD_MEMBERSHIP: ") + std::strerror(errno);
    return false;
  }
  return set_common(fd_, iface, loop, error);
}

bool UdpMulticast::open_sender(const InterfaceInfo& iface, const std::string& group,
                               uint16_t port, uint8_t ttl, int dscp, bool loop,
                               std::string& error) {
  fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) {
    error = std::string("socket: ") + std::strerror(errno);
    return false;
  }
  dst_be_ = parse_ipv4(group);
  port_ = port;
  if (!dst_be_) {
    error = "dirección multicast inválida: " + group;
    return false;
  }
  unsigned char t = ttl;
  setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &t, sizeof t);
  int tos = dscp << 2;
  setsockopt(fd_, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
  return set_common(fd_, iface, loop, error);
}

long UdpMulticast::receive(uint8_t* buf, size_t cap, uint32_t* source_be) {
  sockaddr_in src{};
  socklen_t sl = sizeof src;
  const ssize_t n = ::recvfrom(fd_, buf, cap, 0, reinterpret_cast<sockaddr*>(&src), &sl);
  if (n < 0) return -1;
  if (source_be) *source_be = src.sin_addr.s_addr;
  return static_cast<long>(n);
}

bool UdpMulticast::send(const uint8_t* data, size_t len) {
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(port_);
  dst.sin_addr.s_addr = dst_be_;
  return ::sendto(fd_, data, len, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst) ==
         static_cast<ssize_t>(len);
}

}  // namespace dspaes::net
