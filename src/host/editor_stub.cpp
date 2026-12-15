// Sin ventanas (Linux): los plugins se manejan solo desde el panel de parámetros web.
#if !defined(__APPLE__)

#include <chrono>
#include <thread>

#include "host/editor.hpp"

namespace dspaes::host {

bool editor_supported() { return false; }
bool open_editor(const std::shared_ptr<Processor>&, const std::string&, std::string& error) {
  error = "la ventana del plugin solo se puede abrir en macOS";
  return false;
}
void close_editor(const Processor*) {}
bool is_editor_open(const Processor*) { return false; }
void close_editors_not_in(const std::vector<const Processor*>&) {}
void set_editor_closed_callback(std::function<void()>) {}
void run_on_main(const std::function<void()>& fn) { fn(); }
void run_main_loop(const std::function<bool()>& each_second, bool, const std::function<void()>& on_start, bool) {
  if (on_start) on_start();
  while (each_second()) std::this_thread::sleep_for(std::chrono::seconds(1));
}
bool start_editor_stream(const Processor*, int, int, float, std::string& error) {
  error = "la ventana del plugin solo se puede abrir en macOS";
  return false;
}
void stop_editor_stream(const Processor*) {}
bool take_editor_frame(const Processor*, EditorFrame&) { return false; }
bool send_editor_input(const Processor*, const EditorInput&) { return false; }
bool find_editor_control(const Processor*, double&, double&, double&) { return false; }

}  // namespace dspaes::host

#endif
