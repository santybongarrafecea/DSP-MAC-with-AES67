// Encabezado RTP (RFC 3550) para flujos AES67.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace dspaes::aes67 {

constexpr size_t kRtpHeaderLength = 12;

struct RtpHeader {
  uint8_t payload_type = 98;
  bool marker = false;
  uint16_t sequence = 0;
  uint32_t timestamp = 0;
  uint32_t ssrc = 0;
};

struct RtpPacketView {
  RtpHeader header;
  const uint8_t* payload = nullptr;
  size_t payload_length = 0;
};

// Acepta CSRC, extensión y padding; devuelve nullopt si el paquete no es RTP v2 válido.
std::optional<RtpPacketView> parse_rtp(const uint8_t* data, size_t len);
// Escribe 12 bytes de encabezado en out.
void write_rtp_header(const RtpHeader& h, uint8_t* out);

}  // namespace dspaes::aes67
