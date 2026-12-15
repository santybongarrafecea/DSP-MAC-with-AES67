// Solo macOS: carga un Audio Unit de Apple (viene con el sistema) y procesa audio con él.
#include <cmath>
#include <vector>

#include "check.hpp"
#include "host/au_processor.hpp"
#include "host/rack.hpp"

using namespace dspaes::host;

int main() {
  const auto list = list_audio_units();
  CHECK(!list.empty());
  std::printf("%zu efectos AU instalados\n", list.size());

  std::string err;
  auto au = AuProcessor::create("AUHipass", err);
  CHECK(au != nullptr);
  if (!au) {
    std::fprintf(stderr, "%s\n", err.c_str());
    TEST_MAIN_END();
  }
  std::printf("Cargado: %s\n", au->name().c_str());
  CHECK(au->prepare(48000.0, 48, 2, err));
  CHECK(!au->params().empty());
  for (const auto& p : au->params()) std::printf("  \"%s\" %g..%g\n", p.name.c_str(), p.min, p.max);

  // Continua en la entrada: un pasa altos la tiene que eliminar.
  std::vector<float> l(48), r(48);
  float* io[2] = {l.data(), r.data()};
  for (int b = 0; b < 400; ++b) {
    std::fill(l.begin(), l.end(), 0.5f);
    std::fill(r.begin(), r.end(), 0.5f);
    au->process(io, 2, 48);
  }
  std::printf("salida tras 400 ms de continua: %g %g\n", l[47], r[47]);
  CHECK(std::fabs(l[47]) < 0.01f && std::fabs(r[47]) < 0.01f);

  // El mismo plugin desde un archivo de rack, con un parámetro por nombre.
  std::vector<StripSpec> specs;
  CHECK(parse_rack("1-2 : au \"AUHipass\" \"cutoff=200\" ; gain -3\n", specs, err));
  Rack rack;
  const bool ok = rack.build(specs, 16, 48000.0, 48, true, err);
  if (!ok) std::fprintf(stderr, "rack: %s\n", err.c_str());
  CHECK(ok);
  TEST_MAIN_END();
}
