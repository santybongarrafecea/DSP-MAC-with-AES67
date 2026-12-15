// Solo macOS: abre la ventana de un Audio Unit de Apple, la transmite y le manda un clic.
#include <cstdio>
#include <memory>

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

  int step = 0;
  bool got_frame = false;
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
        if (host::take_editor_frame(p.get(), f)) {
          got_frame = !f.jpeg.empty() && f.width > 0;
          std::printf("cuadro: %zu bytes, %dx%d\n", f.jpeg.size(), f.width, f.height);
        }
        host::EditorInput in;
        in.type = "down";
        in.x = 20;
        in.y = 20;
        CHECK(host::send_editor_input(p.get(), in));
        in.type = "up";
        CHECK(host::send_editor_input(p.get(), in));
        if (got_frame || step > 8) {
          host::stop_editor_stream(p.get());
          host::close_editor(p.get());
          CHECK(!host::is_editor_open(p.get()));
          return false;
        }
        return true;
      },
      true);
  // En CI puede no haber permiso de grabación de pantalla ni pantalla real: el cuadro es
  // deseable pero no obligatorio.
  if (!got_frame) std::printf("aviso: no llegó ningún cuadro de la ventana\n");
  TEST_MAIN_END();
}
