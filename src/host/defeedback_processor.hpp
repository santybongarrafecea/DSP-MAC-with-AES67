// De-feedback propio: la red de src/dsp/defeedback.hpp, que aísla la voz, y después los filtros
// angostos de src/dsp/notches.hpp, que bajan las frecuencias que igual acoplan. No tiene
// parámetros: se activa o se desactiva con el botón del principio de la cadena.
//
// El modelo entrenado no está en el repositorio (los datos son de uso no comercial): se lee de un
// archivo al insertar el procesador.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "host/processor.hpp"

namespace dspaes::host {

struct DeFeedbackConfig {
  std::string model_path;
  // Muestras por bloque que entrega el motor (AES67: 48; placa: su buffer). La red trabaja de a
  // 64: si el bloque es múltiplo de 64 no hace falta demora extra. 0 = no se sabe.
  uint32_t block = 0;
};

// Se llama al arrancar, antes de cargar el show.
void configure_defeedback(DeFeedbackConfig cfg);

// Falla (nullptr y error) si falta el modelo o está dañado.
std::unique_ptr<Processor> create_defeedback(std::string& error);

}  // namespace dspaes::host
