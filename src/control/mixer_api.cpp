#include "control/mixer_api.hpp"

#include <sys/resource.h>

#include <chrono>
#include "control/key_sync.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "control/ws_server.hpp"
#include "host/editor.hpp"

#include <algorithm>
#include <filesystem>

namespace dspaes::control {

using util::Json;

namespace {
std::string error_msg(const std::string& m) {
  Json j = Json::object();
  j["type"] = "error";
  j["message"] = m;
  return j.dump();
}
double to_db(float x) { return x > 1e-6f ? std::round(200.0 * std::log10(double(x))) / 10.0 : -120.0; }
}  // namespace

Json MixerApi::strips_json() const {
  Json arr = Json::array();
  const auto info = mixer_.info();
  for (size_t i = 0; i < info.size(); ++i) {
    const auto& s = info[i];
    Json o = Json::object();
    o["index"] = int(i);
    o["name"] = s.name;
    o["input"] = s.input;
    o["output"] = s.output;
    o["output_r"] = s.output_r;
    o["stereo"] = s.stereo;
    o["stereo_from"] = s.stereo_from;
    o["mute"] = s.mute;
    o["bypass"] = s.bypass;
    o["group"] = s.group;
    o["latency"] = s.latency;
    o["comp"] = s.comp;
    Json slots = Json::array();
    for (const auto& sl : s.slots) {
      if (!sl.used) {
        slots.push_back(Json());
        continue;
      }
      Json so = Json::object();
      so["id"] = sl.id;
      so["name"] = sl.name;
      so["bypass"] = sl.bypass;
      so["latency"] = sl.latency;
      {
        const auto proc = mixer_.processor(int(i), int(&sl - &s.slots[0]));
        so["editor"] = host::is_editor_open(proc.get());
        // Tiene interfaz propia (AU o VST3): tocarlo abre esa interfaz en lugar del panel genérico.
        so["gui"] = proc && proc->native_kind() != host::NativeKind::None;
      }
      slots.push_back(so);
    }
    o["slots"] = slots;
    arr.push_back(o);
  }
  return arr;
}

std::string MixerApi::state_message() const {
  std::lock_guard<std::mutex> lk(mutex_);
  Json j = Json::object();
  j["type"] = "state";
  j["strips"] = strips_json();
  Json inputs = Json::array();
  for (int i = 0; i < mixer_.input_count(); ++i) {
    Json in = Json::object();
    in["index"] = i;
    in["label"] = size_t(i) < input_labels_.size() ? input_labels_[size_t(i)]
                                                   : "Entrada " + std::to_string(i + 1);
    inputs.push_back(in);
  }
  j["inputs"] = inputs;
  Json outputs = Json::array();
  for (int i = 0; i < mixer_.output_count(); ++i) {
    Json o = Json::object();
    o["index"] = i;
    o["label"] = size_t(i) < output_labels_.size() ? output_labels_[size_t(i)]
                                                   : "Salida " + std::to_string(i + 1);
    outputs.push_back(o);
  }
  j["outputs"] = outputs;
  j["slots"] = mixer::kSlots;
  j["pitch_slot"] = mixer::kPitchSlot;
  j["feedback_slot"] = mixer::kFeedbackSlot;
  j["feedback_default"] = mixer::kDeFeedbackId;
  j["show"] = show_name_;
  j["show_dirty"] = show_dirty_;
  {
    Json shows = Json::array();
    for (const auto& n : list_shows()) shows.push_back(n);
    j["shows"] = shows;
  }
  j["key"] = key_json();
  {
    Json t = Json::object();
    t["set"] = tempo_set_;
    t["bpm"] = bpm_;
    j["tempo"] = t;
    Json ds = Json::array();
    for (const auto& d : divisions()) {
      Json o = Json::object();
      o["id"] = d.id;
      o["label"] = d.label;
      ds.push_back(o);
    }
    j["divisions"] = ds;
  }
  j["groups"] = mixer::kGroups;
  j["sample_rate"] = mixer_.sample_rate();
  j["info"] = info_;
  Json scenes = Json::array();
  for (size_t i = 0; i < scenes_.size(); ++i) {
    Json s = Json::object();
    s["index"] = int(i);
    s["name"] = scenes_[i].name;
    s["empty"] = scenes_[i].snap.is_null();
    scenes.push_back(s);
  }
  j["scenes"] = scenes;
  j["scene"] = current_scene_;
  return j.dump();
}

// CPU de todo el proceso (todos los hilos) desde la lectura anterior, en núcleos (1.0 = un núcleo entero).
double MixerApi::process_cpu() {
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
  const double cpu = double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                     double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
  const auto now = std::chrono::steady_clock::now();
  double out = 0;
  if (cpu_last_wall_.time_since_epoch().count() != 0) {
    const double wall = std::chrono::duration<double>(now - cpu_last_wall_).count();
    if (wall > 0) out = (cpu - cpu_last_) / wall;
  }
  cpu_last_ = cpu;
  cpu_last_wall_ = now;
  return out;
}

std::string MixerApi::meters_message() {
  const auto m = mixer_.read_meters();
  Json j = Json::object();
  j["type"] = "meters";
  Json in = Json::array(), out = Json::array(), load = Json::array();
  for (size_t i = 0; i < m.in_peak.size(); ++i) {
    in.push_back(to_db(m.in_peak[i]));
    out.push_back(to_db(m.out_peak[i]));
    Json l = Json::array();
    for (float v : m.load[i]) l.push_back(std::round(double(v) * 10000.0) / 10000.0);
    load.push_back(l);
  }
  j["in"] = in;
  j["out"] = out;
  j["load"] = load;
  j["total_load"] = std::round(double(m.total_load) * 10000.0) / 10000.0;
  // Uso del motor: tiempo de proceso sobre el tiempo de cada buffer (promedio y peor bloque),
  // buffers que tardaron más que su duración (cortes) y CPU de todo el proceso.
  j["engine"] = std::round(double(m.engine_load) * 1000.0) / 1000.0;
  j["engine_peak"] = std::round(double(m.engine_peak) * 1000.0) / 1000.0;
  j["overruns"] = double(m.overruns);
  j["process_cpu"] = std::round(process_cpu() * 1000.0) / 1000.0;
  return j.dump();
}

std::string MixerApi::feedback_message(int strip) const {
  Json j = Json::object();
  j["type"] = "feedback_view";
  j["strip"] = strip;
  host::FeedbackView v;
  const auto p = strip >= 0 && strip < mixer_.strip_count() ? mixer_.processor(strip, mixer::kFeedbackSlot) : nullptr;
  const bool ok = p && p->feedback_view(v);
  j["ok"] = ok;
  if (!ok) return j.dump();
  const auto list = [](const std::vector<float>& x) {
    Json a = Json::array();
    for (float f : x) a.push_back(std::round(double(f) * 10.0) / 10.0);
    return a;
  };
  j["hz"] = list(v.hz);
  j["in"] = list(v.in);
  j["out"] = list(v.out);
  j["cut"] = list(v.cut);
  Json n = Json::array();
  for (const auto& x : v.notches) n.push_back(list({x.hz, x.db}));
  j["notches"] = n;
  j["voice"] = v.voice;
  j["level"] = std::round(double(v.level) * 10.0) / 10.0;
  return j.dump();
}

std::string MixerApi::catalog_message() const {
  Json j = Json::object();
  j["type"] = "catalog";
  Json arr = Json::array();
  Json lat;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    lat = latencies_;
  }
  const Json& lp = lat.get("plugins");
  if (lat.is_object()) {
    j["latency_rate"] = lat.get("sample_rate");
    j["latency_measured_at"] = lat.get("measured_at");
  }
  for (const auto& e : mixer_.catalog()) {
    Json o = Json::object();
    o["id"] = e.id;
    o["name"] = e.name;
    o["maker"] = e.maker;
    o["format"] = e.format;
    o["pitch"] = mixer::is_pitch_plugin(e);
    o["feedback"] = mixer::is_feedback_plugin(e);
    if (e.hidden) o["hidden"] = true;
    const Json& l = lp.get(e.id);
    if (l.has("samples")) o["latency"] = l.get("samples");
    else if (l.has("error")) o["latency_error"] = l.get("error");
    arr.push_back(o);
  }
  j["plugins"] = arr;
  Json failed = Json::array();
  for (const auto& [path, reason] : failed_) {
    Json o = Json::object();
    o["path"] = path;
    o["name"] = path.substr(path.find_last_of('/') + 1);
    o["reason"] = reason;
    failed.push_back(o);
  }
  j["failed"] = failed;
  return j.dump();
}

