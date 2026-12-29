// Interfaz común para todo lo que procesa audio en el rack: plugins Audio Unit
// (Waves y otros) y procesadores propios simples.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dspaes::host {

struct ParamInfo {
  uint32_t id = 0;
  std::string name;
  float min = 0, max = 1, def = 0;
  std::string unit;
  // Cantidad de pasos (posiciones - 1) si el parámetro es discreto: un selector, un botón
  // on/off o una perilla con posiciones fijas. 0 = continuo.
  int steps = 0;
};

// Lo que está haciendo el de-feedback, para dibujarlo. Todo en dB; hz, in, out y cut tienen el
// mismo largo.
struct FeedbackView {
  std::vector<float> hz;   // frecuencias, en escala logarítmica
  std::vector<float> in;   // espectro que llega del micrófono
  std::vector<float> out;  // espectro que sale
  std::vector<float> cut;  // cuánto baja la red en cada frecuencia (0 o negativo)
  struct Notch {
    float hz, db;
  };
  std::vector<Notch> notches;  // filtros angostos puestos ahora, de grave a agudo
  float level = -120;          // nivel de lo que la red deja pasar
  bool voice = false;          // la red está dejando pasar la voz
};

// Para abrir la ventana propia del plugin (ver host/editor.hpp).
enum class NativeKind { None, AudioUnit, Vst3Controller };

class Processor {
 public:
  virtual ~Processor() = default;
  virtual std::string name() const = 0;
  // Se llama una vez, fuera del hilo de audio.
  virtual bool prepare(double sample_rate, uint32_t max_frames, int channels,
                       std::string& error) = 0;
  // Entradas y salidas distintas (un plugin "Mono/Stereo": 1 entrada, 2 salidas). Después,
  // process() recibe io con `out` canales y usa los primeros `in` como entrada.
  virtual bool prepare_io(double sample_rate, uint32_t max_frames, int in, int out, std::string& error) {
    if (in != out) {
      error = name() + " no admite " + std::to_string(in) + " entrada(s) y " + std::to_string(out) + " salida(s)";
      return false;
    }
    return prepare(sample_rate, max_frames, out, error);
  }
  // Hilo de audio. Procesa en el lugar: io[c][i].
  virtual void process(float* const* io, int channels, uint32_t frames) = 0;
  // Hilo de audio, antes de process(): si lo que sale se está usando. En el slot de de-feedback el
  // plugin sigue corriendo desactivado; con esto sabe que no tiene que aprender de lo que oye.
  virtual void set_active(bool /*active*/) {}
  // Hilo de control. false si el plugin no tiene nada que mostrar.
  virtual bool feedback_view(FeedbackView& /*view*/) { return false; }
  virtual uint32_t latency_samples() const { return 0; }
  virtual std::vector<ParamInfo> params() const { return {}; }
  virtual bool set_param(uint32_t /*id*/, float /*value*/) { return false; }
  virtual float get_param(uint32_t /*id*/) const { return 0; }
  // Texto del valor tal como lo muestra el plugin ("-6.0 dB", "Off"). Vacío si no lo da.
  virtual std::string param_text(uint32_t /*id*/, float /*value*/) const { return ""; }
  // Estado completo del plugin (todo lo que guarda un DAW en la sesión, no solo los
  // parámetros): bytes opacos. Fuera del hilo de audio. false si no lo soporta.
  virtual bool get_state(std::string& /*blob*/) const { return false; }
  virtual bool set_state(const std::string& /*blob*/) { return false; }
  // Tempo del proyecto (BPM), para los plugins que se sincronizan con el host ("Host", "Sync").
  // Se puede llamar en cualquier momento, desde el hilo de control.
  virtual void set_tempo(double /*bpm*/) {}
  virtual NativeKind native_kind() const { return NativeKind::None; }
  virtual void* native_handle() const { return nullptr; }  // AudioUnit o IEditController*
};

// Crea un procesador a partir de su tipo y argumentos, como aparecen en el archivo de rack:
//   gain -3        hpf 80        delay 48        au "Waves: CLA-76 Stereo"
std::unique_ptr<Processor> create_processor(const std::string& type,
                                            const std::vector<std::string>& args,
                                            std::string& error);

// Busca un parámetro por nombre (sin distinguir mayúsculas, alcanza con una parte).
bool set_param_by_name(Processor& p, const std::string& name, float value, std::string& error);

}  // namespace dspaes::host
