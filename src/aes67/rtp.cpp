#include "aes67/rtp.hpp"

namespace dspaes::aes67 {

std::optional<RtpPacketView> parse_rtp(const uint8_t* d, size_t len) {
  if (!d || len < kRtpHeaderLength) return std::nullopt;
  if ((d[0] >> 6) != 2) return std::nullopt;
  const bool padding = d[0] & 0x20;
  const bool extension = d[0] & 0x10;
  const size_t csrc = d[0] & 0x0F;

  RtpPacketView v;
  v.header.marker = d[1] & 0x80;
  v.header.payload_type = d[1] & 0x7F;
  v.header.sequence = uint16_t((d[2] << 8) | d[3]);
  v.header.timestamp = (uint32_t(d[4]) << 24) | (uint32_t(d[5]) << 16) | (uint32_t(d[6]) << 8) | d[7];
  v.header.ssrc = (uint32_t(d[8]) << 24) | (uint32_t(d[9]) << 16) | (uint32_t(d[10]) << 8) | d[11];

  size_t off = kRtpHeaderLength + 4 * csrc;
  if (off > len) return std::nullopt;
  if (extension) {
    if (off + 4 > len) return std::nullopt;
    const size_t words = size_t((d[off + 2] << 8) | d[off + 3]);
    off += 4 + 4 * words;
    if (off > len) return std::nullopt;
  }
  size_t end = len;
  if (padding) {
    const size_t pad = d[len - 1];
    if (pad == 0 || off + pad > len) return std::nullopt;
    end -= pad;
  }
  v.payload = d + off;
  v.payload_length = end - off;
  return v;
}

void write_rtp_header(const RtpHeader& h, uint8_t* o) {
  o[0] = 0x80;
  o[1] = uint8_t((h.marker ? 0x80 : 0) | (h.payload_type & 0x7F));
  o[2] = uint8_t(h.sequence >> 8);
  o[3] = uint8_t(h.sequence);
  for (int i = 0; i < 4; ++i) o[4 + i] = uint8_t(h.timestamp >> (24 - 8 * i));
  for (int i = 0; i < 4; ++i) o[8 + i] = uint8_t(h.ssrc >> (24 - 8 * i));
}

}  // namespace dspaes::aes67
