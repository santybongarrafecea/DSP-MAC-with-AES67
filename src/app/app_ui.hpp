// Ventanas propias de la app en macOS:
//  - DSP Server: una ventana con la IP y el puerto para conectarse, y otra para elegir audio y
//    MIDI (el resto se maneja desde la web).
//  - DSP Local: el mixer en una ventana propia (la misma UI web, sin abrir el navegador).
// En Linux no hay ventanas: todo se configura desde la UI web.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/app_config.hpp"
#include "app/net_ifaces.hpp"
#include "util/json.hpp"

namespace dspaes::app {

enum class Edition { Cli, Server, Local };

struct UiHooks {
  Edition edition = Edition::Cli;
  int port = 0;                                     // puerto del control web
  std::function<std::vector<NetIface>()> addresses;  // dónde entrar desde otro equipo
  std::function<AppConfig()> config;                // configuración actual
  std::function<util::Json()> devices;              // placas, MIDI e interfaces de red
  std::function<void(const AppConfig&)> apply;      // guardar y reiniciar el audio
  std::function<std::string()> status;              // estado en una o dos líneas
  std::function<void()> quit;
};

bool app_ui_supported();
// Hilo principal, antes del bucle de la app: ventana con lo que se está cargando.
void show_startup(const std::string& what);
// Hilo principal: el puerto está ocupado. true = usar otro por esta vez; false = salir.
bool ask_other_port(int port, const std::string& error);
// Hilo principal, con el bucle de la app ya creado.
void start_app_ui(const UiHooks& hooks);
// Hilo principal, una vez por segundo: refresca el estado que muestra la ventana.
void refresh_app_ui();
void stop_app_ui();

}  // namespace dspaes::app
