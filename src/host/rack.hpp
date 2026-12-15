// Rack: cadenas de procesadores por canal o por par de canales.
//
// Archivo de rack (una línea por cadena; "#" comenta):
//   1-2 : au "Waves: CLA-76 Stereo" "Input=-6" ; gain -3
//   3   : hpf 80 ; au "Waves: Renaissance Compressor Mono"
// Los canales que no aparecen pasan sin procesar. Si las cadenas tienen distinta
// latencia, se retrasan las demás para que todo salga alineado (importante en FOH
// cuando señales procesadas y sin procesar se suman en la consola).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "host/builtin.hpp"
#include "host/processor.hpp"

namespace dspaes::host {

struct StripSpec {
  int first = 0;   // canal 0-based
  int count = 1;
  struct Item {
    std::string type;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, float>> params;  // "Nombre=valor"
  };
  std::vector<Item> chain;
};

// Lee el texto del rack. Devuelve false y el error con número de línea si algo está mal.
bool parse_rack(const std::string& text, std::vector<StripSpec>& out, std::string& error);

class Rack {
 public:
  struct Strip {
    int first = 0, count = 1;
    std::vector<std::unique_ptr<Processor>> chain;
    uint32_t latency = 0;
  };

  // Crea y prepara todos los procesadores. channels = cantidad de canales del motor.
  bool build(const std::vector<StripSpec>& specs, int channels, double sample_rate,
             uint32_t max_frames, bool compensate_latency, std::string& error);

  // Hilo de audio: procesa en el lugar los `channels` canales de io.
  void process(float* const* io, int channels, uint32_t frames);

  uint32_t total_latency() const { return max_latency_; }
  const std::vector<Strip>& strips() const { return strips_; }
  std::vector<Strip>& strips() { return strips_; }

 private:
  std::vector<Strip> strips_;
  std::vector<std::unique_ptr<DelayProcessor>> comp_;  // uno por canal (o nulo)
  uint32_t max_latency_ = 0;
};

}  // namespace dspaes::host
