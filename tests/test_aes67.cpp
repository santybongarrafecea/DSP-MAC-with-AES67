#include <cmath>
#include <cstring>
#include <vector>

#include "aes67/l24.hpp"
#include "aes67/media_clock.hpp"
#include "aes67/rtp.hpp"
#include "aes67/rx_buffer.hpp"
#include "aes67/sdp.hpp"
#include "check.hpp"
#include "ptp/servo.hpp"

using namespace dspaes;
using namespace dspaes::aes67;

static void test_l24() {
  uint8_t b[3];
  for (float x : {0.0f, 0.5f, -0.5f, 0.999f, -1.0f, 0.123456f}) {
    float_to_l24(x, b);
    CHECK(std::fabs(l24_to_float(b) - x) < 2.0f / 8388608.0f);
  }
  float_to_l24(2.0f, b);  // satura
  CHECK(b[0] == 0x7F && b[1] == 0xFF && b[2] == 0xFF);
  float_to_l24(-1.0f, b);
  CHECK(b[0] == 0x80 && b[1] == 0x00 && b[2] == 0x00);
}

static void test_rtp() {
  RtpHeader h;
  h.payload_type = 97;
  h.sequence = 65535;
  h.timestamp = 0xFFFFFFF0u;
  h.ssrc = 0x12345678;
  uint8_t pkt[12 + 6] = {};
  write_rtp_header(h, pkt);
  const auto v = parse_rtp(pkt, sizeof pkt);
  CHECK(v && v->header.payload_type == 97 && v->header.sequence == 65535);
  CHECK(v->header.timestamp == 0xFFFFFFF0u && v->header.ssrc == 0x12345678);
  CHECK(v->payload_length == 6);
  pkt[0] = 0x40;  // versión 1
  CHECK(!parse_rtp(pkt, sizeof pkt));
}

static void test_sdp_sap() {
  // SDP como lo anuncia un equipo Dante en modo AES67.
  const std::string dante =
      "v=0\r\no=- 1423986 1423994 IN IP4 192.168.1.50\r\ns=CL5-1 : 32\r\n"
      "c=IN IP4 239.69.50.1/32\r\nt=0 0\r\na=keywds:Dante\r\nm=audio 5004 RTP/AVP 97\r\n"
      "i=8 channels: Ch1, Ch2\r\na=recvonly\r\na=rtpmap:97 L24/48000/8\r\na=ptime:1\r\n"
      "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:0\r\n"
      "a=mediaclk:direct=750110934\r\n";
  const auto d = parse_sdp(dante);
  CHECK(d.has_value());
  CHECK(d->name == "CL5-1 : 32");
  CHECK(d->group_ip == "239.69.50.1" && d->ttl == 32 && d->port == 5004);
  CHECK(d->payload_type == 97 && d->bits == 24 && d->channels == 8 && d->sample_rate == 48000);
  CHECK(d->ptime_us == 1000 && d->frames_per_packet() == 48);
  CHECK(d->ptp_gmid == "00-1D-C1-FF-FE-12-34-56" && d->ptp_domain == 0);
  CHECK(d->media_offset == 750110934u);
  CHECK(d->origin_ip == "192.168.1.50" && d->session_id == 1423986);

  // Lo que generamos se puede volver a leer igual.
  StreamDesc ours;
  ours.name = "MacDSP 1-8";
  ours.session_id = 42;
  ours.origin_ip = "192.168.1.20";
  ours.group_ip = "239.69.20.101";
  ours.ptp_gmid = "00-1D-C1-FF-FE-12-34-56";
  const auto back = parse_sdp(to_sdp(ours));
  CHECK(back && back->name == ours.name && back->group_ip == ours.group_ip);
  CHECK(back->channels == 8 && back->ptime_us == 1000 && back->ptp_gmid == ours.ptp_gmid);

  CHECK(!parse_sdp("v=0\r\ns=sin medios\r\n"));

  SapMessage m;
  m.hash = 0xBEEF;
  m.origin_be = 0x0101A8C0;
  m.sdp = dante;
  const auto bytes = build_sap(m);
  const auto pm = parse_sap(bytes.data(), bytes.size());
  CHECK(pm && !pm->deletion && pm->hash == 0xBEEF && pm->origin_be == m.origin_be);
  CHECK(pm->sdp == dante);
  m.deletion = true;
  const auto del = build_sap(m);
  CHECK(parse_sap(del.data(), del.size())->deletion);
}

static void test_rx_buffer() {
  const int ch = 2;
  RxBuffer buf(ch, 1024);
  auto make_packet = [&](uint32_t ts, uint32_t frames) {
    std::vector<uint8_t> p(size_t(frames) * ch * 3);
    for (uint32_t i = 0; i < frames; ++i) {
      float_to_l24(float((ts + i) % 1000) / 1000.0f, &p[size_t(i) * ch * 3]);
      float_to_l24(-0.25f, &p[size_t(i) * ch * 3 + 3]);
    }
    return p;
  };
  // Paquetes desordenados y cruzando el wrap de 32 bits.
  const uint32_t base = 0xFFFFFFE0u;
  auto p2 = make_packet(base + 48, 48);
  auto p1 = make_packet(base, 48);
  CHECK(buf.write(base + 48, p2.data(), 48, 24));
  CHECK(buf.write(base, p1.data(), 48, 24));

  std::vector<float> c0(96), c1(96);
  float* out[2] = {c0.data(), c1.data()};
  CHECK(buf.read(base, 96, out) == 0);
  CHECK(std::fabs(c0[50] - float((base + 50) % 1000) / 1000.0f) < 1e-5f);
  CHECK(std::fabs(c1[95] + 0.25f) < 1e-5f);

  // Un paquete que llega después de leída su ventana cuenta como tarde.
  auto old = make_packet(base + 10, 48);
  CHECK(!buf.write(base + 10, old.data(), 48, 24));
  CHECK(buf.late_packets() == 1);

  // Falta un paquete: se completa con ceros y se informa.
  float* out2[2] = {c0.data(), c1.data()};
  CHECK(buf.read(base + 96, 48, out2) == 48);
  CHECK(c0[0] == 0.0f && c1[47] == 0.0f);
}

static void test_media_clock() {
  const int64_t t = 1765800000123456789LL;
  const uint64_t s = ptp_ns_to_samples(t, 48000);
  CHECK(s == 1765800000ULL * 48000ULL + 5925);  // 0.123456789 s * 48000 = 5925.9
  CHECK(samples_to_ptp_ns(s, 48000) <= t);
  CHECK(t - samples_to_ptp_ns(s, 48000) < 20834);
  CHECK(rtp_diff(5, 0xFFFFFFFBu) == 10);
  CHECK(rtp_diff(0xFFFFFFFBu, 5) == -10);

  // La inversa del modelo de reloj: local_at(master_at(x)) ~ x.
  ptp::Servo servo;
  const int64_t base = 1765800000000000000LL;
  for (int k = 0; k < 64; ++k) {
    const int64_t local = 1000000000LL + k * 125000000LL;
    servo.sample(local, -base + static_cast<int64_t>(10e-6 * double(local)));
  }
  const auto m = servo.model();
  CHECK(m.valid);
  const int64_t x = 9000000000LL;
  CHECK(std::llabs(m.local_at(m.master_at(x)) - x) < 10);
}

int main() {
  test_l24();
  test_rtp();
  test_sdp_sap();
  test_rx_buffer();
  test_media_clock();
  TEST_MAIN_END();
}
