#include "ptp/messages.hpp"

#include <cstdio>
#include <cstring>

namespace dspaes::ptp {
namespace {

constexpr size_t kHeaderLength = 34;

uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t rd32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint64_t rd48(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 6; ++i) v = (v << 8) | p[i];
  return v;
}
int64_t rd64s(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
  return static_cast<int64_t>(v);
}
void wr16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}
void wr32(uint8_t* p, uint32_t v) {
  for (int i = 3; i >= 0; --i) {
    p[i] = uint8_t(v);
    v >>= 8;
  }
}
void wr48(uint8_t* p, uint64_t v) {
  for (int i = 5; i >= 0; --i) {
    p[i] = uint8_t(v);
    v >>= 8;
  }
}
void wr64(uint8_t* p, int64_t sv) {
  uint64_t v = static_cast<uint64_t>(sv);
  for (int i = 7; i >= 0; --i) {
    p[i] = uint8_t(v);
    v >>= 8;
  }
}

PortIdentity rd_port(const uint8_t* p) {
  PortIdentity id;
  std::memcpy(id.clock.bytes.data(), p, 8);
  id.port = rd16(p + 8);
  return id;
}
void wr_port(uint8_t* p, const PortIdentity& id) {
  std::memcpy(p, id.clock.bytes.data(), 8);
  wr16(p + 8, id.port);
}
Timestamp rd_ts(const uint8_t* p) { return Timestamp{rd48(p), rd32(p + 6)}; }
void wr_ts(uint8_t* p, const Timestamp& t) {
  wr48(p, t.seconds);
  wr32(p + 6, t.nanoseconds);
}

void wr_header(uint8_t* p, MsgType type, uint16_t length, uint8_t domain, uint16_t flags,
               int64_t correction_ns, const PortIdentity& src, uint16_t seq, uint8_t control,
               int8_t log_interval) {
  std::memset(p, 0, kHeaderLength);
  p[0] = static_cast<uint8_t>(type) & 0x0F;
  p[1] = 2;
  wr16(p + 2, length);
  p[4] = domain;
  wr16(p + 6, flags);
  wr64(p + 8, correction_ns * 65536);
  wr_port(p + 20, src);
  wr16(p + 30, seq);
  p[32] = control;
  p[33] = static_cast<uint8_t>(log_interval);
}

size_t min_length(MsgType t) {
  switch (t) {
    case MsgType::Sync:
    case MsgType::DelayReq:
    case MsgType::FollowUp:
      return 44;
    case MsgType::DelayResp:
      return 54;
    case MsgType::Announce:
      return 64;
  }
  return 0;
}

}  // namespace

std::string ClockIdentity::str() const {
  char buf[24];
  std::snprintf(buf, sizeof buf, "%02x%02x%02x.%02x%02x.%02x%02x%02x", bytes[0], bytes[1],
                bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
  return buf;
}

ClockIdentity ClockIdentity::from_mac(const std::array<uint8_t, 6>& mac) {
  ClockIdentity id;
  id.bytes = {mac[0], mac[1], mac[2], 0xFF, 0xFE, mac[3], mac[4], mac[5]};
  return id;
}

std::string PortIdentity::str() const { return clock.str() + "-" + std::to_string(port); }

Timestamp timestamp_from_ns(int64_t ns) {
  if (ns < 0) ns = 0;
  return Timestamp{static_cast<uint64_t>(ns / 1000000000LL), static_cast<uint32_t>(ns % 1000000000LL)};
}

std::optional<Message> parse(const uint8_t* data, size_t len) {
  if (data == nullptr || len < kHeaderLength) return std::nullopt;
  if ((data[1] & 0x0F) != 2) return std::nullopt;

  const uint8_t raw_type = data[0] & 0x0F;
  MsgType type;
  switch (raw_type) {
    case 0x0: type = MsgType::Sync; break;
    case 0x1: type = MsgType::DelayReq; break;
    case 0x8: type = MsgType::FollowUp; break;
    case 0x9: type = MsgType::DelayResp; break;
    case 0xB: type = MsgType::Announce; break;
    default: return std::nullopt;
  }

  Message m;
  Header& h = m.header;
  h.type = type;
  h.version = 2;
  h.length = rd16(data + 2);
  if (h.length < min_length(type) || len < min_length(type)) return std::nullopt;
  h.domain = data[4];
  h.flags = rd16(data + 6);
  h.correction_ns = rd64s(data + 8) / 65536;
  h.source = rd_port(data + 20);
  h.sequence = rd16(data + 30);
  h.log_interval = static_cast<int8_t>(data[33]);

  const uint8_t* body = data + kHeaderLength;
  m.timestamp = rd_ts(body);
  if (m.timestamp.nanoseconds >= 1000000000u) return std::nullopt;

  if (type == MsgType::DelayResp) {
    m.requesting = rd_port(body + 10);
  } else if (type == MsgType::Announce) {
    AnnounceBody& a = m.announce;
    a.priority1 = data[47];
    a.clock_class = data[48];
    a.clock_accuracy = data[49];
    a.variance = rd16(data + 50);
    a.priority2 = data[52];
    std::memcpy(a.grandmaster.bytes.data(), data + 53, 8);
    a.steps_removed = rd16(data + 61);
    a.time_source = data[63];
  }
  return m;
}

std::array<uint8_t, kDelayReqLength> build_delay_req(const PortIdentity& self, uint16_t sequence,
                                                     uint8_t domain) {
  std::array<uint8_t, kDelayReqLength> b{};
  wr_header(b.data(), MsgType::DelayReq, kDelayReqLength, domain, 0, 0, self, sequence, 1, 0x7F);
  return b;  // originTimestamp en cero: permitido por la norma
}

std::array<uint8_t, 44> build_sync(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                   bool two_step, const Timestamp& origin, int64_t correction_ns) {
  std::array<uint8_t, 44> b{};
  wr_header(b.data(), MsgType::Sync, 44, domain, two_step ? 0x0200 : 0, correction_ns, src, seq, 0,
            -3);
  wr_ts(b.data() + kHeaderLength, origin);
  return b;
}

std::array<uint8_t, 44> build_follow_up(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                        const Timestamp& precise_origin, int64_t correction_ns) {
  std::array<uint8_t, 44> b{};
  wr_header(b.data(), MsgType::FollowUp, 44, domain, 0, correction_ns, src, seq, 2, -3);
  wr_ts(b.data() + kHeaderLength, precise_origin);
  return b;
}

std::array<uint8_t, 54> build_delay_resp(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                         const Timestamp& receive, const PortIdentity& requesting,
                                         int64_t correction_ns) {
  std::array<uint8_t, 54> b{};
  wr_header(b.data(), MsgType::DelayResp, 54, domain, 0, correction_ns, src, seq, 3, 0);
  wr_ts(b.data() + kHeaderLength, receive);
  wr_port(b.data() + kHeaderLength + 10, requesting);
  return b;
}

std::array<uint8_t, 64> build_announce(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                       int8_t log_interval, const AnnounceBody& a) {
  std::array<uint8_t, 64> b{};
  wr_header(b.data(), MsgType::Announce, 64, domain, 0, 0, src, seq, 5, log_interval);
  b[47] = a.priority1;
  b[48] = a.clock_class;
  b[49] = a.clock_accuracy;
  wr16(b.data() + 50, a.variance);
  b[52] = a.priority2;
  std::memcpy(b.data() + 53, a.grandmaster.bytes.data(), 8);
  wr16(b.data() + 61, a.steps_removed);
  b[63] = a.time_source;
  return b;
}

}  // namespace dspaes::ptp
