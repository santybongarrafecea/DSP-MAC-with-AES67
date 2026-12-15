#include "engine/discovery.hpp"

#include <poll.h>

#include <map>
#include <utility>

#include "net/local_clock.hpp"
#include "net/udp_multicast.hpp"

namespace dspaes::engine {

std::vector<DiscoveredStream> discover_streams(
    const net::InterfaceInfo& iface, double seconds, bool multicast_loop, std::string& error,
    const std::function<bool(const std::vector<DiscoveredStream>&)>& done) {
  net::UdpMulticast sock;
  if (!sock.open_receiver(iface, aes67::kSapGroup, aes67::kSapPort, multicast_loop, error)) {
    return {};
  }
  std::map<std::pair<uint32_t, uint16_t>, DiscoveredStream> seen;
  auto snapshot = [&] {
    std::vector<DiscoveredStream> out;
    for (auto& kv : seen) out.push_back(kv.second);
    return out;
  };
  const int64_t end = net::local_now_ns() + int64_t(seconds * 1e9);
  uint8_t buf[4096];
  while (net::local_now_ns() < end) {
    pollfd p{sock.fd(), POLLIN, 0};
    ::poll(&p, 1, 100);
    long n;
    while ((n = sock.receive(buf, sizeof buf)) > 0) {
      const auto msg = aes67::parse_sap(buf, size_t(n));
      if (!msg) continue;
      const auto key = std::make_pair(msg->origin_be, msg->hash);
      if (msg->deletion) {
        seen.erase(key);
        continue;
      }
      const auto desc = aes67::parse_sdp(msg->sdp);
      if (!desc) continue;
      seen[key] = DiscoveredStream{*desc, msg->sdp, net::format_ipv4(msg->origin_be)};
      if (done && done(snapshot())) return snapshot();
    }
  }
  return snapshot();
}

}  // namespace dspaes::engine
