#include "ptp/slave.hpp"

#include <algorithm>
#include <tuple>

namespace dspaes::ptp {

Slave::Slave(Config cfg) : cfg_(cfg), servo_(cfg.servo) {}

void Slave::reset_sync_state() {
  servo_.reset();
  pending_sync_ = PendingSync{};
  pending_req_ = PendingDelayReq{};
  have_req_time_ = false;
  have_ms_ = false;
  have_delay_ = false;
  path_delay_ns_ = 0;
  delay_count_ = 0;
}

bool Slave::better(const Foreign& a, const PortIdentity& pa, const Foreign& b,
                   const PortIdentity& pb) const {
  const auto& x = a.announce;
  const auto& y = b.announce;
  const auto kx = std::make_tuple(x.priority1, x.clock_class, x.clock_accuracy, x.variance,
                                  x.priority2, x.grandmaster.bytes, x.steps_removed,
                                  pa.clock.bytes, pa.port);
  const auto ky = std::make_tuple(y.priority1, y.clock_class, y.clock_accuracy, y.variance,
                                  y.priority2, y.grandmaster.bytes, y.steps_removed,
                                  pb.clock.bytes, pb.port);
  return kx < ky;
}

void Slave::select_master(int64_t /*now*/) {
  std::optional<PortIdentity> best;
  const Foreign* best_f = nullptr;
  for (const auto& [key, f] : foreign_) {
    if (!best_f || better(f, key.id, *best_f, *best)) {
      best = key.id;
      best_f = &f;
    }
  }
  if (best != master_) {
    master_ = best;
    reset_sync_state();
    ++stats_.master_changes;
  }
}

void Slave::tick(int64_t now) {
  for (auto it = foreign_.begin(); it != foreign_.end();) {
    if (now - it->second.last_seen > it->second.timeout_ns) {
      it = foreign_.erase(it);
    } else {
      ++it;
    }
  }
  select_master(now);
}

void Slave::complete_sync(int64_t t1, int64_t t2) {
  last_ms_ = t2 - t1;
  last_ms_t2_ = t2;
  have_ms_ = true;
  ++stats_.syncs;
  if (!have_delay_) return;
  const int64_t offset = last_ms_ - static_cast<int64_t>(path_delay_ns_);
  servo_.sample(t2, offset);
}

std::optional<std::array<uint8_t, kDelayReqLength>> Slave::maybe_delay_req(int64_t now) {
  if (!have_ms_) return std::nullopt;
  const int64_t interval =
      have_delay_ ? cfg_.delay_req_interval_ns : cfg_.delay_req_interval_ns / 4;
  if (pending_req_.sent && now - pending_req_.t3 < 2 * cfg_.delay_req_interval_ns) {
    return std::nullopt;  // esperando Delay_Resp
  }
  if (have_req_time_ && now - last_req_time_ < interval) return std::nullopt;

  pending_req_ = PendingDelayReq{next_req_seq_++, 0, false};
  last_req_time_ = now;
  have_req_time_ = true;
  return build_delay_req(cfg_.self, pending_req_.seq, cfg_.domain);
}

void Slave::delay_req_sent(int64_t tx_local_ns) {
  pending_req_.t3 = tx_local_ns;
  pending_req_.sent = true;
}

std::optional<std::array<uint8_t, kDelayReqLength>> Slave::on_event(const uint8_t* data,
                                                                     size_t len,
                                                                     int64_t rx_local_ns) {
  const auto msg = parse(data, len);
  if (!msg || msg->header.domain != cfg_.domain) return std::nullopt;
  if (msg->header.type != MsgType::Sync || !master_ || msg->header.source != *master_) {
    return std::nullopt;
  }
  const Header& h = msg->header;
  if (h.two_step()) {
    pending_sync_ = PendingSync{h.sequence, rx_local_ns, h.correction_ns, true};
  } else {
    complete_sync(msg->timestamp.to_ns() + h.correction_ns, rx_local_ns);
  }
  return maybe_delay_req(rx_local_ns);
}

void Slave::on_general(const uint8_t* data, size_t len, int64_t now) {
  const auto msg = parse(data, len);
  if (!msg || msg->header.domain != cfg_.domain) return;
  const Header& h = msg->header;

  switch (h.type) {
    case MsgType::Announce: {
      if (h.source.clock == cfg_.self.clock) return;
      if (msg->announce.steps_removed >= 255) return;
      const int log = std::clamp<int>(h.log_interval, -7, 7);
      const double interval_ns = 1e9 * (log >= 0 ? double(1 << log) : 1.0 / double(1 << -log));
      Foreign& f = foreign_[PortKey{h.source}];
      f.announce = msg->announce;
      f.last_seen = now;
      f.timeout_ns = std::max<int64_t>(cfg_.min_announce_timeout_ns,
                                       static_cast<int64_t>(3.0 * interval_ns));
      select_master(now);
      break;
    }
    case MsgType::FollowUp: {
      if (!master_ || h.source != *master_) return;
      if (!pending_sync_.valid || pending_sync_.seq != h.sequence) return;
      const int64_t t1 = msg->timestamp.to_ns() + pending_sync_.correction_ns + h.correction_ns;
      pending_sync_.valid = false;
      complete_sync(t1, pending_sync_.t2);
      break;
    }
    case MsgType::DelayResp: {
      if (!master_ || h.source != *master_) return;
      if (msg->requesting != cfg_.self) return;
      if (!pending_req_.sent || pending_req_.seq != h.sequence || !have_ms_) return;
      pending_req_.sent = false;

      const int64_t t3 = pending_req_.t3;
      const int64_t t4 = msg->timestamp.to_ns() - h.correction_ns;
      // Llevar (t2 - t1) al instante t3 usando la deriva estimada.
      double ms_at_t3 = static_cast<double>(last_ms_);
      if (servo_.has_estimate()) ms_at_t3 += servo_.slope() * double(t3 - last_ms_t2_);
      const double delay = (ms_at_t3 + static_cast<double>(t4 - t3)) / 2.0;
      if (delay < -1e6 || delay > 1e8) return;  // fuera de rango: descartar

      delay_hist_[delay_count_ % delay_hist_.size()] = delay;
      ++delay_count_;
      const size_t n = std::min(delay_count_, delay_hist_.size());
      std::array<double, 16> tmp = delay_hist_;
      std::nth_element(tmp.begin(), tmp.begin() + n / 2, tmp.begin() + n);
      path_delay_ns_ = tmp[n / 2];
      have_delay_ = true;
      ++stats_.delay_resps;
      break;
    }
    default:
      break;
  }
}

Slave::Status Slave::status() const {
  Status s = stats_;
  s.master = master_;
  if (master_) {
    auto it = foreign_.find(PortKey{*master_});
    if (it != foreign_.end()) s.grandmaster = it->second.announce.grandmaster;
  }
  s.state = !master_ ? State::Listening : (servo_.locked() ? State::Locked : State::Uncalibrated);
  s.path_delay_ns = path_delay_ns_;
  s.rate_ppm = servo_.rate_ppm();
  s.sigma_ns = servo_.sigma_ns();
  s.last_residual_ns = servo_.last_residual_ns();
  s.samples = servo_.sample_count();
  s.outliers = servo_.outliers_total();
  return s;
}

bool Slave::to_master_time(int64_t local_ns, int64_t& master_ns) const {
  if (!servo_.has_estimate()) return false;
  master_ns = local_ns - servo_.offset_at(local_ns);
  return true;
}

}  // namespace dspaes::ptp
