// Mixer de plugins para FOH: N canales (strips), cada uno con su entrada, hasta 8 slots
// de plugins, bypass, mute, nombre y grupo de delay.
//
// Hilos:
//  - Control (UI, archivo de estado): todos los métodos públicos salvo process().
//  - Audio: process(), cada bloque de 1 ms. Nunca bloquea ni reserva memoria.
// Los cambios de estructura (insertar o sacar plugins, grupos) arman un grafo nuevo que se
// publica con un puntero atómico; los cambios simples (mute, bypass, entrada) son atómicos.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "host/builtin.hpp"
#include "host/processor.hpp"
#include "mixer/catalog.hpp"

namespace dspaes::mixer {

constexpr int kSlots = 8;        // slots comunes (0..7)
constexpr int kPitchSlot = 8;    // slot de afinación (Auto-Tune, etc.): antes que los slots comunes
constexpr int kFeedbackSlot = 9; // slot de de-feedback: se procesa primero, con su botón propio
constexpr int kAllSlots = 10;
constexpr int kGroups = 3;  // grupos de delay 1..3 (0 = sin grupo)

struct SlotInfo {
  bool used = false;
  std::string id;     // del catálogo
  std::string name;   // para mostrar
  bool bypass = false;
  uint32_t latency = 0;  // muestras
  std::map<uint32_t, std::string> taps;  // parámetros vinculados al tempo: id -> figura ("1/8")
};

struct StripInfo {
  std::string name;
  int input = -1;      // canal de entrada (0-based), -1 = ninguno
  int output = -1;     // salida (0-based), -1 = ninguna. Varios canales a la misma salida se suman.
  bool stereo = false; // el canal sale en estéreo (L/R)
  int stereo_from = -1; // slot (0..7) desde el que el canal es estéreo; antes es mono. -1 = mono
  int output_r = -1;   // salida del lado derecho (solo en estéreo)
  bool mute = false;
  bool bypass = false;
  int group = 0;
  uint32_t latency = 0;  // suma de los plugins
  uint32_t comp = 0;     // retardo agregado para alinear con su grupo
  std::array<SlotInfo, kAllSlots> slots;
};

struct Meters {
  std::vector<float> in_peak, out_peak;           // lineal, pico desde la lectura anterior
  std::vector<std::array<float, kAllSlots>> load;    // fracción del tiempo real por slot
  float total_load = 0;
  float engine_load = 0;   // tiempo de proceso / tiempo real, promedio desde la lectura anterior
  float engine_peak = 0;   // el peor buffer desde la lectura anterior
  uint64_t overruns = 0;   // buffers que tardaron más que su duración (total desde el arranque)
};

// Crea un procesador a partir de un id del catálogo.
using ProcessorFactory = std::function<std::unique_ptr<host::Processor>(
    const CatalogEntry& entry, int channels, std::string& error)>;

class Mixer {
 public:
  Mixer(int strips, int inputs, double sample_rate, uint32_t max_frames);
  ~Mixer();

  void set_catalog(std::vector<CatalogEntry> c);
  void set_factory(ProcessorFactory f);
  std::vector<CatalogEntry> catalog() const;

  int strip_count() const { return int(model_.size()); }
  int input_count() const { return inputs_; }
  int output_count() const { return outputs_; }
  // Cantidad de salidas (AES67: canales enviados; placa: salidas de la placa). Por defecto,
  // una por canal. El canal N va a la salida N mientras exista.
  void set_output_count(int n);
  double sample_rate() const { return rate_; }

  // Control.
  bool insert(int strip, int slot, const std::string& plugin_id, std::string& error);
  bool remove(int strip, int slot, std::string& error);
  bool move(int strip, int from, int to, std::string& error);
  bool set_slot_bypass(int strip, int slot, bool v, std::string& error);
  bool set_strip_bypass(int strip, bool v, std::string& error);
  bool set_mute(int strip, bool v, std::string& error);
  bool set_input(int strip, int input, std::string& error);
  bool set_output(int strip, int output, std::string& error);
  bool set_output_r(int strip, int output, std::string& error);
  // Pasa el canal a estéreo (o vuelve a mono): recarga sus plugins con 2 canales y les copia
  // los parámetros. Puede tardar (carga plugins); no corta el audio de los otros canales.
  bool set_stereo(int strip, bool stereo, std::string& error);  // = estéreo desde el slot 1, o mono
  // Estéreo desde un slot: los plugins anteriores siguen en mono; en ese punto la señal mono se
  // abre a L/R (el plugin de ese slot, p. ej. una reverb, la convierte en estéreo) y los de
  // después trabajan en estéreo. -1 = todo mono. Recarga los plugins que cambian de canales.
  bool set_stereo_from(int strip, int slot, std::string& error);
  bool set_name(int strip, const std::string& name, std::string& error);
  bool set_group(int strip, int group, std::string& error);
  bool params(int strip, int slot, std::vector<host::ParamInfo>& out, std::vector<float>& values,
              std::string& error) const;
  bool set_param(int strip, int slot, uint32_t id, float value, std::string& error);
  // Vínculo de un parámetro con el tempo general; división vacía = sin vincular. Acá solo se
  // guarda (viaja con el plugin al moverlo): el valor lo calcula control/tempo_sync.
  bool set_tap(int strip, int slot, uint32_t id, const std::string& division, std::string& error);
  // Tempo que ven los plugins sincronizados con el host.
  void set_tempo(double bpm);
  std::string param_text(int strip, int slot, uint32_t id, float value) const;

