// Motor de audio AES67: recibe flujos, llama al procesamiento cada 1 ms al ritmo
// del reloj PTP y envía los flujos de salida. Es el "interior" del host DSP: en la
// fase 3 el procesamiento será la cadena de plugins.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aes67/rx_buffer.hpp"
#include "aes67/sdp.hpp"
#include "net/ptp_sockets.hpp"
#include "net/udp_multicast.hpp"
#include "ptp/slave.hpp"

namespace dspaes::engine {

struct EngineConfig {
  std::string iface;
  bool multicast_loop = false;          // solo para pruebas en una misma máquina
  uint8_t ptp_domain = 0;
  uint32_t link_offset_frames = 120;    // buffer de recepción: 120 = 2,5 ms a 48 kHz
  std::vector<aes67::StreamDesc> rx;    // flujos a recibir (por ejemplo, salidas de la CL5)
  int tx_flows = 2;                     // 2 flujos de 8 = 16 salidas
  int tx_channels_per_flow = 8;         // Dante en AES67 acepta hasta 8 por flujo
  std::string tx_name = "MacDSP";
  std::string tx_group_base;            // vacío: 239.69.<último octeto IP>.101, .102...
  uint16_t tx_port = 5004;
  bool announce_sap = true;
};

// in[c][i], out[c][i]; sample_time = posición PTP (en muestras) de la primera muestra de entrada.
using ProcessFn = std::function<void(const float* const* in, int in_channels, float* const* out,
                                     int out_channels, uint32_t frames, uint64_t sample_time)>;

struct EngineStats {
  ptp::Slave::Status ptp;
  bool running = false;
  bool realtime = false;
  uint64_t ticks = 0;
  uint64_t late_wakeups = 0;     // el hilo de audio despertó más de 0,5 ms tarde
  uint64_t resyncs = 0;          // tanto atraso que hubo que saltar
  double max_wake_late_us = 0;
  uint64_t tx_packets = 0;
  struct Rx {
    std::string name;
    uint64_t packets = 0;
    uint64_t late_packets = 0;
    uint64_t missing_frames = 0;
    int32_t margin_frames = 0;
  };
  std::vector<Rx> rx;
};

class Aes67Engine {
 public:
  Aes67Engine();
  ~Aes67Engine();

  bool start(const EngineConfig& cfg, ProcessFn process, std::string& error);
  void stop();
  EngineStats stats() const;
  // SDP de los flujos que envía este equipo (para revisar o cargar a mano).
  std::vector<aes67::StreamDesc> tx_streams() const { return tx_desc_; }
  int input_channels() const { return in_channels_; }
  int output_channels() const { return out_channels_; }

 private:
  struct RxFlow {
    aes67::StreamDesc desc;
    std::unique_ptr<aes67::RxBuffer> buffer;
    net::UdpMulticast socket;
    std::atomic<uint64_t> missing{0};
  };
  struct TxFlow {
    aes67::StreamDesc desc;
    net::UdpMulticast socket;
    uint16_t seq = 0;
    uint32_t ssrc = 0;
  };

  void ptp_loop();
  void rx_loop();
  void sap_loop();
  void audio_loop();
  void send_sap(bool deletion);

  EngineConfig cfg_;
  ProcessFn process_;
  net::InterfaceInfo iface_;
  std::unique_ptr<ptp::Slave> slave_;
  net::PtpSockets ptp_sockets_;
  mutable std::mutex ptp_mutex_;
  ptp::Servo::Model model_;  // protegido por ptp_mutex_

  std::vector<std::unique_ptr<RxFlow>> rx_;
  std::vector<std::unique_ptr<TxFlow>> tx_;
  std::vector<aes67::StreamDesc> tx_desc_;
  net::UdpMulticast sap_socket_;
  std::vector<uint16_t> sap_hashes_;
  int in_channels_ = 0;
  int out_channels_ = 0;

  std::atomic<bool> running_{false};
  std::atomic<bool> realtime_{false};
  std::atomic<uint64_t> ticks_{0}, late_wakeups_{0}, resyncs_{0}, tx_packets_{0};
  std::atomic<int64_t> max_wake_late_ns_{0};
  std::vector<std::thread> threads_;
};

}  // namespace dspaes::engine
