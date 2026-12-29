// Protocolo de control del mixer (JSON sobre WebSocket) y archivo de estado.
//
// Cliente -> servidor: {"cmd": "...", ...}. Respuesta de error: {"type":"error","message":...}.
//   strip.set     {strip, name?, mute?, bypass?, input?, output?, output_r?, stereo?, stereo_from?, group?}
//                 stereo_from: slot (0..7) desde el que el canal es estéreo; -1 = mono
//   slot.insert   {strip, slot, plugin}      (plugin = id del catálogo)
//   slot.remove   {strip, slot}
//   slot.move     {strip, from, to}
//   slot.bypass   {strip, slot, value}
//   tune.bypass   {value}     bypass solo de los plugins de afinación (slot 8) de todos los canales
//                 El slot 9 (feedback_slot en el estado) es el de de-feedback, al principio de la cadena:
//                 se inserta feedback_default u otro plugin y se activa o desactiva con slot.bypass
//   slot.params   {strip, slot}               -> {"type":"params", ...}
//   slot.param    {strip, slot, id, value}
//   catalog                                    -> {"type":"catalog", plugins:[...]}
//   scene.save    {index, name?}
//   scene.recall  {index}
//   show.list                                  -> {"type":"shows", items:[nombres], current}
//   show.save     {name}      guarda todo (canales, plugins con su estado completo, ruteo,
//                             estéreo, tonalidad y escenas) en <carpeta de shows>/<name>.dspshow
//   show.open     {name}      show.new (vacía todo)      show.delete {name}
//   show.export   {name?}                      -> {"type":"show_data", name, data}  (el show actual
//                                                 si no hay name; data = texto del archivo)
//   show.import   {name, data}                 guarda el archivo recibido y lo abre
//   slot.copy     {strip, slot, to_strip, to_slot}   copia el plugin con todo su ajuste
//   slot.move     {strip, from, to, to_strip?}       entre canales: copia y saca el original
//   feedback.view {strip, on}   mientras esté en on, el servidor le manda a ese cliente, unas 20 veces
//                 por segundo, lo que hace el de-feedback propio de ese canal (uno a la vez):
//                 {"type":"feedback_view", strip, ok, hz:[], in:[], out:[], cut:[], notches:[[hz, db]],
//                  voice, level}. ok false: ahí no hay un de-feedback que se pueda mostrar
//   strip.copy    {strip}     guarda el canal (plugins, estéreo, afinación, grupo)
//   strip.paste   {strip}     lo pega: conserva nombre, entrada y salidas del destino
//   key.set       {letter:"C".."B", acc:""|"#"|"b", scale:"major"|"minor"|"chromatic"|...}
//                 tonalidad global: se aplica a los plugins del slot de pitch (slot 8) de todos
//                 los canales -> {"type":"key_result", results:[{strip, plugin, ok, detail}]}
//   tempo.set     {bpm}       tempo general (TAP): mueve los parámetros vinculados y es el tempo
//                             que ven los plugins sincronizados con el host
//   tap.link      {strip, slot, id, div}   vincula un parámetro de tiempo a una figura del tempo
//                             ("1/4", "1/8D"...; la lista está en el estado); div "" lo desvincula
//   tap.list                                  -> {"type":"taps", items:[{strip, slot, plugin, id, name,
//                                                 kind:"delay"|"predelay"|"time", div, ms, factor}]}
//                             delays y predelays de los plugins cargados, y todo lo vinculado
// Servidor -> clientes:
//   {"type":"state", ...}   estado completo, al conectar y después de cada cambio
//   {"type":"meters", ...}  ~20 veces por segundo
//   {"type":"status", ...}  reloj PTP y flujos, una vez por segundo
// Los índices (strip, slot, input) empiezan en 0.
#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "control/tempo_sync.hpp"
#include "mixer/mixer.hpp"
#include "util/json.hpp"

namespace dspaes::control {

class MixerApi {
 public:
  explicit MixerApi(mixer::Mixer& m) : mixer_(m) {}

