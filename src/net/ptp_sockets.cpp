#include "net/ptp_sockets.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstring>

#if defined(__APPLE__)
#include <net/if_dl.h>
// Valores de XNU, por si el SDK no los expone.
#ifndef SO_TIMESTAMP_MONOTONIC
#define SO_TIMESTAMP_MONOTONIC 0x0800
#endif
#ifndef SCM_TIMESTAMP_MONOTONIC
#define SCM_TIMESTAMP_MONOTONIC 0x04
#endif
#else
#include <linux/if_packet.h>
#endif

#include "net/local_clock.hpp"
#include "ptp/messages.hpp"

namespace dspaes::net {

std::optional<InterfaceInfo> lookup_interface(const std::string& name) {
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return std::nullopt;
  InterfaceInfo info;
  info.name = name;
  bool have_ip = false;
  for (ifaddrs* a = list; a; a = a->ifa_next) {
    if (!a->ifa_addr || name != a->ifa_name) continue;
    const int family = a->ifa_addr->sa_family;
    if (family == AF_INET && !have_ip) {
      info.ipv4_be = reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr;
      have_ip = true;
    }
#if defined(__APPLE__)
    if (family == AF_LINK) {
      auto* dl = reinterpret_cast<sockaddr_dl*>(a->ifa_addr);
      if (dl->sdl_alen == 6) {
        std::array<uint8_t, 6> mac{};
        std::memcpy(mac.data(), LLADDR(dl), 6);
        info.mac = mac;
      }
    }
#else
    if (family == AF_PACKET) {
      auto* ll = reinterpret_cast<sockaddr_ll*>(a->ifa_addr);
      if (ll->sll_halen == 6) {
        std::array<uint8_t, 6> mac{};
        std::memcpy(mac.data(), ll->sll_addr, 6);
        info.mac = mac;
      }
    }
#endif
  }
  freeifaddrs(list);
  if (!have_ip) return std::nullopt;
  return info;
}

PtpSockets::~PtpSockets() {
  if (event_fd_ >= 0) ::close(event_fd_);
  if (general_fd_ >= 0) ::close(general_fd_);
}

int PtpSockets::open_one(uint16_t port, const InterfaceInfo& iface, bool loop_on,
                         std::string& error) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    error = std::string("socket: ") + std::strerror(errno);
    return -1;
  }
  auto fail = [&](const char* what) {
    error = std::string(what) + ": " + std::strerror(errno);
    ::close(fd);
    return -1;
  };

  int one = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0) return fail("SO_REUSEADDR");
#ifdef SO_REUSEPORT
  // Permite convivir con otro proceso PTP en la misma máquina.
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif

#if defined(__APPLE__)
  if (setsockopt(fd, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &one, sizeof one) != 0)
    return fail("SO_TIMESTAMP_MONOTONIC");
#else
  if (setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one) != 0)
    return fail("SO_TIMESTAMPNS");
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) return fail("bind");

  ip_mreq mreq{};
  inet_pton(AF_INET, ptp::kPrimaryMulticast, &mreq.imr_multiaddr);
  mreq.imr_interface.s_addr = iface.ipv4_be;
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0)
    return fail("IP_ADD_MEMBERSHIP");

  in_addr ifaddr{};
  ifaddr.s_addr = iface.ipv4_be;
  if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr) != 0)
    return fail("IP_MULTICAST_IF");
  unsigned char ttl = 1;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
  unsigned char loop = loop_on ? 1 : 0;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
  int tos = 46 << 2;  // DSCP EF, como usan Dante y AES67 para PTP
  setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos);

  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  return fd;
}

bool PtpSockets::open(const InterfaceInfo& iface, bool multicast_loop, std::string& error) {
  event_fd_ = open_one(ptp::kEventPort, iface, multicast_loop, error);
  if (event_fd_ < 0) return false;
  general_fd_ = open_one(ptp::kGeneralPort, iface, multicast_loop, error);
  return general_fd_ >= 0;
}

std::optional<RxPacket> PtpSockets::receive(int fd, uint8_t* buf, size_t cap) {
  iovec iov{buf, cap};
  alignas(cmsghdr) uint8_t control[256];
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;

  const ssize_t n = ::recvmsg(fd, &msg, 0);
  const int64_t fallback = local_now_ns();
  if (n <= 0) return std::nullopt;

  RxPacket p;
  p.length = static_cast<size_t>(n);
  p.rx_local_ns = fallback;
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level != SOL_SOCKET) continue;
#if defined(__APPLE__)
    if (c->cmsg_type == SCM_TIMESTAMP_MONOTONIC) {
      uint64_t mach = 0;
      std::memcpy(&mach, CMSG_DATA(c), sizeof mach);
      p.rx_local_ns = mach_to_ns(mach);
      p.kernel_timestamp = true;
    }
#else
    if (c->cmsg_type == SCM_TIMESTAMPNS) {
      timespec ts{};
      std::memcpy(&ts, CMSG_DATA(c), sizeof ts);
      p.rx_local_ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
      p.kernel_timestamp = true;
    }
#endif
  }
  return p;
}

bool PtpSockets::send_event(const uint8_t* data, size_t len) {
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(ptp::kEventPort);
  inet_pton(AF_INET, ptp::kPrimaryMulticast, &dst.sin_addr);
  const ssize_t n =
      ::sendto(event_fd_, data, len, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst);
  return n == static_cast<ssize_t>(len);
}

}  // namespace dspaes::net
