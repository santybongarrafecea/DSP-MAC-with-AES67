#include "engine/aes67_engine.hpp"

#include <arpa/inet.h>
#include <poll.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>

#include "aes67/l24.hpp"
#include "aes67/media_clock.hpp"
#include "aes67/rtp.hpp"
#include "net/local_clock.hpp"

namespace dspaes::engine {

namespace {
constexpr uint32_t kRate = 48000;
constexpr uint32_t kFrames = 48;  // 1 ms: paquete AES67 de Dante y período del motor
constexpr int64_t kPeriodNs = 1000000;

std::string gmid_string(const ptp::ClockIdentity& id) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X", id.bytes[0],
                id.bytes[1], id.bytes[2], id.bytes[3], id.bytes[4], id.bytes[5], id.bytes[6],
                id.bytes[7]);
  return buf;
}
}  // namespace

Aes67Engine::Aes67Engine() = default;
Aes67Engine::~Aes67Engine() { stop(); }

bool Aes67Engine::start(const EngineConfig& cfg, ProcessFn process, std::string& error) {
  if (running_) {
    error = "el motor ya está corriendo";
    return false;
  }
  cfg_ = cfg;
  process_ = std::move(process);
  const auto iface = net::lookup_interface(cfg.iface);
  if (!iface) {
    error = "no encuentro una IPv4 en la interfaz " + cfg.iface;
    return false;
  }
  iface_ = *iface;

  // PTP
  ptp::Slave::Config pcfg;
  pcfg.domain = cfg.ptp_domain;
  std::random_device rd;
  if (iface_.mac && *iface_.mac != std::array<uint8_t, 6>{}) {
    pcfg.self.clock = ptp::ClockIdentity::from_mac(*iface_.mac);
  } else {
    for (auto& b : pcfg.self.clock.bytes) b = uint8_t(rd());
  }
  pcfg.self.port = 1;
  slave_ = std::make_unique<ptp::Slave>(pcfg);
  if (!ptp_sockets_.open(iface_, cfg.multicast_loop, error)) return false;

  // Recepción
  rx_.clear();
  in_channels_ = 0;
  for (const auto& d : cfg.rx) {
    if (d.sample_rate != kRate || d.frames_per_packet() == 0) {
      error = "el flujo '" + d.name + "' no es de 48 kHz";
      return false;
    }
    auto f = std::make_unique<RxFlow>();
    f->desc = d;
    f->buffer = std::make_unique<aes67::RxBuffer>(d.channels);
    if (!f->socket.open_receiver(iface_, d.group_ip, d.port, cfg.multicast_loop, error)) {
      error = "flujo '" + d.name + "': " + error;
      return false;
    }
    in_channels_ += d.channels;
    rx_.push_back(std::move(f));
  }

  // Envío
  tx_.clear();
  tx_desc_.clear();
  out_channels_ = cfg.tx_flows * cfg.tx_channels_per_flow;
  uint32_t base = net::parse_ipv4(cfg.tx_group_base);
  if (!base) {
    const uint8_t last = uint8_t(ntohl(iface_.ipv4_be) & 0xFF);
    base = net::parse_ipv4("239.69." + std::to_string(last) + ".101");
  }
  std::mt19937 rng(rd());
  for (int i = 0; i < cfg.tx_flows; ++i) {
    auto f = std::make_unique<TxFlow>();
    aes67::StreamDesc& d = f->desc;
    d.name = cfg.tx_name + " " + std::to_string(i * cfg.tx_channels_per_flow + 1) + "-" +
             std::to_string((i + 1) * cfg.tx_channels_per_flow);
    d.session_id = rng();
    d.session_version = 1;
    d.origin_ip = net::format_ipv4(iface_.ipv4_be);
    d.group_ip = net::format_ipv4(htonl(ntohl(base) + uint32_t(i)));
    d.port = cfg.tx_port;
    d.ttl = 32;
    d.channels = cfg.tx_channels_per_flow;
    d.ptp_domain = cfg.ptp_domain;
    d.media_offset = 0;
    if (!f->socket.open_sender(iface_, d.group_ip, d.port, d.ttl, 34 /* AF41 */,
                               cfg.multicast_loop, error)) {
      return false;
    }
    f->seq = uint16_t(rng());
    f->ssrc = rng();
    tx_desc_.push_back(d);
    tx_.push_back(std::move(f));
  }
  if (cfg.announce_sap) {
    if (!sap_socket_.open_sender(iface_, aes67::kSapGroup, aes67::kSapPort, 32, 0,
                                 cfg.multicast_loop, error)) {
      return false;
    }
    sap_hashes_.clear();
    for (size_t i = 0; i < tx_.size(); ++i) sap_hashes_.push_back(uint16_t(rng()));
  }

  running_ = true;
  threads_.emplace_back(&Aes67Engine::ptp_loop, this);
  threads_.emplace_back(&Aes67Engine::rx_loop, this);
  if (cfg.announce_sap) threads_.emplace_back(&Aes67Engine::sap_loop, this);
  threads_.emplace_back(&Aes67Engine::audio_loop, this);
  return true;
}

