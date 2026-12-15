// DSP Server: el motor sin interfaz del mixer en la Mac. Solo muestra una ventanita para
// elegir audio y MIDI; el mixer se maneja desde el navegador (tablet, otra compu).
#include "app/app_main.hpp"

int main(int argc, char** argv) { return dspaes::app::run_app(dspaes::app::Edition::Server, argc, argv); }
