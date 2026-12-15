// au-list: lista los efectos Audio Unit instalados (incluye Waves) y sus parámetros.
//   ./au-list                     lista todos
//   ./au-list Waves               filtra por nombre
//   ./au-list --params "CLA-76"   muestra parámetros y latencia de un plugin

#include <cstdio>
#include <string>

#include "host/au_processor.hpp"

using namespace dspaes::host;

int main(int argc, char** argv) {
  if (argc >= 3 && std::string(argv[1]) == "--params") {
    std::string err;
    auto au = AuProcessor::create(argv[2], err);
    if (!au) {
      std::fprintf(stderr, "%s\n", err.c_str());
      return 1;
    }
    for (int ch : {2, 1}) {
      if (au->prepare(48000.0, 48, ch, err)) {
        std::printf("%s (%d canal%s), latencia %u muestras (%.2f ms)\n", au->name().c_str(), ch,
                    ch == 1 ? "" : "es", au->latency_samples(), au->latency_samples() / 48.0);
        for (const auto& p : au->params()) {
          std::printf("  [%u] \"%s\"  %g .. %g  (actual %g)\n", p.id, p.name.c_str(), p.min, p.max,
                      au->get_param(p.id));
        }
        return 0;
      }
      au = AuProcessor::create(argv[2], err);
    }
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  const std::string filter = argc >= 2 ? argv[1] : "";
  int n = 0;
  for (const auto& info : list_audio_units()) {
    if (!filter.empty() && info.name.find(filter) == std::string::npos) continue;
    std::printf("%s   (%s %s %s)\n", info.name.c_str(), info.type.c_str(), info.subtype.c_str(),
                info.manufacturer.c_str());
    ++n;
  }
  std::printf("%d plugins\n", n);
  return 0;
}
