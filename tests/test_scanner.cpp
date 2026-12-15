// Escáner fuera de proceso: un plugin que se cuelga y uno que se cae no frenan la
// búsqueda; los resultados quedan en el caché.
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "check.hpp"
#include "host/plugin_scanner.hpp"

using namespace dspaes;

int main(int argc, char** argv) {
  int code = 0;
  if (host::run_scan_child_if_requested(argc, argv, &code)) return code;

  const std::string cache = "test_scan_cache.json";
  std::remove(cache.c_str());
  host::ScanOptions so;
  so.self_exe = host::self_executable_path(argv[0]);
  so.extra_dirs = {TEST_VST3_DIR, TEST_VST3_BAD_DIR};
  so.cache_file = cache;
  so.timeout_s = 3;
  int progress_calls = 0;
  so.progress = [&](const std::string&, int, int) { ++progress_calls; };

  const auto t0 = std::chrono::steady_clock::now();
  auto rep = host::scan_plugins(so);
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  auto check_report = [](const host::ScanReport& r) {
    bool gain = false, hang = false, crash = false;
    for (const auto& p : r.plugins) gain |= p.name == "Test Gain Stereo" && p.vendor == "DSP Tests";
    for (const auto& f : r.failed) {
      std::printf("  salteado: %s: %s\n", f.path.c_str(), f.reason.c_str());
      if (f.path.find("DspTestHang") != std::string::npos) hang = f.reason.find("colgó") != std::string::npos;
      if (f.path.find("DspTestCrash") != std::string::npos) crash = f.reason.find("señal") != std::string::npos;
    }
    CHECK(gain);
    CHECK(hang);
    CHECK(crash);
  };
  check_report(rep);
  CHECK(rep.scanned == 3 && rep.from_cache == 0);
  CHECK(progress_calls == 3);
  CHECK(secs < 10);  // en paralelo: el que se cuelga no frena a los demás

  // Segunda vez: todo sale del caché, sin lanzar procesos.
  auto rep2 = host::scan_plugins(so);
  check_report(rep2);
  CHECK(rep2.scanned == 0 && rep2.from_cache == 3);

  // Forzar re-escaneo.
  so.rescan = true;
  auto rep3 = host::scan_plugins(so);
  CHECK(rep3.scanned == 3);
  std::remove(cache.c_str());
  TEST_MAIN_END();
}
