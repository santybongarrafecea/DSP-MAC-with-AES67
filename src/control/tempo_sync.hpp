// Tempo general (TAP) para los FX: pasa un tempo y una figura ("1/8D") a milisegundos y busca,
// en un parámetro de tiempo de un plugin (delay time, predelay), el valor que da ese tiempo.
// Funciona con lo que publique el plugin: la unidad del parámetro (ms o s) o su texto
// ("250 ms", "1.20 s"), también cuando el valor va normalizado de 0 a 1 (VST3).
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "host/processor.hpp"

namespace dspaes::control {

constexpr double kMinBpm = 20, kMaxBpm = 400, kDefaultBpm = 120;

struct Division {
  const char* id;     // "1/4", "1/8D" (con puntillo), "1/8T" (tresillo)
  const char* label;  // para mostrar
  double beats;       // en negras
};
const std::vector<Division>& divisions();
const Division* find_division(const std::string& id);  // nullptr si no existe
inline double division_ms(const Division& d, double bpm) { return d.beats * 60000.0 / bpm; }

// Tiempo en ms de un texto como "250 ms" o "1.2 s"; sin unidad en el texto, usa `unit`.
// Sin ninguna de las dos toma ms solo si assume_ms. "Off", "50 %" o "1/4" no son tiempos.
std::optional<double> parse_ms(const std::string& text, const std::string& unit, bool assume_ms = false);

enum class TimeKind { None, Time, Delay, PreDelay };  // Time = es un tiempo, pero no de un delay
// Solo por el nombre: Delay, PreDelay o Time (cualquier otro).
TimeKind kind_by_name(const host::Processor& p, const host::ParamInfo& pi);
// Por el nombre y por los valores que muestra; None si no es un tiempo.
TimeKind time_kind(const host::Processor& p, const host::ParamInfo& pi);

// Tiempo en ms que da el plugin para un valor del parámetro.
std::optional<double> value_ms(const host::Processor& p, const host::ParamInfo& pi, float value);

struct TimeMatch {
  float value = 0;    // para set_param
  double ms = 0;      // tiempo pedido, ya ajustado al rango
  double factor = 1;  // 1 = la figura pedida; 0.5, 0.25... o 2, 4... si no entraba en el rango
};
// Si el tiempo no entra en el rango del parámetro, se divide o multiplica por 2 hasta que
// entre (sigue a tempo). nullopt si no hay forma.
std::optional<TimeMatch> match_time(const host::Processor& p, const host::ParamInfo& pi, double ms);

}  // namespace dspaes::control
