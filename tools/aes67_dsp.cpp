// aes67-dsp: el host DSP por línea de comandos. Audio por AES67 (red), por una placa de
// Core Audio (USB, etc.) o en modo demo; se controla desde el navegador.
//
//   ./aes67-dsp --iface en0 --rx "CL5 1-8" --rx "CL5 9-16"     (UI en http://<ip>:8080)
//   ./aes67-dsp --audio coreaudio --device "Babyface" --buffer 64
//   ./aes67-dsp --demo                                          (sin red ni placa)
//   ./aes67-dsp --list-devices
#include "app/app_main.hpp"

int main(int argc, char** argv) { return dspaes::app::run_app(dspaes::app::Edition::Cli, argc, argv); }