// Un slot como se guarda: id, bypass, estado completo del plugin y parámetros.
Json MixerApi::slot_json(int i, int j, const mixer::SlotInfo& sl) const {
  Json so = Json::object();
  so["id"] = sl.id;
  so["bypass"] = sl.bypass;
  if (auto p = mixer_.processor(i, j)) {
    std::string blob;
    if (p->get_state(blob) && !blob.empty()) {
      so["state"] = base64_encode(reinterpret_cast<const uint8_t*>(blob.data()), blob.size());
    }
  }
  std::vector<host::ParamInfo> ps;
  std::vector<float> vals;
  std::string e;
  Json params = Json::object();
  if (mixer_.params(i, j, ps, vals, e)) {
    for (size_t k = 0; k < ps.size(); ++k) params[std::to_string(ps[k].id)] = vals[k];
  }
  so["params"] = params;
  if (!sl.taps.empty()) {
    Json taps = Json::object();
    for (const auto& [id, div] : sl.taps) taps[std::to_string(id)] = div;
    so["taps"] = taps;
  }
  return so;
}

Json MixerApi::snapshot() const {
  Json snap = Json::object();
  Json strips = Json::array();
  const auto info = mixer_.info();
  for (size_t i = 0; i < info.size(); ++i) {
    const auto& s = info[i];
    Json o = Json::object();
    o["name"] = s.name;
    o["input"] = s.input;
    o["output"] = s.output;
    o["output_r"] = s.output_r;
    o["stereo"] = s.stereo;
    o["stereo_from"] = s.stereo_from;
    o["mute"] = s.mute;
    o["bypass"] = s.bypass;
    o["group"] = s.group;
    Json slots = Json::array();
    for (int j = 0; j < mixer::kAllSlots; ++j) {
      const auto& sl = s.slots[size_t(j)];
      if (!sl.used) {
        slots.push_back(Json());
        continue;
      }
      Json so = slot_json(int(i), j, sl);
      slots.push_back(so);
    }
    o["slots"] = slots;
    strips.push_back(o);
  }
  snap["strips"] = strips;
  if (key_set_) {
    Json k = Json::object();
    k["letter"] = key_letter_;
    k["acc"] = key_acc_;
    k["scale"] = key_scale_;
    snap["key"] = k;
  }
  if (tempo_set_) {
    Json t = Json::object();
    t["bpm"] = bpm_;
    snap["tempo"] = t;
  }
  return snap;
}

