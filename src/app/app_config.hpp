// Configuración de audio y MIDI de la app (la que se elige en la ventanita de DSP Server o en
// la UI web). Se guarda en un archivo JSON; los flags de la línea de comandos la pisan.
#pragma once

#include <string>
#include <vector>

#include "util/json.hpp"

namespace dspaes::app {

struct AppConfig {
  // "coreaudio" (placa USB, etc.), "aes67" (red, Dante en modo AES67) o "demo".
  std::string audio = "coreaudio";

  // Core Audio
  std::string device;          // uid de la placa; vacío = salida por defecto de la Mac
  std::string device_name;     // solo para mostrar si la placa no está conectada
  double sample_rate = 48000;
  int buffer = 64;

  // AES67
  std::string iface;                 // en0...
  std::vector<std::string> rx;       // nombres (o parte) de los flujos a recibir
  std::string tx_name = "MacDSP";
  int tx_flows = 2;
  double link_ms = 2.5;

  std::string midi_input;            // vacío = sin MIDI; "*" = todas
  int http_port = 8080;

  util::Json to_json() const;
  static AppConfig from_json(const util::Json& j);
  bool load(const std::string& path, std::string& error);
  bool save(const std::string& path, std::string& error) const;
};

// ~/Library/Application Support/DSP AES67 en macOS, ~/.config/dsp-aes67 en Linux.
std::string support_dir();
std::string default_config_path();
std::string default_state_path();

}  // namespace dspaes::app
