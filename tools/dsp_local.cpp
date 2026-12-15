// DSP Local: el mismo motor con el mixer en una ventana propia de la Mac. También se puede
// manejar desde el navegador al mismo tiempo.
#include "app/app_main.hpp"

int main(int argc, char** argv) { return dspaes::app::run_app(dspaes::app::Edition::Local, argc, argv); }
