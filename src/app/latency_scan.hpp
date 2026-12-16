// Medición de la latencia de cada plugin, antes de insertarlo: se carga cada uno una vez en
// un proceso aparte (uno roto no tira abajo el programa), se le pregunta su latencia y se
// guarda. Es una referencia: el valor real puede cambiar con los ajustes del plugin.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "mixer/catalog.hpp"
#include "util/json.hpp"

namespace dspaes::app {

struct LatencyScanOptions {
  std::string self_exe;   // este ejecutable (se relanza en modo medidor)
  double sample_rate = 48000;
  uint32_t max_frames = 48;
  double timeout_s = 30;  // por plugin (Waves puede tardar en abrir)
  int parallel = 3;
  std::function<void(int done, int total)> progress;
  const std::atomic<bool>* cancel = nullptr;
};

// Mide los plugins de la lista. Devuelve {id: {"samples": n}} o {id: {"error": "..."}}.
// measure_here: para los que se pueden medir en este mismo proceso (propios y demo); si
// devuelve false, se miden en el proceso aparte.
util::Json measure_latencies(const std::vector<mixer::CatalogEntry>& entries, const LatencyScanOptions& opt,
                             const std::function<bool(const mixer::CatalogEntry&, util::Json&)>& measure_here);

// Llamar al principio: si el programa se lanzó como medidor ("--latency-child <rate> <frames>"),
// atiende los pedidos por stdin y devuelve true; terminar con *exit_code.
bool run_latency_child_if_requested(int argc, char** argv, int* exit_code);

// Archivo con las últimas mediciones: {"sample_rate", "measured_at", "plugins": {...}}.
std::string default_latency_path();
bool load_latencies(const std::string& path, util::Json& out);
bool save_latencies(const std::string& path, const util::Json& data);

}  // namespace dspaes::app
