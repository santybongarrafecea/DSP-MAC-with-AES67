// Tonalidad global para los plugins de afinación: busca en cada plugin el parámetro de
// tónica ("Key", "Root"...) y el de escala ("Scale") y el valor cuyo texto coincide con la
// tonalidad elegida ("C#", "Db", "Minor"...). Funciona con cualquier plugin que publique
// esos parámetros con texto (Auto-Tune, Waves Tune Real-Time, etc.).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "host/processor.hpp"

namespace dspaes::control {

struct Key {
  int root = 0;              // 0 = C ... 11 = B (ya con el sostenido o bemol aplicado)
  bool prefer_flat = false;  // para mostrar "Db" en lugar de "C#"
  std::string scale = "major";  // major, minor, chromatic, harmonic_minor, melodic_minor
};

// "C", "#" -> 1; letra inválida -> nullopt.
std::optional<int> root_from(const std::string& letter, const std::string& accidental);
std::string key_name(const Key& k);  // "Do# menor" no: se usa notación inglesa, "C# menor"

struct KeyMatch {
  std::optional<uint32_t> key_param, scale_param;
  std::optional<float> key_value, scale_value;
  std::string key_param_name, scale_param_name;
};
KeyMatch match_key(const host::Processor& p, const Key& k);

}  // namespace dspaes::control
