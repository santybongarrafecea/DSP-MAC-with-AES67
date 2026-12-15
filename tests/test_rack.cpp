#include <cmath>
#include <vector>

#include "check.hpp"
#include "host/rack.hpp"

using namespace dspaes::host;

int main() {
  // Lectura del archivo de rack.
  std::vector<StripSpec> specs;
  std::string err;
  const std::string text =
      "# comentario\n"
      "1-2 : gain -6 ; delay 10   # ganancia y retardo\n"
      "3   : hpf 100\n"
      "\n"
      "4 : au \"Waves: L2 Mono\" \"Threshold=-6\" \"Out Ceiling=-0.3\"\n";
  CHECK(parse_rack(text, specs, err));
  CHECK(specs.size() == 3);
  CHECK(specs[0].first == 0 && specs[0].count == 2 && specs[0].chain.size() == 2);
  CHECK(specs[0].chain[1].type == "delay" && specs[0].chain[1].args[0] == "10");
  CHECK(specs[2].chain[0].args[0] == "Waves: L2 Mono");
  CHECK(specs[2].chain[0].params.size() == 2 && specs[2].chain[0].params[1].first == "Out Ceiling");
  CHECK(std::fabs(specs[2].chain[0].params[0].second + 6.0f) < 1e-6f);

  std::vector<StripSpec> bad;
  CHECK(!parse_rack("1-2 gain 3\n", bad, err));  // falta ':'
  CHECK(err.find("línea 1") != std::string::npos);
  CHECK(!parse_rack("0 : gain 3\n", bad, err));

  // Rack real con procesadores propios: 4 canales.
  std::vector<StripSpec> s2;
  CHECK(parse_rack("1-2 : gain -6 ; delay 10\n3 : hpf 100 \n", s2, err));
  Rack rack;
  CHECK(rack.build(s2, 4, 48000.0, 48, true, err));
  CHECK(rack.total_latency() == 10);

  // Impulso en todos los canales: con compensación, todos salen en la muestra 10.
  std::vector<std::vector<float>> buf(4, std::vector<float>(48, 0.0f));
  for (auto& ch : buf) ch[0] = 1.0f;
  float* io[4] = {buf[0].data(), buf[1].data(), buf[2].data(), buf[3].data()};
  rack.process(io, 4, 48);
  for (int c = 0; c < 4; ++c) {
    int peak = 0;
    for (int i = 1; i < 48; ++i) {
      if (std::fabs(buf[size_t(c)][size_t(i)]) > std::fabs(buf[size_t(c)][size_t(peak)])) peak = i;
    }
    CHECK(peak == 10);
  }
  CHECK(std::fabs(buf[0][10] - 0.5012f) < 1e-3f);  // -6 dB
  CHECK(std::fabs(buf[3][10] - 1.0f) < 1e-6f);     // canal 4 sin cadena: solo retardo

  // El pasa altos elimina la continua.
  HighPassProcessor hpf(100.0f);
  CHECK(hpf.prepare(48000.0, 48, 1, err));
  std::vector<float> dc(48);
  float* p[1] = {dc.data()};
  for (int b = 0; b < 200; ++b) {
    std::fill(dc.begin(), dc.end(), 1.0f);
    hpf.process(p, 1, 48);
  }
  CHECK(std::fabs(dc[47]) < 1e-3f);

  // Parámetros por nombre.
  GainProcessor g(0.0f);
  CHECK(set_param_by_name(g, "ganan", -12.0f, err));
  CHECK(std::fabs(g.get_param(0) + 12.0f) < 1e-6f);
  CHECK(!set_param_by_name(g, "threshold", 1.0f, err));

  // Errores claros.
  Rack r2;
  std::vector<StripSpec> s3;
  parse_rack("1-2 : gain 0\n2 : gain 0\n", s3, err);
  CHECK(!r2.build(s3, 4, 48000.0, 48, true, err));
  CHECK(err.find("dos cadenas") != std::string::npos);
#if !defined(__APPLE__)
  std::vector<StripSpec> s4;
  parse_rack("1 : au \"Waves: L2 Mono\"\n", s4, err);
  CHECK(!r2.build(s4, 4, 48000.0, 48, true, err));
  CHECK(err.find("macOS") != std::string::npos);
#endif
  TEST_MAIN_END();
}
