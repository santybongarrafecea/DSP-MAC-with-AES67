// El programa completo (motor de audio + mixer + control web), compartido por las tres
// versiones: aes67-dsp (línea de comandos), DSP Server y DSP Local.
#pragma once

#include "app/app_ui.hpp"

namespace dspaes::app {

int run_app(Edition edition, int argc, char** argv);

}  // namespace dspaes::app