bool MixerApi::apply_slot(int s, int j, const Json& so, const mixer::SlotInfo& have, std::string& error) {
  std::string e;
  if (so.is_null()) {
    if (have.used) mixer_.remove(s, j, e);
    return true;
  }
  const std::string id = so.get("id").as_string();
  // Si ya está el mismo plugin, solo se cambia su ajuste (no se recarga).
  if (!have.used || have.id != id) {
    if (!mixer_.insert(s, j, id, e)) {
      error = "canal " + std::to_string(s + 1) + ", slot " + std::to_string(j + 1) + ": " + e;
      if (have.used) mixer_.remove(s, j, e);
      return false;
    }
  }
  mixer_.set_slot_bypass(s, j, so.get("bypass").as_bool(), e);
  // Primero el estado completo del plugin (lo que guarda un DAW); si no hay o el plugin
  // no lo acepta, los parámetros.
  bool state_ok = false;
  if (so.has("state")) {
    std::string blob;
    auto p = mixer_.processor(s, j);
    state_ok = p && base64_decode(so.get("state").as_string(), blob) && p->set_state(blob);
  }
  if (!state_ok) {
    for (const auto& [k, v] : so.get("params").members()) {
      mixer_.set_param(s, j, uint32_t(std::stoul(k)), float(v.as_number()), e);
    }
  }
  // Vínculos con el tempo: los guardados reemplazan a los que había.
  for (const auto& [k, div] : have.taps) mixer_.set_tap(s, j, k, "", e);
  for (const auto& [k, v] : so.get("taps").members()) {
    if (find_division(v.as_string())) mixer_.set_tap(s, j, uint32_t(std::stoul(k)), v.as_string(), e);
  }
  sync_slot(s, j);
  return true;
}

bool MixerApi::apply_strip(int s, const Json& o, const mixer::StripInfo& cur, std::string& error) {
  std::string first_error;
  auto note = [&](const std::string& e) {
    if (first_error.empty()) first_error = e;
  };
  std::string e;
  if (o.has("name")) mixer_.set_name(s, o.get("name").as_string(), e);
  if (o.has("input") && !mixer_.set_input(s, o.get("input").as_int(-1), e)) note(e);
  if (o.has("output") && !mixer_.set_output(s, o.get("output").as_int(-1), e)) note(e);
  {
    // Archivos viejos solo traen "stereo" (todo el canal): equivale a estéreo desde el slot 1.
    const int sf = o.has("stereo_from") ? o.get("stereo_from").as_int(-1) : (o.get("stereo").as_bool() ? 0 : -1);
    if (!mixer_.set_stereo_from(s, sf, e)) note(e);
  }
  if (o.has("output_r") && !mixer_.set_output_r(s, o.get("output_r").as_int(-1), e)) note(e);
  if (o.has("mute")) mixer_.set_mute(s, o.get("mute").as_bool(), e);
  if (o.has("bypass")) mixer_.set_strip_bypass(s, o.get("bypass").as_bool(), e);
  if (o.has("group") && !mixer_.set_group(s, o.get("group").as_int(0), e)) note(e);
  const auto& slots = o.get("slots");
  for (int j = 0; j < mixer::kAllSlots; ++j) {
    if (size_t(j) >= slots.size()) break;  // archivos viejos sin los slots de afinación o de-feedback
    if (!apply_slot(s, j, slots[size_t(j)], cur.slots[size_t(j)], e)) note(e);
  }
  error = first_error;
  return first_error.empty();
}

bool MixerApi::apply(const Json& snap, std::string& error) {
  const auto cur = mixer_.info();
  const auto& strips = snap.get("strips");
  std::string first_error;
  auto note = [&](const std::string& e) {
    if (first_error.empty()) first_error = e;
  };
  // El tempo va primero: cada plugin vinculado se ajusta al cargar su slot. Una escena sin
  // tempo guardado conserva el actual.
  if (const double bpm = snap.get("tempo").get("bpm").as_number(); bpm >= kMinBpm && bpm <= kMaxBpm) set_tempo(bpm);
  for (size_t i = 0; i < strips.size() && i < cur.size(); ++i) {
    std::string e;
    if (!apply_strip(int(i), strips[i], cur[i], e)) note(e);
  }
  // La tonalidad va al final: pisa lo que traían los parámetros guardados de cada plugin.
  const auto& k = snap.get("key");
  if (k.is_object() && root_from(k.get("letter").as_string(), k.get("acc").as_string())) {
    key_set_ = true;
    key_letter_ = k.get("letter").as_string();
    key_acc_ = k.get("acc").as_string();
    key_scale_ = k.get("scale").as_string().empty() ? "major" : k.get("scale").as_string();
    apply_key_all();
  }
  error = first_error;
  return first_error.empty();
}

