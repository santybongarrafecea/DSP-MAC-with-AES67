// Búsqueda de plugins VST3 a prueba de plugins rotos: cada .vst3 se carga en un proceso
// hijo con tiempo límite. Si se cuelga o se cae, se saltea y queda en la lista de fallidos.
// Los resultados se guardan en un caché, así en el próximo arranque solo se escanean los
// plugins nuevos o modificados.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace dspaes::host {

struct ScannedPlugin {
  std::string path, cid, name, vendor;
};

struct ScanFailure {
  std::string path;
  std::string reason;  // "se colgó (más de 20 s)", "se cerró con la señal 11", ...
};

struct ScanOptions {
  std::string self_exe;                 // este ejecutable (se relanza en modo escáner)
  std::vector<std::string> extra_dirs;  // carpetas además de las estándar
  std::string cache_file;               // vacío: sin caché
  bool rescan = false;                  // ignora el caché
  double timeout_s = 20;                // por plugin (Waves puede tardar)
  int parallel = 4;
  std::function<void(const std::string& path, int done, int total)> progress;
};

struct ScanReport {
  std::vector<ScannedPlugin> plugins;
  std::vector<ScanFailure> failed;
  int from_cache = 0;
  int scanned = 0;
};

ScanReport scan_plugins(const ScanOptions& opt);

// Llamar al principio de main(). Si el programa se lanzó como escáner
// ("--scan-vst3-child <ruta>"), escanea, imprime el resultado y devuelve true:
// main debe terminar con *exit_code.
bool run_scan_child_if_requested(int argc, char** argv, int* exit_code);

// Ruta de este ejecutable.
std::string self_executable_path(const char* argv0);

// Ruta del caché por defecto (macOS: ~/Library/Caches/dsp-aes67, Linux: ~/.cache/dsp-aes67).
std::string default_scan_cache_path();

}  // namespace dspaes::host
