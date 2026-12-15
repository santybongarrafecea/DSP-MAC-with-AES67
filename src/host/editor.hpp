// Ventanas propias de los plugins (la interfaz original de Waves, etc.) y el bucle
// principal de la app. En macOS las ventanas, la creación de plugins y los comandos de
// control corren en el hilo principal, como piden AU y VST3. En Linux no hay ventanas.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "host/processor.hpp"

namespace dspaes::host {

bool editor_supported();

// Hilo principal. Abre (o trae al frente) la ventana del plugin.
bool open_editor(const std::shared_ptr<Processor>& p, const std::string& title, std::string& error);
void close_editor(const Processor* p);
bool is_editor_open(const Processor* p);
// Cierra las ventanas de plugins que ya no están en el mixer.
void close_editors_not_in(const std::vector<const Processor*>& alive);
// Se llama cuando el usuario cierra una ventana (para guardar el estado, por ejemplo).
void set_editor_closed_callback(std::function<void()> cb);

// Ejecuta fn en el hilo principal y espera a que termine.
void run_on_main(const std::function<void()>& fn);
// Bucle principal: llama a each_second() una vez por segundo hasta que devuelva false.
// gui = false: sin ventanas (por ejemplo, por ssh sin sesión gráfica).
// on_start corre en el hilo principal cuando la app ya está creada (para abrir ventanas).
// regular_app: con ícono en el Dock y menú (DSP Server y DSP Local).
void run_main_loop(const std::function<bool()>& each_second, bool gui,
                   const std::function<void()>& on_start = {}, bool regular_app = false);

// ---- Transmisión de la ventana al navegador (paso 2) ----
struct EditorFrame {
  std::string jpeg;
  int width = 0, height = 0;  // en puntos (coordenadas de la ventana)
};
// Empieza a capturar la ventana abierta del plugin (hilo principal). Solo se captura mientras
// alguien la está mirando: stop_editor_stream la frena.
bool start_editor_stream(const Processor* p, int fps, int max_width, float quality, std::string& error);
void stop_editor_stream(const Processor* p);
// Último cuadro nuevo (JPEG), si hay uno desde la llamada anterior. Hilo principal.
bool take_editor_frame(const Processor* p, EditorFrame& out);
// Reenvía un evento del navegador a la ventana. x, y en puntos desde arriba a la izquierda.
// type: "down", "up", "move", "drag", "wheel", "keydown", "keyup". Hilo principal.
struct EditorInput {
  std::string type;
  double x = 0, y = 0;
  double dx = 0, dy = 0;     // rueda
  int button = 0;            // 0 izquierdo, 2 derecho
  int clicks = 1;
  std::string key;           // texto de la tecla
  uint16_t keycode = 0;      // código de tecla de macOS (si se conoce)
  bool shift = false, alt = false, ctrl = false, meta = false;
};
bool send_editor_input(const Processor* p, const EditorInput& in);
// Para pruebas: borde izquierdo (x), centro vertical (y) y ancho del primer slider de la ventana.
bool find_editor_control(const Processor* p, double& x, double& y, double& width);

}  // namespace dspaes::host
