#include "control/mixer_api.hpp"
#include "control/key_sync.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "host/editor.hpp"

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
  j["key"] = key_json();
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
  return j.dump();
}

std::string MixerApi::catalog_message() const {
  Json j = Json::object();
  j["type"] = "catalog";
  Json arr = Json::array();
  for (const auto& e : mixer_.catalog()) {
    Json o = Json::object();
    o["id"] = e.id;
    o["name"] = e.name;
    o["maker"] = e.maker;
    o["format"] = e.format;
    o["pitch"] = mixer::is_pitch_plugin(e);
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
    o["mute"] = s.mute;
    o["bypass"] = s.bypass;
    o["group"] = s.group;
    Json slots = Json::array();
    for (int j = 0; j < mixer::kSlots; ++j) {
      const auto& sl = s.slots[size_t(j)];
      if (!sl.used) {
        slots.push_back(Json());
        continue;
      }
      Json so = Json::object();
      so["id"] = sl.id;
      so["bypass"] = sl.bypass;
      std::vector<host::ParamInfo> ps;
      std::vector<float> vals;
      std::string e;
      Json params = Json::object();
      if (mixer_.params(int(i), j, ps, vals, e)) {
        for (size_t k = 0; k < ps.size(); ++k) params[std::to_string(ps[k].id)] = vals[k];
      }
      so["params"] = params;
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
  return snap;
}

bool MixerApi::apply(const Json& snap, std::string& error) {
  const auto cur = mixer_.info();
  const auto& strips = snap.get("strips");
  std::string first_error;
  auto note = [&](const std::string& e) {
    if (first_error.empty()) first_error = e;
  };
  for (size_t i = 0; i < strips.size() && i < cur.size(); ++i) {
    const auto& o = strips[i];
    const int s = int(i);
    std::string e;
    if (o.has("name")) mixer_.set_name(s, o.get("name").as_string(), e);
    if (o.has("input") && !mixer_.set_input(s, o.get("input").as_int(-1), e)) note(e);
    if (o.has("output") && !mixer_.set_output(s, o.get("output").as_int(-1), e)) note(e);
    if (!mixer_.set_stereo(s, o.get("stereo").as_bool(), e)) note(e);
    if (o.has("output_r") && !mixer_.set_output_r(s, o.get("output_r").as_int(-1), e)) note(e);
    mixer_.set_mute(s, o.get("mute").as_bool(), e);
    mixer_.set_strip_bypass(s, o.get("bypass").as_bool(), e);
    if (!mixer_.set_group(s, o.get("group").as_int(0), e)) note(e);
    const auto& slots = o.get("slots");
    for (int j = 0; j < mixer::kSlots; ++j) {
      const auto& so = slots[size_t(j)];
      const auto& have = cur[i].slots[size_t(j)];
      if (so.is_null()) {
        if (have.used) mixer_.remove(s, j, e);
        continue;
      }
      const std::string id = so.get("id").as_string();
      // Si ya está el mismo plugin, solo se cambian los parámetros (no se recarga).
      if (!have.used || have.id != id) {
        if (!mixer_.insert(s, j, id, e)) {
          note("canal " + std::to_string(s + 1) + ", slot " + std::to_string(j + 1) + ": " + e);
          mixer_.remove(s, j, e);
          continue;
        }
      }
      mixer_.set_slot_bypass(s, j, so.get("bypass").as_bool(), e);
      for (const auto& [k, v] : so.get("params").members()) {
        mixer_.set_param(s, j, uint32_t(std::stoul(k)), float(v.as_number()), e);
      }
    }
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

bool MixerApi::load_file(std::string& error) {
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
  {
    std::lock_guard<std::mutex> lk(mutex_);
    scenes_.clear();
    for (const auto& sc : j.get("scenes").items()) {
      scenes_.push_back({sc.get("name").as_string(), sc.get("snapshot")});
    }
    current_scene_ = j.get("scene").as_int(-1);
  }
  return apply(j.get("current"), error);
}

bool MixerApi::save_file(std::string& error) const {
  if (state_file_.empty()) return true;
  Json j = Json::object();
  j["version"] = 1;
  j["current"] = snapshot();
  {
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
  }
  const std::string tmp = state_file_ + ".tmp";
  {
    std::ofstream f(tmp);
    if (!f) {
      error = "no pude escribir " + tmp;
      return false;
    }
    f << j.dump() << "\n";
  }
  if (std::rename(tmp.c_str(), state_file_.c_str()) != 0) {
    error = "no pude reemplazar " + state_file_;
    return false;
  }
  return true;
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
  } else if (cmd == "slot.remove") {
    ok = mixer_.remove(strip, slot, err);
  } else if (cmd == "slot.move") {
    ok = mixer_.move(strip, m.get("from").as_int(-1), m.get("to").as_int(-1), err);
  } else if (cmd == "slot.bypass") {
    ok = mixer_.set_slot_bypass(strip, slot, m.get("value").as_bool(), err);
  } else if (cmd == "slot.param") {
    ok = mixer_.set_param(strip, slot, uint32_t(m.get("id").as_int()), float(m.get("value").as_number()),
                          err);
    if (ok) {
      std::string e;
      save_file(e);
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
      arr.push_back(p);
    }
    j["params"] = arr;
    const auto info = mixer_.info();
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
  } else if (cmd == "catalog") {
    return catalog_message();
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
  std::string e;
  save_file(e);
  return ok ? "" : error_msg(err);
}

}  // namespace dspaes::control
