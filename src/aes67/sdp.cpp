#include "aes67/sdp.hpp"

#include <cstdlib>
#include <cstring>
#include <sstream>

namespace dspaes::aes67 {
namespace {

bool starts_with(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// "239.69.1.2/32" -> ip y ttl opcional
void parse_conn(const std::string& addr, StreamDesc& d) {
  const auto slash = addr.find('/');
  d.group_ip = addr.substr(0, slash);
  if (slash != std::string::npos) d.ttl = uint8_t(std::atoi(addr.c_str() + slash + 1));
}

}  // namespace

std::string to_sdp(const StreamDesc& d) {
  std::ostringstream o;
  o << "v=0\r\n";
  o << "o=- " << d.session_id << ' ' << d.session_version << " IN IP4 " << d.origin_ip << "\r\n";
  o << "s=" << d.name << "\r\n";
  o << "c=IN IP4 " << d.group_ip << '/' << int(d.ttl) << "\r\n";
  o << "t=0 0\r\n";
  o << "a=clock-domain:PTPv2 " << d.ptp_domain << "\r\n";
  o << "m=audio " << d.port << " RTP/AVP " << int(d.payload_type) << "\r\n";
  o << "a=rtpmap:" << int(d.payload_type) << " L" << d.bits << '/' << d.sample_rate << '/'
    << d.channels << "\r\n";
  o << "a=recvonly\r\n";
  if (d.ptime_us % 1000 == 0) {
    o << "a=ptime:" << d.ptime_us / 1000 << "\r\n";
  } else {
    o << "a=ptime:" << double(d.ptime_us) / 1000.0 << "\r\n";
  }
  o << "a=ts-refclk:ptp=IEEE1588-2008:" << d.ptp_gmid << ':' << d.ptp_domain << "\r\n";
  o << "a=mediaclk:direct=" << d.media_offset << "\r\n";
  return o.str();
}

std::optional<StreamDesc> parse_sdp(const std::string& sdp) {
  StreamDesc d;
  bool have_c = false, have_m = false, have_map = false;
  std::istringstream in(sdp);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (starts_with(line, "o=")) {
      std::istringstream o(line.substr(2));
      std::string user, net, type;
      o >> user >> d.session_id >> d.session_version >> net >> type >> d.origin_ip;
    } else if (starts_with(line, "s=")) {
      d.name = line.substr(2);
    } else if (starts_with(line, "c=IN IP4 ")) {
      parse_conn(line.substr(9), d);
      have_c = true;
    } else if (starts_with(line, "m=audio ")) {
      if (have_m) break;  // solo el primer medio
      std::istringstream m(line.substr(8));
      std::string proto;
      int port = 0, pt = 0;
      m >> port >> proto >> pt;
      d.port = uint16_t(port);
      d.payload_type = uint8_t(pt);
      have_m = true;
    } else if (starts_with(line, "a=rtpmap:")) {
      // a=rtpmap:98 L24/48000/8
      const char* p = line.c_str() + 9;
      char* end = nullptr;
      const long pt = std::strtol(p, &end, 10);
      if (pt != d.payload_type) continue;
      while (*end == ' ') ++end;
      if (end[0] != 'L') continue;
      d.bits = int(std::strtol(end + 1, &end, 10));
      if (*end != '/') continue;
      d.sample_rate = uint32_t(std::strtoul(end + 1, &end, 10));
      d.channels = (*end == '/') ? int(std::strtol(end + 1, &end, 10)) : 1;
      have_map = (d.bits == 16 || d.bits == 24) && d.channels > 0;
    } else if (starts_with(line, "a=ptime:")) {
      d.ptime_us = uint32_t(std::atof(line.c_str() + 8) * 1000.0 + 0.5);
    } else if (starts_with(line, "a=ts-refclk:ptp=IEEE1588-2008:")) {
      const std::string rest = line.substr(30);
      const auto colon = rest.find(':');
      d.ptp_gmid = rest.substr(0, colon);
      if (colon != std::string::npos) d.ptp_domain = std::atoi(rest.c_str() + colon + 1);
    } else if (starts_with(line, "a=mediaclk:direct=")) {
      d.media_offset = uint32_t(std::strtoul(line.c_str() + 18, nullptr, 10));
    }
  }
  if (!have_c || !have_m || !have_map) return std::nullopt;
  return d;
}

std::vector<uint8_t> build_sap(const SapMessage& m) {
  static const char kType[] = "application/sdp";
  std::vector<uint8_t> b(8);
  b[0] = uint8_t(0x20 | (m.deletion ? 0x04 : 0));  // V=1, IPv4
  b[1] = 0;                                         // sin autenticación
  b[2] = uint8_t(m.hash >> 8);
  b[3] = uint8_t(m.hash);
  std::memcpy(&b[4], &m.origin_be, 4);
  b.insert(b.end(), kType, kType + sizeof kType);  // incluye el '\0'
  b.insert(b.end(), m.sdp.begin(), m.sdp.end());
  return b;
}

std::optional<SapMessage> parse_sap(const uint8_t* d, size_t len) {
  if (!d || len < 8) return std::nullopt;
  if ((d[0] >> 5) != 1) return std::nullopt;   // versión 1
  if (d[0] & 0x10) return std::nullopt;        // IPv6: no soportado
  if (d[0] & 0x03) return std::nullopt;        // cifrado o comprimido
  SapMessage m;
  m.deletion = d[0] & 0x04;
  m.hash = uint16_t((d[2] << 8) | d[3]);
  std::memcpy(&m.origin_be, d + 4, 4);
  size_t off = 8 + size_t(d[1]) * 4;
  if (off > len) return std::nullopt;
  // El tipo de payload es opcional: si empieza con "v=0" ya es SDP.
  if (!(len - off >= 3 && std::memcmp(d + off, "v=0", 3) == 0)) {
    const void* nul = std::memchr(d + off, 0, len - off);
    if (!nul) return std::nullopt;
    const size_t type_len = static_cast<const uint8_t*>(nul) - (d + off);
    if (std::string(reinterpret_cast<const char*>(d + off), type_len) != "application/sdp") {
      return std::nullopt;
    }
    off += type_len + 1;
  }
  m.sdp.assign(reinterpret_cast<const char*>(d + off), len - off);
  return m;
}

}  // namespace dspaes::aes67