// Los valores fijos de un parámetro discreto, con su texto: [{value, label}]. Vacío si es
// continuo. Si el plugin no declara pasos, se prueba el rango: cuando todo el recorrido muestra
// pocos textos distintos (p. ej. "Off"/"On", "Bell"/"Shelf"), también es discreto.
Json MixerApi::param_choices(int strip, int slot, const host::ParamInfo& p) const {
  Json out = Json::array();
  const float lo = p.min, hi = p.max;
  if (!(hi > lo)) return out;
  if (p.steps >= 1 && p.steps <= 64) {
    for (int k = 0; k <= p.steps; ++k) {
      const float v = lo + (hi - lo) * float(k) / float(p.steps);
      std::string t = mixer_.param_text(strip, slot, p.id, v);
      if (t.empty()) {
        if (p.steps == 1 && p.unit.empty()) t = k ? "On" : "Off";
        else {
          char b[32];
          std::snprintf(b, sizeof b, "%g%s%s", double(v), p.unit.empty() ? "" : " ", p.unit.c_str());
          t = b;
        }
      }
      Json c = Json::object();
      c["value"] = v;
      c["label"] = t;
      out.push_back(c);
    }
    return out;
  }
  if (p.steps > 64) return out;
  // Sondeo: 41 puntos del recorrido.
  constexpr int kN = 41;
  std::vector<std::string> texts(kN);
  for (int i = 0; i < kN; ++i) {
    texts[size_t(i)] = mixer_.param_text(strip, slot, p.id, lo + (hi - lo) * float(i) / float(kN - 1));
    if (texts[size_t(i)].empty()) return out;
  }
  // Tramos con el mismo texto; si hay pocos, cada tramo es una posición (valor en su centro,
  // o en la punta si el tramo toca un extremo, para que "Off" sea el mínimo exacto).
  int runs = 1;
  for (int i = 1; i < kN; ++i) runs += texts[size_t(i)] != texts[size_t(i - 1)];
  if (runs < 2 || runs > 8) return out;
  int start = 0;
  for (int i = 1; i <= kN; ++i) {
    if (i == kN || texts[size_t(i)] != texts[size_t(start)]) {
      const int end = i - 1;
      float pos = start == 0 ? 0.0f : end == kN - 1 ? 1.0f : (float(start) + float(end)) / 2.0f / float(kN - 1);
      Json c = Json::object();
      c["value"] = lo + (hi - lo) * pos;
      c["label"] = texts[size_t(start)];
      out.push_back(c);
      start = i;
    }
  }
  return out;
}

Json MixerApi::key_json() const {
  Json k = Json::object();
  k["set"] = key_set_;
  k["letter"] = key_letter_;
  k["acc"] = key_acc_;
  k["scale"] = key_scale_;
  k["results"] = key_results_;
  return k;
}

Json MixerApi::apply_key_to(int strip) {
  auto p = mixer_.processor(strip, mixer::kPitchSlot);
  if (!p) return Json();
  Key key;
  key.root = root_from(key_letter_, key_acc_).value_or(0);
  key.prefer_flat = key_acc_ == "b";
  key.scale = key_scale_;
  const auto m = match_key(*p, key);
  std::string e, detail;
  if (m.key_param) mixer_.set_param(strip, mixer::kPitchSlot, *m.key_param, *m.key_value, e);
  if (m.scale_param) mixer_.set_param(strip, mixer::kPitchSlot, *m.scale_param, *m.scale_value, e);
  if (m.key_param && m.scale_param) detail = "tónica y escala";
  else if (m.key_param) detail = "solo la tónica (no encontré la escala \"" + key_scale_ + "\")";
  else if (m.scale_param) detail = "solo la escala (no encontré el parámetro de tónica)";
  else detail = "no encontré parámetros de tónica ni de escala";
  Json r = Json::object();
  r["strip"] = strip;
  r["plugin"] = mixer_.info()[size_t(strip)].slots[size_t(mixer::kPitchSlot)].name;
  r["ok"] = bool(m.key_param);
  r["detail"] = detail;
  return r;
}

Json MixerApi::apply_key_all() {
  Json res = Json::array();
  for (int s = 0; s < mixer_.strip_count(); ++s) {
    Json r = apply_key_to(s);
    if (!r.is_null()) res.push_back(r);
  }
  key_results_ = res;
  return res;
}

void MixerApi::set_tempo(double bpm) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    bpm_ = bpm;
    tempo_set_ = true;
  }
  mixer_.set_tempo(bpm);
  sync_all();
}

void MixerApi::sync_slot(int strip, int slot) {
  const auto p = mixer_.processor(strip, slot);
  const auto info = mixer_.info();
  if (!p || size_t(strip) >= info.size()) return;
  const auto& taps = info[size_t(strip)].slots[size_t(slot)].taps;
  if (taps.empty()) return;
  for (const auto& pi : p->params()) {
    const auto it = taps.find(pi.id);
    const Division* d = it == taps.end() ? nullptr : find_division(it->second);
    if (!d) continue;
    std::string e;
    if (const auto m = match_time(*p, pi, division_ms(*d, bpm_))) mixer_.set_param(strip, slot, pi.id, m->value, e);
  }
}

void MixerApi::sync_all() {
  for (int s = 0; s < mixer_.strip_count(); ++s)
    for (int j = 0; j < mixer::kSlots; ++j) sync_slot(s, j);
}

// Los delays y predelays de los plugins cargados (y cualquier otro parámetro ya vinculado).
Json MixerApi::taps_json() const {
  Json arr = Json::array();
  const auto info = mixer_.info();
  for (size_t s = 0; s < info.size(); ++s) {
    for (int j = 0; j < mixer::kSlots; ++j) {  // ni afinación ni de-feedback
      const auto& sl = info[s].slots[size_t(j)];
      const auto p = sl.used ? mixer_.processor(int(s), j) : nullptr;
      if (!p) continue;
      for (const auto& pi : p->params()) {
        const auto it = sl.taps.find(pi.id);
        // Primero por el nombre, que es gratis; recién después se le preguntan valores al plugin.
        const auto kind = kind_by_name(*p, pi);
        if (it == sl.taps.end() && (kind == TimeKind::Time || time_kind(*p, pi) == TimeKind::None)) continue;
        Json o = Json::object();
        o["strip"] = int(s);
        o["slot"] = j;
        o["plugin"] = sl.name;
        o["id"] = pi.id;
        o["name"] = pi.name;
        o["kind"] = kind == TimeKind::Delay ? "delay" : kind == TimeKind::PreDelay ? "predelay" : "time";
        o["div"] = it == sl.taps.end() ? "" : it->second;
        if (const auto ms = value_ms(*p, pi, p->get_param(pi.id))) o["ms"] = std::round(*ms * 10) / 10;
        if (const Division* d = it == sl.taps.end() ? nullptr : find_division(it->second)) {
          const auto m = match_time(*p, pi, division_ms(*d, bpm_));
          o["factor"] = m ? m->factor : 0.0;  // 0 = no se puede con este parámetro
        }
        arr.push_back(o);
      }
    }
  }
  return arr;
}

