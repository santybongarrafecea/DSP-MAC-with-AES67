// Esclavo PTPv2 E2E independiente del transporte.
//
// Recibe paquetes ya leídos con su timestamp local de recepción y devuelve
// los Delay_Req que hay que enviar. Así se puede probar con un master simulado
// sin sockets, y el mismo código corre en macOS y Linux.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>

#include "ptp/messages.hpp"
#include "ptp/servo.hpp"

namespace dspaes::ptp {

class Slave {
 public:
  struct Config {
    uint8_t domain = 0;  // Dante en modo AES67 sin DDM usa dominio 0
    PortIdentity self;
    int64_t delay_req_interval_ns = 1000000000LL;
    int64_t min_announce_timeout_ns = 1500000000LL;
    Servo::Config servo;
  };

  enum class State { Listening, Uncalibrated, Locked };

  struct Status {
    State state = State::Listening;
    std::optional<PortIdentity> master;
    std::optional<ClockIdentity> grandmaster;
    double path_delay_ns = 0;
    double rate_ppm = 0;
    double sigma_ns = 0;
    double last_residual_ns = 0;
    size_t samples = 0;
    uint64_t outliers = 0;
    uint64_t syncs = 0;
    uint64_t delay_resps = 0;
    uint64_t master_changes = 0;
  };

  explicit Slave(Config cfg);

  // Paquete del puerto 319 (Sync / Delay_Req de otros). rx_local_ns = timestamp de recepción.
  // Si devuelve bytes, el llamador debe enviarlos al puerto 319 y luego llamar a
  // delay_req_sent() con el instante local tomado justo antes de enviar.
  std::optional<std::array<uint8_t, kDelayReqLength>> on_event(const uint8_t* data, size_t len,
                                                                int64_t rx_local_ns);
  void delay_req_sent(int64_t tx_local_ns);
  // Paquete del puerto 320 (Announce / Follow_Up / Delay_Resp).
  void on_general(const uint8_t* data, size_t len, int64_t now_local_ns);
  // Llamar periódicamente: expira masters que dejaron de anunciarse.
  void tick(int64_t now_local_ns);

  Status status() const;
  // Convierte un instante local a tiempo PTP del master (ns). Falso si no hay estimación.
  bool to_master_time(int64_t local_ns, int64_t& master_ns) const;
  Servo::Model clock_model() const { return servo_.model(); }

 private:
  struct Foreign {
    AnnounceBody announce;
    int64_t last_seen = 0;
    int64_t timeout_ns = 0;
  };
  struct PendingSync {
    uint16_t seq = 0;
    int64_t t2 = 0;
    int64_t correction_ns = 0;
    bool valid = false;
  };
  struct PendingDelayReq {
    uint16_t seq = 0;
    int64_t t3 = 0;
    bool sent = false;
  };

  void select_master(int64_t now);
  void reset_sync_state();
  void complete_sync(int64_t t1, int64_t t2);
  bool better(const Foreign& a, const PortIdentity& pa, const Foreign& b,
              const PortIdentity& pb) const;
  std::optional<std::array<uint8_t, kDelayReqLength>> maybe_delay_req(int64_t now);

  struct PortKey {
    PortIdentity id;
    bool operator<(const PortKey& o) const {
      if (id.clock != o.id.clock) return id.clock < o.id.clock;
      return id.port < o.id.port;
    }
  };

  Config cfg_;
  Servo servo_;
  std::map<PortKey, Foreign> foreign_;
  std::optional<PortIdentity> master_;
  PendingSync pending_sync_;
  PendingDelayReq pending_req_;
  uint16_t next_req_seq_ = 0;
  int64_t last_req_time_ = 0;
  bool have_req_time_ = false;

  // Última diferencia t2 - t1 (local - master + delay) para calcular el delay.
  bool have_ms_ = false;
  int64_t last_ms_ = 0;
  int64_t last_ms_t2_ = 0;

  bool have_delay_ = false;
  double path_delay_ns_ = 0;
  std::array<double, 16> delay_hist_{};
  size_t delay_count_ = 0;

  Status stats_;
};

}  // namespace dspaes::ptp