  // Nombres de las entradas para el selector ("CL5 1-8 · 3").
  void set_input_labels(std::vector<std::string> labels) { input_labels_ = std::move(labels); }
  void set_output_labels(std::vector<std::string> labels) { output_labels_ = std::move(labels); }
  void set_info(util::Json info) { info_ = std::move(info); }  // block, tasa, etc.
  // Archivo de estado: se carga al arrancar y se guarda después de cada cambio.
  void set_state_file(std::string path) { state_file_ = std::move(path); }
  // Carpeta de los archivos de show (.dspshow). Se crea si no existe.
  void set_shows_dir(std::string path) { shows_dir_ = std::move(path); }
  // Guarda el archivo de estado si quedó algo pendiente (los cambios de parámetros se
  // juntan y se guardan una vez por segundo).
  void flush_save();
  // Plugins que no se pudieron escanear (ruta y motivo), para mostrarlos en la UI.
  // Latencias medidas antes de insertar (ver app/latency_scan): {sample_rate, measured_at, plugins}.
  void set_plugin_latencies(util::Json j) {
    std::lock_guard<std::mutex> lk(mutex_);
    latencies_ = std::move(j);
  }
  void set_failed_plugins(std::vector<std::pair<std::string, std::string>> f) { failed_ = std::move(f); }

  // Ejecuta un comando. Devuelve la respuesta para el cliente que lo mandó (puede estar
  // vacía) y pone changed = true si hay que difundir el estado nuevo.
  std::string handle(const std::string& text, bool& changed);

  std::string state_message() const;
  std::string meters_message();
  std::string feedback_message(int strip) const;  // ver feedback.view
  double process_cpu();
  std::string catalog_message() const;

  util::Json snapshot() const;  // configuración guardable (sin meters), con el estado de cada plugin
  bool apply(const util::Json& snap, std::string& error);  // carga una configuración

  bool load_file(std::string& error);
  bool save_file(std::string& error) const;

  // Archivos de show.
  std::vector<std::string> list_shows() const;
  bool save_show(const std::string& name, std::string& error);
  bool open_show(const std::string& name, std::string& error);
  bool import_show(const std::string& name, const std::string& data, std::string& error);
  void new_show();

 private:
  util::Json strips_json() const;
  util::Json slot_json(int strip, int slot, const mixer::SlotInfo& sl) const;
  bool apply_slot(int strip, int slot, const util::Json& so, const mixer::SlotInfo& have, std::string& error);
  bool apply_strip(int strip, const util::Json& o, const mixer::StripInfo& cur, std::string& error);
  util::Json key_json() const;
  util::Json param_choices(int strip, int slot, const host::ParamInfo& p) const;
  util::Json apply_key_to(int strip);  // {strip, plugin, ok, detail}; null si no hay plugin
  util::Json apply_key_all();
  void set_tempo(double bpm);
  void sync_slot(int strip, int slot);  // pone los parámetros vinculados según el tempo
  void sync_all();
  util::Json taps_json() const;
  util::Json file_json() const;                      // estado + escenas, como se guarda
  bool apply_file_json(const util::Json& j, std::string& error);
  std::string show_path(const std::string& name, std::string& error) const;

  mixer::Mixer& mixer_;
  std::vector<std::string> input_labels_;
  std::vector<std::string> output_labels_;
  util::Json info_;
  std::string state_file_;
  std::string shows_dir_;
  std::string show_name_;        // show abierto ("" = sin guardar)
  bool show_dirty_ = false;      // cambios desde el último guardado del show
  bool save_pending_ = false;
  util::Json defaults_;
  util::Json latencies_;
  util::Json strip_clip_;  // canal copiado (para pegar en otro)          // configuración inicial, para "Nuevo"
  std::vector<std::pair<std::string, std::string>> failed_;
  struct Scene {
    std::string name;
    util::Json snap;
  };
  std::vector<Scene> scenes_;
  int current_scene_ = -1;
  bool key_set_ = false;
  std::string key_letter_ = "C", key_acc_, key_scale_ = "major";
  bool tempo_set_ = false;  // hay un tempo elegido (va en escenas y shows)
  double bpm_ = kDefaultBpm;
  util::Json key_results_ = util::Json::array();
  mutable std::mutex mutex_;  // comandos de a uno
  double cpu_last_ = 0;
  std::chrono::steady_clock::time_point cpu_last_wall_{};
};

}  // namespace dspaes::control