void Aes67Engine::stop() {
  if (!running_.exchange(false)) return;
  for (auto& t : threads_) t.join();
  threads_.clear();
  if (cfg_.announce_sap) send_sap(true);
}

void Aes67Engine::ptp_loop() {
  uint8_t buf[1500];
  while (running_) {
    pollfd fds[2] = {{ptp_sockets_.event_fd(), POLLIN, 0}, {ptp_sockets_.general_fd(), POLLIN, 0}};
    ::poll(fds, 2, 20);
    std::lock_guard<std::mutex> lock(ptp_mutex_);
    if (fds[0].revents & POLLIN) {
      while (auto p = ptp_sockets_.receive(ptp_sockets_.event_fd(), buf, sizeof buf)) {
        if (auto req = slave_->on_event(buf, p->length, p->rx_local_ns)) {
          const int64_t t3 = net::local_now_ns();
          if (ptp_sockets_.send_event(req->data(), req->size())) slave_->delay_req_sent(t3);
        }
      }
    }
    if (fds[1].revents & POLLIN) {
      while (auto p = ptp_sockets_.receive(ptp_sockets_.general_fd(), buf, sizeof buf)) {
        slave_->on_general(buf, p->length, p->rx_local_ns);
      }
    }
    slave_->tick(net::local_now_ns());
    model_ = slave_->clock_model();
  }
}