bool MixerApi::load_file(std::string& error) {
  if (defaults_.is_null()) defaults_ = snapshot();
  if (state_file_.empty()) return true;
  std::ifstream f(state_file_);
  if (!f) return true;  // primera vez: no hay archivo todavía
  std::stringstream ss;
  ss << f.rdbuf();
  Json j;
  if (!Json::parse(ss.str(), j, error)) {
    error = state_file_ + ": " + error;
    return false;
  }
  return apply_file_json(j, error);
}

bool MixerApi::apply_file_json(const Json& j, std::string& error) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    scenes_.clear();
    for (const auto& sc : j.get("scenes").items()) {
      scenes_.push_back({sc.get("name").as_string(), sc.get("snapshot")});
    }
    current_scene_ = j.get("scene").as_int(-1);
    show_name_ = j.get("show").as_string();
    show_dirty_ = j.get("show_dirty").as_bool();
  }
  if (!j.get("current").has("key")) key_set_ = false;
  if (!j.get("current").has("tempo")) {
    set_tempo(kDefaultBpm);
    tempo_set_ = false;
  }
  return apply(j.get("current"), error);
}

Json MixerApi::file_json() const {
  Json j = Json::object();
  j["version"] = 1;
  j["current"] = snapshot();
  std::lock_guard<std::mutex> lk(mutex_);
  Json scenes = Json::array();
  for (const auto& sc : scenes_) {
    Json o = Json::object();
    o["name"] = sc.name;
    o["snapshot"] = sc.snap;
    scenes.push_back(o);
  }
  j["scenes"] = scenes;
  j["scene"] = current_scene_;
  j["show"] = show_name_;
  j["show_dirty"] = show_dirty_;
  return j;
}

namespace {
bool write_atomic(const std::string& path, const std::string& text, std::string& error) {
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary);
    if (!f) {
      error = "no pude escribir " + tmp;
      return false;
    }
    f << text << "\n";
    if (!f) {
      error = "no pude escribir " + tmp;
      return false;
    }
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    error = "no pude reemplazar " + path;
    return false;
  }
  return true;
}
const char* kShowExt = ".dspshow";
}  // namespace

bool MixerApi::save_file(std::string& error) const {
  if (state_file_.empty()) return true;
  return write_atomic(state_file_, file_json().dump(), error);
}

void MixerApi::flush_save() {
  bool pending;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    pending = save_pending_;
    save_pending_ = false;
  }
  if (pending) {
    std::string e;
    save_file(e);
  }
}

std::string MixerApi::show_path(const std::string& raw, std::string& error) const {
  std::string name = raw;
  while (!name.empty() && name.back() == ' ') name.pop_back();
  while (!name.empty() && name.front() == ' ') name.erase(0, 1);
  if (name.size() > std::char_traits<char>::length(kShowExt) &&
      name.compare(name.size() - std::char_traits<char>::length(kShowExt), std::string::npos, kShowExt) == 0) {
    name.resize(name.size() - std::char_traits<char>::length(kShowExt));
  }
  if (name.empty()) {
    error = "el show necesita un nombre";
    return "";
  }
  if (name.size() > 100 || name[0] == '.' || name.find_first_of("/\\:") != std::string::npos) {
    error = "nombre de show inválido (sin / \\ : ni punto al principio)";
    return "";
  }
  for (unsigned char c : name) {
    if (c < 32) {
      error = "nombre de show inválido";
      return "";
    }
  }
  if (shows_dir_.empty()) {
    error = "no hay carpeta de shows configurada";
    return "";
  }
  std::error_code ec;
  std::filesystem::create_directories(shows_dir_, ec);
  return shows_dir_ + "/" + name + kShowExt;
}

std::vector<std::string> MixerApi::list_shows() const {
  std::vector<std::string> out;
  if (shows_dir_.empty()) return out;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(shows_dir_, ec)) {
    const auto p = e.path();
    if (p.extension() == kShowExt && e.is_regular_file(ec)) out.push_back(p.stem().string());
  }
  std::sort(out.begin(), out.end());
  return out;
}

bool MixerApi::save_show(const std::string& name, std::string& error) {
  const std::string path = show_path(name, error);
  if (path.empty()) return false;
  const std::string clean = std::filesystem::path(path).stem().string();
  std::string old_name;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    old_name = show_name_;
    show_name_ = clean;
    show_dirty_ = false;
  }
  Json j = file_json();
  j["show_dirty"] = false;
  if (!write_atomic(path, j.dump(), error)) {
    std::lock_guard<std::mutex> lk(mutex_);
    show_name_ = old_name;
    show_dirty_ = true;
    return false;
  }
  return true;
}

