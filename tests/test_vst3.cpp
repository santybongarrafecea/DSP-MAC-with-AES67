// Busca y carga el plugin VST3 de prueba (DspTestGain) y procesa audio con él.
#include <cmath>
#include <cstdio>
#include <string>

#include "check.hpp"
#include "host/vst3_processor.hpp"
#include "mixer/catalog.hpp"
#include "mixer/mixer.hpp"

using namespace dspaes;

int main() {
  std::vector<std::string> errors;
  const auto found = host::scan_vst3({TEST_VST3_DIR}, &errors);
  for (const auto& e : errors) std::fprintf(stderr, "aviso: %s\n", e.c_str());
  const host::Vst3Info* test = nullptr;
  for (const auto& f : found) {
    if (f.name == "Test Gain Stereo") test = &f;
  }
  CHECK(test != nullptr);
  if (!test) TEST_MAIN_END();
  CHECK(test->vendor == "DSP Tests");

  // Carga directa, mono.
  std::string err;
  auto p = host::Vst3Processor::create(test->path, test->cid, err);
  CHECK(p != nullptr);
  if (!p) {
    std::fprintf(stderr, "%s\n", err.c_str());
    TEST_MAIN_END();
  }
  CHECK(p->prepare(48000, 64, 1, err));
  CHECK(p->latency_samples() == 32);
  std::vector<float> buf(48, 0.8f);
  float* io[1] = {buf.data()};
  p->process(io, 1, 48);
  CHECK(std::fabs(buf[10] - 0.4f) < 1e-5f);  // ganancia por defecto 0,5

  const auto ps = p->params();
  CHECK(ps.size() == 1 && ps[0].name == "Gain");
  CHECK(p->set_param(ps[0].id, 0.25f));
  std::fill(buf.begin(), buf.end(), 0.8f);
  p->process(io, 1, 48);
  CHECK(std::fabs(buf[10] - 0.2f) < 1e-5f);
  CHECK(std::fabs(p->get_param(ps[0].id) - 0.25f) < 1e-6f);
  CHECK(!p->param_text(ps[0].id, 0.25f).empty());

  // Estéreo.
  auto p2 = host::Vst3Processor::create(test->path, test->cid, err);
  CHECK(p2 && p2->prepare(48000, 64, 2, err));
  std::vector<float> l(48, 1.0f), r(48, -1.0f);
  float* io2[2] = {l.data(), r.data()};
  p2->process(io2, 2, 48);
  CHECK(std::fabs(l[0] - 0.5f) < 1e-5f && std::fabs(r[0] + 0.5f) < 1e-5f);

  // Por el catálogo y el mixer, como lo usa la UI: el nombre sale sin "Stereo".
  auto cat = mixer::system_catalog({TEST_VST3_DIR});
  const mixer::CatalogEntry* entry = nullptr;
  for (const auto& e : cat) {
    if (e.format == "VST3" && e.name == "Test Gain") entry = &e;
  }
  CHECK(entry != nullptr);
  if (entry) {
    mixer::Mixer m(2, 2, 48000, 64);
    m.set_catalog(cat);
    CHECK(m.insert(0, 0, entry->id, err));
    const auto info = m.info();
    CHECK(info[0].slots[0].used && info[0].slots[0].latency == 32);
    CHECK(info[0].slots[0].name == "Test Gain");
  }
  TEST_MAIN_END();
}
