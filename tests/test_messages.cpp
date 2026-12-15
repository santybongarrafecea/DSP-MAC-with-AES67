#include "check.hpp"
#include "ptp/messages.hpp"

using namespace dspaes::ptp;

int main() {
  PortIdentity master;
  master.clock = ClockIdentity::from_mac({0x00, 0x1d, 0xc1, 0x12, 0x34, 0x56});
  master.port = 1;
  CHECK(master.clock.bytes[3] == 0xFF && master.clock.bytes[4] == 0xFE);

  const Timestamp ts{1765800000ULL, 123456789u};
  CHECK(ts.to_ns() == 1765800000123456789LL);
  CHECK(timestamp_from_ns(ts.to_ns()).seconds == ts.seconds);
  CHECK(timestamp_from_ns(ts.to_ns()).nanoseconds == ts.nanoseconds);

  {
    auto b = build_sync(master, 42, 0, true, ts, 1500);
    auto m = parse(b.data(), b.size());
    CHECK(m.has_value());
    CHECK(m->header.type == MsgType::Sync);
    CHECK(m->header.two_step());
    CHECK(m->header.sequence == 42);
    CHECK(m->header.correction_ns == 1500);
    CHECK(m->header.source == master);
    CHECK(m->timestamp.to_ns() == ts.to_ns());
    CHECK(m->header.log_interval == -3);
  }
  {
    auto b = build_follow_up(master, 42, 0, ts, -200);
    auto m = parse(b.data(), b.size());
    CHECK(m && m->header.type == MsgType::FollowUp && m->header.correction_ns == -200);
  }
  {
    PortIdentity me;
    me.clock.bytes = {1, 2, 3, 4, 5, 6, 7, 8};
    me.port = 1;
    auto req = build_delay_req(me, 7, 0);
    auto m = parse(req.data(), req.size());
    CHECK(m && m->header.type == MsgType::DelayReq && m->header.sequence == 7);
    CHECK(req[32] == 1);  // controlField Delay_Req

    auto b = build_delay_resp(master, 7, 0, ts, me, 0);
    auto r = parse(b.data(), b.size());
    CHECK(r && r->header.type == MsgType::DelayResp && r->requesting == me);
  }
  {
    AnnounceBody a;
    a.priority1 = 100;
    a.clock_class = 248;
    a.grandmaster = master.clock;
    a.steps_removed = 0;
    auto b = build_announce(master, 3, 0, 1, a);
    auto m = parse(b.data(), b.size());
    CHECK(m && m->header.type == MsgType::Announce);
    CHECK(m->announce.priority1 == 100);
    CHECK(m->announce.grandmaster == master.clock);
    CHECK(m->header.log_interval == 1);
  }
  {
    auto b = build_sync(master, 1, 0, false, ts, 0);
    CHECK(!parse(b.data(), 20));         // corto
    b[1] = 1;                            // PTPv1
    CHECK(!parse(b.data(), b.size()));
    b[1] = 2;
    b[0] = 0x0C;                         // tipo no soportado (Signaling)
    CHECK(!parse(b.data(), b.size()));
  }
  TEST_MAIN_END();
}