void Aes67Engine::rx_loop() {
  std::vector<pollfd> fds;
  for (auto& f : rx_) fds.push_back({f->socket.fd(), POLLIN, 0});
  uint8_t buf[2048];
  while (running_) {
    if (fds.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    ::poll(fds.data(), fds.size(), 20);
    for (size_t i = 0; i < fds.size(); ++i) {
      if (!(fds[i].revents & POLLIN)) continue;
      RxFlow& f = *rx_[i];
      long n;
      while ((n = f.socket.receive(buf, sizeof buf)) > 0) {
        const auto pkt = aes67::parse_rtp(buf, size_t(n));
        if (!pkt || pkt->header.payload_type != f.desc.payload_type) continue;
        const size_t frame_bytes = size_t(f.desc.channels) * size_t(f.desc.bits / 8);
        if (frame_bytes == 0 || pkt->payload_length % frame_bytes != 0) continue;
        f.buffer->write(pkt->header.timestamp, pkt->payload,
                        uint32_t(pkt->payload_length / frame_bytes), f.desc.bits);
      }
    }
  }
}

void Aes67Engine::send_sap(bool deletion) {
  std::string gmid;
  {
    std::lock_guard<std::mutex> lock(ptp_mutex_);
    const auto st = slave_->status();
    if (st.grandmaster) gmid = gmid_string(*st.grandmaster);
  }
  for (size_t i = 0; i < tx_desc_.size(); ++i) {
    aes67::StreamDesc d = tx_desc_[i];
    if (!gmid.empty()) d.ptp_gmid = gmid;
    if (!deletion && d.ptp_gmid.empty()) continue;  // sin master todavía: no anunciar
    aes67::SapMessage m;
    m.deletion = deletion;
    m.hash = sap_hashes_[i];
    m.origin_be = iface_.ipv4_be;
    m.sdp = aes67::to_sdp(d);
    const auto bytes = aes67::build_sap(m);
    sap_socket_.send(bytes.data(), bytes.size());
  }
}

void Aes67Engine::sap_loop() {
  while (running_) {
    send_sap(false);
    // Cada 5 s: en una red local es tráfico mínimo y los flujos aparecen rápido.
    const int wait_ms = 5000;
    for (int waited = 0; waited < wait_ms && running_; waited += 100) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

void Aes67Engine::audio_loop() {
  realtime_ = net::make_current_thread_realtime(kPeriodNs);

  std::vector<std::vector<float>> in_store(static_cast<size_t>(in_channels_), std::vector<float>(kFrames));
  std::vector<std::vector<float>> out_store(static_cast<size_t>(out_channels_), std::vector<float>(kFrames));
  std::vector<float*> in_ptr, out_ptr;
  for (auto& v : in_store) in_ptr.push_back(v.data());
  for (auto& v : out_store) out_ptr.push_back(v.data());
  std::vector<uint8_t> packet(aes67::kRtpHeaderLength +
                              size_t(kFrames) * size_t(cfg_.tx_channels_per_flow) * 3);

  ptp::Servo::Model model;
  auto refresh_model = [&] {
    std::unique_lock<std::mutex> lock(ptp_mutex_, std::try_to_lock);
    if (lock.owns_lock()) model = model_;
  };

  // Esperar a tener reloj.
  while (running_) {
    refresh_model();
    if (model.valid) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  auto now_samples = [&] {
    return aes67::ptp_ns_to_samples(model.master_at(net::local_now_ns()), kRate);
  };
  uint64_t S = (now_samples() / kFrames + 2) * kFrames;

  while (running_) {
    refresh_model();
    if (!model.valid) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    const int64_t wake_local = model.local_at(aes67::samples_to_ptp_ns(S, kRate));
    net::sleep_until_local_ns(wake_local);

    const int64_t late_ns = net::local_now_ns() - wake_local;
    if (late_ns > 500000) late_wakeups_.fetch_add(1, std::memory_order_relaxed);
    if (late_ns > max_wake_late_ns_.load(std::memory_order_relaxed)) {
      max_wake_late_ns_.store(late_ns, std::memory_order_relaxed);
    }
    if (late_ns > 20 * kPeriodNs || late_ns < -20 * kPeriodNs) {
      // Salto grande (cambio de master, el sistema se durmió...): realinear.
      resyncs_.fetch_add(1, std::memory_order_relaxed);
      S = (now_samples() / kFrames + 2) * kFrames;
      continue;
    }

    // Entrada: muestras capturadas link_offset antes de ahora.
    const uint64_t in_start = S - cfg_.link_offset_frames - kFrames;
    size_t ch = 0;
    for (auto& f : rx_) {
      const uint32_t ts = aes67::rtp_timestamp(in_start, f->desc.media_offset);
      const uint32_t miss = f->buffer->read(ts, kFrames, &in_ptr[ch]);
      if (miss) f->missing.fetch_add(miss, std::memory_order_relaxed);
      ch += size_t(f->desc.channels);
    }

    for (auto& v : out_store) std::fill(v.begin(), v.end(), 0.0f);
    if (process_) {
      process_(in_ptr.data(), in_channels_, out_ptr.data(), out_channels_, kFrames, in_start);
    }

    // Salida: el paquete representa las muestras [S, S + 48).
    const size_t cpf = size_t(cfg_.tx_channels_per_flow);
    for (size_t i = 0; i < tx_.size(); ++i) {
      TxFlow& f = *tx_[i];
      aes67::RtpHeader h;
      h.payload_type = f.desc.payload_type;
      h.sequence = f.seq++;
      h.timestamp = aes67::rtp_timestamp(S, f.desc.media_offset);
      h.ssrc = f.ssrc;
      aes67::write_rtp_header(h, packet.data());
      uint8_t* p = packet.data() + aes67::kRtpHeaderLength;
      for (uint32_t n = 0; n < kFrames; ++n) {
        for (size_t c = 0; c < cpf; ++c) {
          aes67::float_to_l24(out_ptr[i * cpf + c][n], p);
          p += 3;
        }
      }
      if (f.socket.send(packet.data(), packet.size())) {
        tx_packets_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    ticks_.fetch_add(1, std::memory_order_relaxed);
    S += kFrames;
  }
}

EngineStats Aes67Engine::stats() const {
  EngineStats s;
  if (slave_) {
    std::lock_guard<std::mutex> lock(ptp_mutex_);
    s.ptp = slave_->status();
  }
  s.running = running_;
  s.realtime = realtime_;
  s.ticks = ticks_;
  s.late_wakeups = late_wakeups_;
  s.resyncs = resyncs_;
  s.max_wake_late_us = double(max_wake_late_ns_.load()) / 1e3;
  s.tx_packets = tx_packets_;
  for (const auto& f : rx_) {
    EngineStats::Rx r;
    r.name = f->desc.name;
    r.packets = f->buffer->packets();
    r.late_packets = f->buffer->late_packets();
    r.missing_frames = f->missing;
    r.margin_frames = f->buffer->margin_frames();
    s.rx.push_back(r);
  }
  return s;
}

}  // namespace dspaes::engine
