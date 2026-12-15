// Solo macOS: abre la ventana de un Audio Unit de Apple, la transmite y, como haría el
// navegador, arrastra un slider de la ventana para comprobar que el parámetro cambia.
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "check.hpp"
#include "host/au_processor.hpp"
#include "host/editor.hpp"

using namespace dspaes;

int main() {
  std::string err;
  std::shared_ptr<host::Processor> p(host::AuProcessor::create("AUHipass", err).release());
  CHECK(p != nullptr);
  if (!p) TEST_MAIN_END();
  CHECK(p->prepare(48000, 64, 1, err));

  auto values = [&] {
    std::vector<float> v;
    for (const auto& i : p->params()) v.push_back(p->get_param(i.id));
    return v;
  };
  std::vector<float> before;
  int step = 0;
  bool got_frame = false, dragged = false, changed = false;
  host::run_main_loop(
      [&]() -> bool {
        ++step;
        if (step == 1) {
          CHECK(host::open_editor(p, "AUHipass · test", err));
          if (!err.empty()) std::fprintf(stderr, "open_editor: %s\n", err.c_str());
          CHECK(host::is_editor_open(p.get()));
          CHECK(host::start_editor_stream(p.get(), 10, 640, 0.6f, err));
          return true;
        }
        host::EditorFrame f;
        if (host::take_editor_frame(p.get(), f) && !got_frame) {
          got_frame = !f.jpeg.empty() && f.width > 0;
          std::printf("cuadro: %zu bytes, %dx%d\n", f.jpeg.size(), f.width, f.height);
        }
        if (step == 2) {
          // Arrastrar el primer slider de punta a punta: abajo, varios arrastres, arriba.
          double x = 0, y = 0, w = 0;
          if (host::find_editor_control(p.get(), x, y, w)) {
            before = values();
            std::printf("slider en x=%.0f y=%.0f ancho %.0f\n", x, y, w);
            host::EditorInput in;
            in.type = "down";
            in.x = x + 4;
            in.y = y;
            CHECK(host::send_editor_input(p.get(), in));
            for (int k = 1; k <= 10; ++k) {
              in.type = "drag";
              in.x = x + 4 + (w - 8) * k / 10.0;
              CHECK(host::send_editor_input(p.get(), in));
            }
            in.type = "up";
            CHECK(host::send_editor_input(p.get(), in));
            dragged = true;
          } else {
            std::printf("aviso: la ventana no tiene un NSSlider para probar el arrastre\n");
          }
          return true;
        }
        if (dragged && !changed) {
          const auto after = values();
          for (size_t i = 0; i < after.size() && i < before.size(); ++i)
            if (std::fabs(after[i] - before[i]) > 1e-4f) changed = true;
          if (changed) std::printf("el arrastre cambió un parámetro\n");
        }
        if ((got_frame && (changed || !dragged)) || step > 8) {
          host::stop_editor_stream(p.get());
          host::close_editor(p.get());
          CHECK(!host::is_editor_open(p.get()));
          return false;
        }
        return true;
      },
      true);
  // En CI puede no haber permiso de grabación de pantalla: el cuadro es deseable, no obligatorio.
  if (!got_frame) std::printf("aviso: no llegó ningún cuadro de la ventana\n");
  if (dragged) CHECK(changed);
  TEST_MAIN_END();
}
