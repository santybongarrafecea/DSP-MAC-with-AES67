// Mensajes PTPv2 (IEEE 1588-2008) necesarios para un esclavo E2E.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace dspaes::ptp {

constexpr uint16_t kEventPort = 319;
constexpr uint16_t kGeneralPort = 320;
constexpr const char* kPrimaryMulticast = "224.0.1.129";

enum class MsgType : uint8_t {
  Sync = 0x0,
  DelayReq = 0x1,
  FollowUp = 0x8,
  DelayResp = 0x9,
  Announce = 0xB,
};

struct ClockIdentity {
  std::array<uint8_t, 8> bytes{};
  bool operator==(const ClockIdentity& o) const { return bytes == o.bytes; }
  bool operator!=(const ClockIdentity& o) const { return !(*this == o); }
  bool operator<(const ClockIdentity& o) const { return bytes < o.bytes; }
  std::string str() const;  // aa-bb-cc-ff-fe-dd-ee-ff
  // EUI-48 (MAC) -> EUI-64 insertando FF-FE.
  static ClockIdentity from_mac(const std::array<uint8_t, 6>& mac);
};

struct PortIdentity {
  ClockIdentity clock;
  uint16_t port = 0;
  bool operator==(const PortIdentity& o) const { return clock == o.clock && port == o.port; }
  bool operator!=(const PortIdentity& o) const { return !(*this == o); }
  std::string str() const;
};

struct Timestamp {
  uint64_t seconds = 0;  // 48 bits en el cable
  uint32_t nanoseconds = 0;
  int64_t to_ns() const { return static_cast<int64_t>(seconds) * 1000000000LL + nanoseconds; }
};

struct Header {
  MsgType type = MsgType::Sync;
  uint8_t version = 2;
  uint16_t length = 0;
  uint8_t domain = 0;
  uint16_t flags = 0;
  int64_t correction_ns = 0;  // correctionField / 2^16
  PortIdentity source;
  uint16_t sequence = 0;
  int8_t log_interval = 0;
  bool two_step() const { return (flags & 0x0200) != 0; }
};

struct AnnounceBody {
  uint8_t priority1 = 128;
  uint8_t clock_class = 248;
  uint8_t clock_accuracy = 0xFE;
  uint16_t variance = 0xFFFF;
  uint8_t priority2 = 128;
  ClockIdentity grandmaster;
  uint16_t steps_removed = 0;
  uint8_t time_source = 0xA0;
};

struct Message {
  Header header;
  Timestamp timestamp;  // origin (Sync/Follow_Up) o receive (Delay_Resp)
  PortIdentity requesting;  // solo Delay_Resp
  AnnounceBody announce;    // solo Announce
};

// Devuelve nullopt si el paquete no es PTPv2 válido o es un tipo no soportado.
std::optional<Message> parse(const uint8_t* data, size_t len);

constexpr size_t kDelayReqLength = 44;
std::array<uint8_t, kDelayReqLength> build_delay_req(const PortIdentity& self, uint16_t sequence,
                                                     uint8_t domain);

// Usado por tests y simuladores.
std::array<uint8_t, 44> build_sync(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                   bool two_step, const Timestamp& origin, int64_t correction_ns);
std::array<uint8_t, 44> build_follow_up(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                        const Timestamp& precise_origin, int64_t correction_ns);
std::array<uint8_t, 54> build_delay_resp(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                         const Timestamp& receive, const PortIdentity& requesting,
                                         int64_t correction_ns);
std::array<uint8_t, 64> build_announce(const PortIdentity& src, uint16_t seq, uint8_t domain,
                                       int8_t log_interval, const AnnounceBody& body);

Timestamp timestamp_from_ns(int64_t ns);

}  // namespace dspaes::ptp