bool MixerApi::open_show(const std::string& name, std::string& error) {
  const std::string path = show_path(name, error);
  if (path.empty()) return false;
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    error = "no existe el show \"" + name + "\"";
    return false;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  Json j;
  if (!Json::parse(ss.str(), j, error) || !j.get("current").is_object()) {
    error = "el archivo del show \"" + name + "\" está dañado" + (error.empty() ? "" : ": " + error);
    return false;
  }
  j["show"] = std::filesystem::path(path).stem().string();
  j["show_dirty"] = false;
  const bool ok = apply_file_json(j, error);
  {
    // Un plugin que no cargó deja el show distinto del archivo.
    std::lock_guard<std::mutex> lk(mutex_);
    show_dirty_ = !ok;
  }
  return ok;
}

bool MixerApi::import_show(const std::string& name, const std::string& data, std::string& error) {
  Json j;
  if (!Json::parse(data, j, error) || !j.get("current").is_object()) {
    error = "el archivo no es un show válido";
    return false;
  }
  const std::string path = show_path(name, error);
  if (path.empty()) return false;
  if (!write_atomic(path, data, error)) return false;
  return open_show(name, error);
}

void MixerApi::new_show() {
  std::string e;
  key_set_ = false;
  key_results_ = Json::array();
  set_tempo(kDefaultBpm);
  tempo_set_ = false;
  if (!defaults_.is_null()) apply(defaults_, e);
  const auto info = mixer_.info();
  for (size_t i = 0; i < info.size(); ++i) {
    for (int j = 0; j < mixer::kAllSlots; ++j) {
      if (info[i].slots[size_t(j)].used) mixer_.remove(int(i), j, e);
    }
  }
  std::lock_guard<std::mutex> lk(mutex_);
  scenes_.clear();
  current_scene_ = -1;
  show_name_.clear();
  show_dirty_ = false;
}

