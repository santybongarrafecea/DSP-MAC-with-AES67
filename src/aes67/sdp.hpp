// Descripción SDP de un flujo AES67 (RFC 4566 + RFC 7273) y anuncios SAP (RFC 2974).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dspaes::aes67 {

struct StreamDesc {
  std::string name;            // s=
  uint64_t session_id = 0;     // o= sess-id
  uint64_t session_version = 0;
  std::string origin_ip;       // o= dirección del emisor
  std::string group_ip;        // c= dirección multicast
  uint16_t port = 5004;
  uint8_t ttl = 32;
  uint8_t payload_type = 98;
  int bits = 24;               // L24 (Dante en AES67 solo usa L24)
  uint32_t sample_rate = 48000;
  int channels = 8;
  uint32_t ptime_us = 1000;    // 1 ms = 48 muestras a 48 kHz
  std::string ptp_gmid;        // "00-1D-C1-FF-FE-12-34-56"
  int ptp_domain = 0;
  uint32_t media_offset = 0;   // a=mediaclk:direct=<offset>

  uint32_t frames_per_packet() const {
    return static_cast<uint32_t>(uint64_t(sample_rate) * ptime_us / 1000000);
  }
};

std::string to_sdp(const StreamDesc& d);
// Devuelve nullopt si falta lo mínimo (c=, m=audio, rtpmap L16/L24).
std::optional<StreamDesc> parse_sdp(const std::string& sdp);

struct SapMessage {
  bool deletion = false;
  uint16_t hash = 0;
  uint32_t origin_be = 0;
  std::string sdp;
};

constexpr const char* kSapGroup = "239.255.255.255";
constexpr uint16_t kSapPort = 9875;

std::vector<uint8_t> build_sap(const SapMessage& m);
std::optional<SapMessage> parse_sap(const uint8_t* data, size_t len);

}  // namespace dspaes::aes67
