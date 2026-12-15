// Simula un master PTPv2 de dos pasos (como una consola Dante en modo AES67) con
// deriva, demora de red y jitter de timestamps por software, y verifica que el
// esclavo se engancha, mide bien la demora y elige el mejor master.
#include <cmath>
#include <random>

#include "check.hpp"
#include "ptp/slave.hpp"

using namespace dspaes::ptp;

namespace {

struct SimMaster {
  PortIdentity id;
  AnnounceBody announce;
  uint16_t sync_seq = 0, ann_seq = 0;
};

constexpr int64_t kLocal0 = 5000000000000LL;            // reloj local arbitrario
constexpr int64_t kMasterAt0 = 1765800000000000000LL;   // tiempo PTP cuando local = kLocal0
constexpr double kDrift = -8.0e-6;                      // master 8 ppm más lento
constexpr int64_t kDelay = 50000;                       // 50 us por tramo

int64_t master_time(int64_t local) {
  const int64_t rel = local - kLocal0;
  return kMasterAt0 + rel + static_cast<int64_t>(std::llround(kDrift * double(rel)));
}

}  // namespace

int main() {
  std::mt19937 rng(99);
  std::normal_distribution<double> jitter(0.0, 15000.0);

  Slave::Config cfg;
  cfg.self.clock.bytes = {0xaa, 0xbb, 0xcc, 0xff, 0xfe, 0x01, 0x02, 0x03};
  cfg.self.port = 1;
  Slave slave(cfg);

  SimMaster cl5;
  cl5.id.clock = ClockIdentity::from_mac({0x00, 0xa0, 0xde, 0x11, 0x22, 0x33});
  cl5.id.port = 1;
  cl5.announce.priority1 = 128;
  cl5.announce.grandmaster = cl5.id.clock;

  auto send_announce = [&](SimMaster& m, int64_t local) {
    auto b = build_announce(m.id, m.ann_seq++, 0, 1, m.announce);
    slave.on_general(b.data(), b.size(), local);
  };

  CHECK(slave.status().state == Slave::State::Listening);

  const int64_t period = 125000000;  // 8 Hz
  int64_t local = kLocal0;
  for (int k = 0; k < 8 * 60; ++k, local += period) {
    if (k % 16 == 0) send_announce(cl5, local);

    // Sync de dos pasos: el master la envía en su tiempo T1, llega 50 us después.
    const int64_t t1 = master_time(local);
    const int64_t t2 = local + kDelay + static_cast<int64_t>(jitter(rng));
    auto sync = build_sync(cl5.id, cl5.sync_seq, 0, true, Timestamp{}, 0);
    auto req = slave.on_event(sync.data(), sync.size(), t2);
    auto fu = build_follow_up(cl5.id, cl5.sync_seq, 0, timestamp_from_ns(t1), 0);
    slave.on_general(fu.data(), fu.size(), t2 + 200000);
    ++cl5.sync_seq;

    if (req) {
      const auto parsed = parse(req->data(), req->size());
      CHECK(parsed && parsed->header.type == MsgType::DelayReq);
      const int64_t t3 = t2 + 300000;
      slave.delay_req_sent(t3);
      const int64_t t4 = master_time(t3 + kDelay + static_cast<int64_t>(jitter(rng)));
      auto resp = build_delay_resp(cl5.id, parsed->header.sequence, 0, timestamp_from_ns(t4),
                                   cfg.self, 0);
      slave.on_general(resp.data(), resp.size(), t3 + 400000);
    }
    slave.tick(local + 1000);
  }

  auto s = slave.status();
  std::printf("estado=%d delay=%.1f us deriva=%.2f ppm sigma=%.1f us\n", int(s.state),
              s.path_delay_ns / 1e3, s.rate_ppm, s.sigma_ns / 1e3);
  CHECK(s.state == Slave::State::Locked);
  CHECK(s.master && *s.master == cl5.id);
  CHECK(std::fabs(s.path_delay_ns - kDelay) < 15000.0);
  // offset = local - master crece a +8 ppm cuando el master es 8 ppm más lento.
  CHECK(std::fabs(s.rate_ppm - 8.0) < 0.5);
  CHECK(s.delay_resps >= 30);

  int64_t est = 0;
  CHECK(slave.to_master_time(local, est));
  const double err = double(est - master_time(local));
  std::printf("error del tiempo PTP estimado: %.1f us\n", err / 1e3);
  CHECK(std::fabs(err) < 20000.0);

  // Aparece un master mejor (priority1 menor): el esclavo cambia y vuelve a calibrar.
  SimMaster better;
  better.id.clock = ClockIdentity::from_mac({0x00, 0xa0, 0xde, 0x99, 0x88, 0x77});
  better.id.port = 1;
  better.announce.priority1 = 64;
  better.announce.grandmaster = better.id.clock;
  send_announce(better, local);
  s = slave.status();
  CHECK(s.master && *s.master == better.id);
  CHECK(s.state == Slave::State::Uncalibrated);

  // Los Sync del master anterior se ignoran.
  auto stale = build_sync(cl5.id, 1, 0, false, timestamp_from_ns(master_time(local)), 0);
  CHECK(!slave.on_event(stale.data(), stale.size(), local));

  // Si el master mejor deja de anunciarse, se vuelve al anterior tras el timeout.
  const int64_t later = local + 10000000000LL;
  send_announce(cl5, later);
  slave.tick(later);
  s = slave.status();
  CHECK(s.master && *s.master == cl5.id);

  // Otro dominio: se ignora.
  auto other = build_announce(better.id, 0, 5, 1, better.announce);
  slave.on_general(other.data(), other.size(), later);
  CHECK(slave.status().master && *slave.status().master == cl5.id);

  TEST_MAIN_END();
}