  std::vector<StripInfo> info() const;
  // El procesador de un slot (para abrir su ventana) y todos los que están cargados.
  std::shared_ptr<host::Processor> processor(int strip, int slot) const;
  std::vector<const host::Processor*> processors() const;
  // Lee y reinicia los picos; calcula la carga de DSP desde la lectura anterior.
  Meters read_meters();

  // Audio. in[c] tiene in_channels canales; out[o] son las salidas (cada canal suma en la suya).
  void process(const float* const* in, int in_channels, float* const* out, int out_channels,
               uint32_t frames);

 private:
  struct SlotModel {
    std::string id, name;
    int ch = 1;    // canales con los que trabaja
    int mode = 1;  // 1 mono, 2 estéreo, 3 convierte mono a estéreo (versión Mono/Stereo si hay)
    std::shared_ptr<host::Processor> proc;
    std::shared_ptr<host::DelayProcessor> byp;  // mantiene la latencia en bypass
    std::map<uint32_t, std::string> taps;       // ver set_tap
  };
  struct StripModel {
    std::string name;
    int channels = 1;      // canales a la salida
    int stereo_from = -1;  // ver set_stereo_from
    int group = 0;
    std::array<SlotModel, kAllSlots> slots;
    std::shared_ptr<host::DelayProcessor> comp;
    uint32_t comp_samples = 0;
  };
  struct SlotCtl {
    std::atomic<bool> bypass{false};
    std::atomic<uint64_t> ns{0};
    uint64_t last_ns = 0;  // control
    float load = 0;        // control, suavizado
  };
  struct StripCtl {
    std::atomic<int> input{-1};
    std::atomic<int> output{-1};
    std::atomic<int> output_r{-1};
    std::atomic<bool> mute{false};
    std::atomic<bool> bypass{false};
    std::atomic<float> in_peak{0}, out_peak{0};
    std::array<SlotCtl, kAllSlots> slots;
    float gain = 1.0f;  // solo audio: rampa de mute
    float fb_mix = 0.0f;  // solo audio: 0 = señal sin de-feedback, 1 = con de-feedback
    const host::Processor* fb_proc = nullptr;  // solo audio: para notar un plugin nuevo
  };
  struct Graph {
    struct Slot {
      int ch = 1;  // canales con los que se preparó el plugin
      std::shared_ptr<host::Processor> proc;
      std::shared_ptr<host::DelayProcessor> byp;
    };
    struct Strip {
      int channels = 1;
      int stereo_from = -1;
      std::array<Slot, kAllSlots> slots;
      std::shared_ptr<host::DelayProcessor> comp;
    };
    std::vector<Strip> strips;
  };

  bool check(int strip, int slot, std::string& error) const;
  uint32_t strip_latency(const StripModel& s) const;
  void publish();  // con mutex_ tomado
  // Audio: slot de de-feedback. El plugin sigue corriendo aunque esté desactivado, así
  // al activarlo ya viene escuchando, y se pasa de una señal a la otra sin clicks.
  void process_feedback(StripCtl& c, Graph::Slot& sl, bool on, float* const* io, int channels, uint32_t frames);

  int inputs_;
  int outputs_;
  double rate_;
  uint32_t max_frames_;
  mutable std::mutex mutex_;
  std::vector<StripModel> model_;
  std::unique_ptr<StripCtl[]> ctl_;
  std::vector<CatalogEntry> catalog_;
  ProcessorFactory factory_;
  double tempo_ = 120;

  std::atomic<Graph*> graph_{nullptr};
  std::atomic<uint64_t> engine_ns_{0}, overruns_{0};
  std::atomic<float> engine_peak_{0};
  uint64_t engine_last_ns_ = 0;
  std::atomic<Graph*> in_use_{nullptr};
  std::vector<std::vector<float>> scratch_;
  std::array<std::vector<float>, 2> dry_;  // señal sin procesar del slot de de-feedback
  std::chrono::steady_clock::time_point last_meter_;
};

// Fábrica por defecto: procesadores propios y Audio Units.
std::unique_ptr<host::Processor> default_factory(const CatalogEntry& e, int channels,
                                                 std::string& error);

}  // namespace dspaes::mixer
