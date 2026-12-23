#include "app/net_ifaces.hpp"

#include <algorithm>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

namespace dspaes::app {

std::vector<NetIface> list_ifaces() {
  std::vector<NetIface> out;
  ifaddrs* ifa = nullptr;
  if (getifaddrs(&ifa) != 0) return out;
  for (auto* p = ifa; p; p = p->ifa_next) {
    if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
    if ((p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP)) continue;
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(p->ifa_addr)->sin_addr, buf, sizeof buf);
    out.push_back({p->ifa_name, buf, (p->ifa_flags & IFF_POINTOPOINT) != 0});
  }
  freeifaddrs(ifa);
  return out;
}

std::vector<NetIface> reachable_ifaces(std::vector<NetIface> all) {
  all.erase(std::remove_if(all.begin(), all.end(), [](const NetIface& i) { return i.point_to_point; }),
            all.end());
  auto rank = [](const NetIface& i) {
    // En macOS, en* son las placas reales (Ethernet y Wi-Fi); bridge*, vmnet* y similares, virtuales.
    return (i.ip.rfind("169.254.", 0) == 0 ? 2 : 0) + (i.name.rfind("en", 0) == 0 ? 0 : 1);
  };
  std::stable_sort(all.begin(), all.end(),
                   [&](const NetIface& a, const NetIface& b) { return rank(a) < rank(b); });
  return all;
}

}  // namespace dspaes::app
