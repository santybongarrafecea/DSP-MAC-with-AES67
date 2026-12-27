// Solo macOS: carga un Audio Unit de Apple (viene con el sistema) y procesa audio con él.
#include <cmath>
#include <vector>

#include "check.hpp"
#include "control/tempo_sync.hpp"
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

  // Tempo general: el delay time del AUDelay de Apple se ofrece y toma el tiempo justo.
  auto dly = AuProcessor::create("AUDelay", err);
  CHECK(dly && dly->prepare(48000.0, 48, 2, err));
  if (dly) {
    using namespace dspaes::control;
    dly->set_tempo(100);
    bool found = false;
    for (const auto& p : dly->params()) {
      const auto k = time_kind(*dly, p);
      std::printf("  \"%s\" %g..%g %s, texto \"%s\", tipo %d\n", p.name.c_str(), p.min, p.max, p.unit.c_str(),
                  dly->param_text(p.id, p.def).c_str(), int(k));
      if (k != TimeKind::Delay) continue;
      found = true;
      const auto m = match_time(*dly, p, 450);
      CHECK(m && m->factor == 1);
      if (m) CHECK(dly->set_param(p.id, m->value));
      const auto ms = value_ms(*dly, p, dly->get_param(p.id));
      CHECK(ms && std::fabs(*ms - 450) < 2);
    }
    CHECK(found);
  }

  // El mismo plugin desde un archivo de rack, con un parámetro por nombre.
  std::vector<StripSpec> specs;
  CHECK(parse_rack("1-2 : au \"AUHipass\" \"cutoff=200\" ; gain -3\n", specs, err));
  Rack rack;
  const bool ok = rack.build(specs, 16, 48000.0, 48, true, err);
  if (!ok) std::fprintf(stderr, "rack: %s\n", err.c_str());
  CHECK(ok);
  TEST_MAIN_END();
}
