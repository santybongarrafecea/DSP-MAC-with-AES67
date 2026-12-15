// Placas de audio por Core Audio (USB, Thunderbolt, la de la Mac, dispositivos agregados).
// Alternativa a AES67: el mismo mixer, pero el reloj y las entradas/salidas vienen de la placa.
// En Linux no hay Core Audio: list_audio_devices() devuelve vacío y start() falla.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "engine/aes67_engine.hpp"  // ProcessFn

namespace dspaes::engine {

struct AudioDeviceInfo {
  std::string uid;    // identificador estable (no cambia al reconectar)
  std::string name;
  int inputs = 0;
  int outputs = 0;
  double rate = 0;                 // frecuencia actual
  std::vector<double> rates;       // frecuencias que acepta
  uint32_t min_buffer = 0, max_buffer = 0;
  bool is_default = false;         // salida por defecto del sistema
};

bool coreaudio_supported();
std::vector<AudioDeviceInfo> list_audio_devices();

struct CoreAudioConfig {
  std::string device;          // uid o parte del nombre; vacío = salida por defecto
  double sample_rate = 48000;
  uint32_t buffer = 64;        // muestras por bloque
};

struct CoreAudioStats {
  bool running = false;
  std::string device;
  double rate = 0;
  uint32_t buffer = 0;
  int inputs = 0, outputs = 0;
  uint64_t callbacks = 0;
  uint64_t overloads = 0;          // la placa avisó que el audio llegó tarde (clicks)
  double input_latency_ms = 0;     // placa + buffer, según lo que informa el driver
  double output_latency_ms = 0;
  double round_trip_ms() const { return input_latency_ms + output_latency_ms; }
};

class CoreAudioEngine {
 public:
  CoreAudioEngine();
  ~CoreAudioEngine();
  CoreAudioEngine(const CoreAudioEngine&) = delete;
  CoreAudioEngine& operator=(const CoreAudioEngine&) = delete;

  // process recibe tantas entradas y salidas como tenga la placa.
  bool start(const CoreAudioConfig& cfg, ProcessFn process, std::string& error);
  void stop();
  CoreAudioStats stats() const;
  int input_channels() const;
  int output_channels() const;
  std::string device_name() const;

  struct Impl;

 private:
  Impl* impl_ = nullptr;
};

}  // namespace dspaes::engine