std::string MixerApi::handle(const std::string& text, bool& changed) {
  changed = false;
  Json m;
  std::string err;
  if (!Json::parse(text, m, err)) return error_msg("JSON inválido: " + err);
  const std::string cmd = m.get("cmd").as_string();
  const int strip = m.get("strip").as_int(-1);
  const int slot = m.get("slot").as_int(-1);
  bool ok = true;

  if (cmd == "strip.set") {
    if (m.has("name")) ok = ok && mixer_.set_name(strip, m.get("name").as_string(), err);
    if (m.has("mute")) ok = ok && mixer_.set_mute(strip, m.get("mute").as_bool(), err);
    if (m.has("bypass")) ok = ok && mixer_.set_strip_bypass(strip, m.get("bypass").as_bool(), err);
    if (m.has("input")) ok = ok && mixer_.set_input(strip, m.get("input").as_int(-1), err);
    if (m.has("output")) ok = ok && mixer_.set_output(strip, m.get("output").as_int(-1), err);
    if (m.has("stereo")) ok = ok && mixer_.set_stereo(strip, m.get("stereo").as_bool(), err);
    if (m.has("stereo_from")) ok = ok && mixer_.set_stereo_from(strip, m.get("stereo_from").as_int(-1), err);
    if (m.has("output_r")) ok = ok && mixer_.set_output_r(strip, m.get("output_r").as_int(-1), err);
    if (m.has("group")) ok = ok && mixer_.set_group(strip, m.get("group").as_int(0), err);
  } else if (cmd == "slot.insert") {
    ok = mixer_.insert(strip, slot, m.get("plugin").as_string(), err);
    if (ok && slot == mixer::kPitchSlot && key_set_) {
      // Un plugin de afinación nuevo toma la tonalidad global.
      Json r = apply_key_to(strip);
      Json res = Json::array();
      for (const auto& x : key_results_.items())
        if (x.get("strip").as_int(-1) != strip) res.push_back(x);
      if (!r.is_null()) res.push_back(r);
      key_results_ = res;
    }
  } else if (cmd == "key.set") {
    const std::string letter = m.get("letter").as_string(), acc = m.get("acc").as_string();
    if (!root_from(letter, acc)) return error_msg("tonalidad inválida: " + letter + acc);
    key_set_ = true;
    key_letter_ = letter;
    key_acc_ = acc;
    key_scale_ = m.get("scale").as_string().empty() ? "major" : m.get("scale").as_string();
    Json res = apply_key_all();
    std::string e;
    save_file(e);
    changed = true;
    Json j = Json::object();
    j["type"] = "key_result";
    j["results"] = res;
    return j.dump();
  } else if (cmd == "tempo.set") {
    const double bpm = m.get("bpm").as_number();
    if (!(bpm >= kMinBpm && bpm <= kMaxBpm)) return error_msg("tempo inválido (de 20 a 400 BPM)");
    set_tempo(std::round(bpm * 10) / 10);
    // Con TAP llegan varios seguidos: el archivo se guarda en flush_save().
    std::lock_guard<std::mutex> lk(mutex_);
    save_pending_ = true;
    show_dirty_ = true;
    changed = true;
    return "";
  } else if (cmd == "tap.link") {
    const std::string div = m.get("div").as_string();
    const uint32_t id = uint32_t(m.get("id").as_number());
    if (!div.empty()) {
      if (slot >= mixer::kSlots) return error_msg("ese slot no se vincula al tempo");
      if (!find_division(div)) return error_msg("figura inválida: " + div);
      const auto p = mixer_.processor(strip, slot);
      if (!p) return error_msg("el slot está vacío");
      bool time = false;
      for (const auto& pi : p->params()) time = time || (pi.id == id && time_kind(*p, pi) != TimeKind::None);
      if (!time) return error_msg("ese parámetro no es un tiempo en ms o segundos");
    }
    ok = mixer_.set_tap(strip, slot, id, div, err);
    if (ok) {
      tempo_set_ = true;
      sync_slot(strip, slot);
    }
  } else if (cmd == "tap.list") {
    Json j = Json::object();
    j["type"] = "taps";
    j["items"] = taps_json();
    return j.dump();
  } else if (cmd == "slot.remove") {
    ok = mixer_.remove(strip, slot, err);
  } else if (cmd == "strip.clear") {
    // Quita todos los plugins del canal (también el de afinación) y lo vuelve a mono.
    const auto info = mixer_.info();
    if (strip < 0 || size_t(strip) >= info.size()) return error_msg("canal inválido");
    ok = true;
    for (int j = 0; j < mixer::kAllSlots && ok; ++j)
      if (info[size_t(strip)].slots[size_t(j)].used) ok = mixer_.remove(strip, j, err);
    if (ok) ok = mixer_.set_stereo_from(strip, -1, err);
  } else if (cmd == "slot.move" || cmd == "slot.copy") {
    const int from = cmd == "slot.copy" ? slot : m.get("from").as_int(-1);
    const int to = cmd == "slot.copy" ? m.get("to_slot").as_int(-1) : m.get("to").as_int(-1);
    const int to_strip = m.get("to_strip").as_int(strip);
    const auto info = mixer_.info();
    if (cmd == "slot.move" && to_strip == strip) {
      ok = mixer_.move(strip, from, to, err);
    } else if (strip < 0 || size_t(strip) >= info.size() || to_strip < 0 || size_t(to_strip) >= info.size() ||
               from < 0 || from >= mixer::kAllSlots || to < 0 || to >= mixer::kAllSlots) {
      return error_msg("canal o slot inválido");
    } else if (!info[size_t(strip)].slots[size_t(from)].used) {
      return error_msg("el slot está vacío");
    } else if (to_strip == strip && to == from) {
      return "";
    } else {
      // Copia: mismo plugin con su estado completo (como Option + arrastrar en un DAW).
      const Json so = slot_json(strip, from, info[size_t(strip)].slots[size_t(from)]);
      ok = apply_slot(to_strip, to, so, info[size_t(to_strip)].slots[size_t(to)], err);
      if (ok && cmd == "slot.move") ok = mixer_.remove(strip, from, err);
    }
  } else if (cmd == "slot.bypass") {
    ok = mixer_.set_slot_bypass(strip, slot, m.get("value").as_bool(), err);
  } else if (cmd == "tune.bypass") {
    // Bypass (o activación) de los plugins de afinación de todos los canales a la vez;
    // los demás plugins no se tocan.
    const bool v = m.get("value").as_bool();
    const auto info = mixer_.info();
    for (size_t i = 0; i < info.size() && ok; ++i)
      if (info[i].slots[size_t(mixer::kPitchSlot)].used)
        ok = mixer_.set_slot_bypass(int(i), mixer::kPitchSlot, v, err);
  } else if (cmd == "slot.param") {
    ok = mixer_.set_param(strip, slot, uint32_t(m.get("id").as_int()), float(m.get("value").as_number()),
                          err);
    if (ok) {
      // Al arrastrar llegan muchos por segundo: el archivo se guarda en flush_save().
      {
        std::lock_guard<std::mutex> lk(mutex_);
        save_pending_ = true;
        if (!show_dirty_) changed = true;  // avisar una vez que el show tiene cambios
        show_dirty_ = true;
      }
      // Respuesta solo para quien lo cambió: el texto del valor ("-6.0 dB").
      const uint32_t id = uint32_t(m.get("id").as_int());
      const float v = float(m.get("value").as_number());
      Json j = Json::object();
      j["type"] = "param";
      j["strip"] = strip;
      j["slot"] = slot;
      j["id"] = id;
      j["value"] = v;
      j["text"] = mixer_.param_text(strip, slot, id, v);
      return j.dump();
    }
  } else if (cmd == "slot.params") {
    std::vector<host::ParamInfo> ps;
    std::vector<float> vals;
    if (!mixer_.params(strip, slot, ps, vals, err)) return error_msg(err);
    Json j = Json::object();
    j["type"] = "params";
    j["strip"] = strip;
    j["slot"] = slot;
    Json arr = Json::array();
    for (size_t k = 0; k < ps.size(); ++k) {
      Json p = Json::object();
      p["id"] = ps[k].id;
      p["name"] = ps[k].name;
      p["min"] = ps[k].min;
      p["max"] = ps[k].max;
      p["default"] = ps[k].def;
      p["unit"] = ps[k].unit;
      p["value"] = vals[k];
      p["text"] = mixer_.param_text(strip, slot, ps[k].id, vals[k]);
      // Posiciones fijas (para botones y perillas por pasos en vez de un slider continuo).
      Json ch = param_choices(strip, slot, ps[k]);
      p["steps"] = ch.size() ? int(ch.size()) - 1 : 0;
      if (ch.size()) p["choices"] = ch;
      arr.push_back(p);
    }
    j["params"] = arr;
    const auto info = mixer_.info();
    if (const auto p = mixer_.processor(strip, slot); p && slot < mixer::kSlots) {
      // Los tiempos se pueden vincular al tempo general.
      Json taps = Json::object();
      for (const auto& pi : ps) {
        if (time_kind(*p, pi) == TimeKind::None) continue;
        const auto& t = info[size_t(strip)].slots[size_t(slot)].taps;
        const auto it = t.find(pi.id);
        taps[std::to_string(pi.id)] = it == t.end() ? "" : it->second;
      }
      j["taps"] = taps;
    }
    if (strip >= 0 && size_t(strip) < info.size()) j["name"] = info[size_t(strip)].slots[size_t(slot)].name;
    return j.dump();
  } else if (cmd == "slot.editor") {
    // Abre o cierra la ventana propia del plugin en la pantalla de la Mac.
    auto p = mixer_.processor(strip, slot);
    if (!p) return error_msg("el slot está vacío");
    if (m.get("open").as_bool(true)) {
      const auto info = mixer_.info();
      const std::string title = info[size_t(strip)].slots[size_t(slot)].name + " · " + info[size_t(strip)].name;
      if (!host::open_editor(p, title, err)) return error_msg(err);
    } else {
      host::close_editor(p.get());
    }
    changed = true;
    return "";
  } else if (cmd == "strip.copy") {
    const auto info = mixer_.info();
    if (strip < 0 || size_t(strip) >= info.size()) return error_msg("canal inválido");
    const Json snap = snapshot();
    std::lock_guard<std::mutex> lk(mutex_);
    strip_clip_ = snap.get("strips")[size_t(strip)];
    Json j = Json::object();
    j["type"] = "strip_copied";
    j["strip"] = strip;
    j["name"] = info[size_t(strip)].name;
    return j.dump();
  } else if (cmd == "strip.paste") {
    Json o;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      o = strip_clip_;
    }
    if (!o.is_object()) return error_msg("primero copiá un canal");
    const auto info = mixer_.info();
    if (strip < 0 || size_t(strip) >= info.size()) return error_msg("canal inválido");
    // El destino conserva su nombre, entrada y salidas.
    Json c = Json::object();
    for (const auto& [k, v] : o.members())
      if (k != "name" && k != "input" && k != "output" && k != "output_r") c[k] = v;
    ok = apply_strip(strip, c, info[size_t(strip)], err);
    changed = true;
  } else if (cmd == "catalog") {
    return catalog_message();
  } else if (cmd == "show.list") {
    Json j = Json::object();
    j["type"] = "shows";
    Json arr = Json::array();
    for (const auto& n : list_shows()) arr.push_back(n);
    j["items"] = arr;
    std::lock_guard<std::mutex> lk(mutex_);
    j["current"] = show_name_;
    return j.dump();
  } else if (cmd == "show.save" || cmd == "show.open" || cmd == "show.new" || cmd == "show.import" ||
             cmd == "show.delete") {
    const std::string name = m.get("name").as_string();
    if (cmd == "show.save") {
      ok = save_show(name, err);
    } else if (cmd == "show.open") {
      ok = open_show(name, err);
      changed = true;  // aunque falle un plugin, el resto se cargó
    } else if (cmd == "show.import") {
      ok = import_show(name, m.get("data").as_string(), err);
      changed = true;
    } else if (cmd == "show.delete") {
      const std::string path = show_path(name, err);
      ok = !path.empty() && std::remove(path.c_str()) == 0;
      if (!ok && err.empty()) err = "no pude borrar el show \"" + name + "\"";
      if (ok) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (show_name_ == std::filesystem::path(path).stem().string()) show_name_.clear();
      }
    } else {
      new_show();
    }
    host::close_editors_not_in(mixer_.processors());
    if (!ok && !changed) return error_msg(err);
    changed = true;
    std::string e;
    save_file(e);
    return ok ? "" : error_msg(err);
  } else if (cmd == "show.export") {
    std::string name = m.get("name").as_string();
    std::string data;
    if (name.empty()) {
      // El show actual, tal como está ahora (con los cambios sin guardar).
      Json j = file_json();
      j["show_dirty"] = false;
      data = j.dump();
      std::lock_guard<std::mutex> lk(mutex_);
      name = show_name_.empty() ? "Show" : show_name_;
    } else {
      const std::string path = show_path(name, err);
      if (path.empty()) return error_msg(err);
      std::ifstream f(path, std::ios::binary);
      if (!f) return error_msg("no existe el show \"" + name + "\"");
      std::stringstream ss;
      ss << f.rdbuf();
      data = ss.str();
    }
    Json j = Json::object();
    j["type"] = "show_data";
    j["name"] = name;
    j["data"] = data;
    return j.dump();
  } else if (cmd == "scene.save") {
    const int idx = m.get("index").as_int(-1);
    if (idx < 0 || idx >= 99) return error_msg("número de escena inválido");
    Json snap = snapshot();
    std::lock_guard<std::mutex> lk(mutex_);
    if (scenes_.size() <= size_t(idx)) scenes_.resize(size_t(idx) + 1);
    auto& sc = scenes_[size_t(idx)];
    if (m.has("name")) sc.name = m.get("name").as_string();
    if (sc.name.empty()) sc.name = "Escena " + std::to_string(idx + 1);
    sc.snap = std::move(snap);
    current_scene_ = idx;
  } else if (cmd == "scene.recall") {
    const int idx = m.get("index").as_int(-1);
    Json snap;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      if (idx < 0 || size_t(idx) >= scenes_.size() || scenes_[size_t(idx)].snap.is_null()) {
        return error_msg("la escena " + std::to_string(idx + 1) + " está vacía");
      }
      snap = scenes_[size_t(idx)].snap;
      current_scene_ = idx;
    }
    ok = apply(snap, err);
    changed = true;  // aunque falle un plugin, el resto se aplicó
  } else {
    return error_msg("comando desconocido: " + cmd);
  }

  host::close_editors_not_in(mixer_.processors());
  if (!ok && !changed) return error_msg(err);
  changed = true;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    show_dirty_ = true;
    save_pending_ = false;
  }
  std::string e;
  save_file(e);
  return ok ? "" : error_msg(err);
}

}  // namespace dspaes::control
