#include "mixer/mixer.hpp"

#include <algorithm>
#include <cmath>
#include <thread>

#if defined(DSP_WITH_VST3)
#include "host/vst3_processor.hpp"
#endif

namespace dspaes::mixer {

std::unique_ptr<host::Processor> default_factory(const CatalogEntry& e, int channels,
                                                 std::string& error) {
  (void)channels;
  if (e.id.rfind("builtin:", 0) == 0) {
    return host::create_processor(e.id.substr(8), {}, error);
  }
  if (e.id.rfind("au:", 0) == 0) {
    const std::string v = pick_variant(e, channels);
    if (v.empty()) {
      error = "el plugin " + e.name + " no tiene variantes instaladas";
      return nullptr;
    }
    return host::create_processor("au", {v}, error);
  }
  if (e.id.rfind("vst3:", 0) == 0) {
#if defined(DSP_WITH_VST3)
    const std::string v = pick_variant(e, channels);
    const auto a = v.find('|'), b = v.find('|', a + 1);
    if (a == std::string::npos || b == std::string::npos) {
      error = "el plugin " + e.name + " no tiene variantes instaladas";
      return nullptr;
    }
    return host::Vst3Processor::create(v.substr(0, a), v.substr(a + 1, b - a - 1), error);
#else
    error = "este programa se compiló sin soporte VST3";
    return nullptr;
#endif
  }
  error = "plugin desconocido: " + e.id;
  return nullptr;
}

Mixer::Mixer(int strips, int inputs, double sample_rate, uint32_t max_frames)
    : inputs_(inputs),
      outputs_(strips),
      rate_(sample_rate),
      max_frames_(max_frames),
      model_(size_t(strips)),
      ctl_(new StripCtl[size_t(strips)]),
      factory_(default_factory),
      scratch_(size_t(strips) * 2, std::vector<float>(max_frames, 0.0f)),
      last_meter_(std::chrono::steady_clock::now()) {
  for (auto& d : dry_) d.assign(max_frames, 0.0f);
  for (int s = 0; s < strips; ++s) {
    model_[size_t(s)].name = "Canal " + std::to_string(s + 1);
    ctl_[size_t(s)].input = s < inputs ? s : -1;
    ctl_[size_t(s)].output = s;
  }
  std::lock_guard<std::mutex> lk(mutex_);
  publish();
}

Mixer::~Mixer() { delete graph_.exchange(nullptr); }

void Mixer::set_catalog(std::vector<CatalogEntry> c) {
  std::lock_guard<std::mutex> lk(mutex_);
  catalog_ = std::move(c);
}

void Mixer::set_factory(ProcessorFactory f) {
  std::lock_guard<std::mutex> lk(mutex_);
  factory_ = std::move(f);
}

std::vector<CatalogEntry> Mixer::catalog() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return catalog_;
}

bool Mixer::check(int strip, int slot, std::string& error) const {
  if (strip < 0 || strip >= int(model_.size())) {
    error = "canal inválido: " + std::to_string(strip + 1);
    return false;
  }
  if (slot < -1 || slot >= kAllSlots) {
    error = "slot inválido: " + std::to_string(slot + 1);
    return false;
  }
  return true;
}

uint32_t Mixer::strip_latency(const StripModel& s) const {
  uint32_t l = 0;
  for (const auto& sl : s.slots) {
    if (sl.proc) l += sl.proc->latency_samples();
  }
  return l;
}

namespace {
// Canales con los que trabaja un slot cuando el canal es estéreo desde `from`.
// (los de de-feedback y afinación van antes que los slots comunes: siempre en mono)
int slot_channels(int from, int slot) { return from >= 0 && slot < kSlots && slot >= from ? 2 : 1; }
int slot_mode(int from, int slot) { return from >= 0 && slot == from ? 3 : slot_channels(from, slot); }

// Plugin que no acepta trabajar en mono (por ejemplo ValhallaVintageVerb, solo estéreo) en un
// lugar mono: se lo corre con 1 entrada y 2 salidas (o 2 y 2, con la entrada duplicada) y se
// vuelve a mono sumando L y R a la mitad.
class MonoFold : public host::Processor {
 public:
  MonoFold(std::unique_ptr<host::Processor> inner, bool dup_input, uint32_t max_frames)
      : inner_(std::move(inner)), dup_(dup_input), r_(std::max<uint32_t>(max_frames, 4096), 0.0f) {}
  std::string name() const override { return inner_->name(); }
  bool prepare(double, uint32_t, int, std::string&) override { return true; }  // ya preparado
  void process(float* const* io, int, uint32_t n) override {
    if (n > r_.size()) return;
    float* l = io[0];
    if (dup_) std::copy(l, l + n, r_.data());
    float* both[2] = {l, r_.data()};
    inner_->process(both, 2, n);
    for (uint32_t i = 0; i < n; ++i) l[i] = 0.5f * (l[i] + r_[i]);
  }
  uint32_t latency_samples() const override { return inner_->latency_samples(); }
  std::vector<host::ParamInfo> params() const override { return inner_->params(); }
  bool set_param(uint32_t id, float v) override { return inner_->set_param(id, v); }
  float get_param(uint32_t id) const override { return inner_->get_param(id); }
  std::string param_text(uint32_t id, float v) const override { return inner_->param_text(id, v); }
  bool get_state(std::string& b) const override { return inner_->get_state(b); }
  bool set_state(const std::string& b) override { return inner_->set_state(b); }
  host::NativeKind native_kind() const override { return inner_->native_kind(); }
  void* native_handle() const override { return inner_->native_handle(); }
  void set_tempo(double bpm) override { inner_->set_tempo(bpm); }

 private:
  std::unique_ptr<host::Processor> inner_;
  bool dup_;
  std::vector<float> r_;
};

// Crea y prepara el plugin para su lugar. En el punto de conversión se prueba primero su
// versión Mono/Stereo (1 entrada, 2 salidas); si no tiene, la estéreo (con la entrada duplicada).
std::unique_ptr<host::Processor> load_for_mode(const ProcessorFactory& factory, const CatalogEntry& entry, int mode,
                                               double rate, uint32_t frames, std::string& error) {
  if (mode == 3) {
    std::string e;
    auto p = factory(entry, kMonoToStereo, e);
    if (p && p->prepare_io(rate, frames, 1, 2, e)) return p;
  }
  const int ch = mode == 1 ? 1 : 2;
  auto p = factory(entry, ch, error);
  if (!p) return nullptr;
  if (p->prepare(rate, frames, ch, error)) return p;
  if (mode != 1) return nullptr;
  // No acepta mono: se prueba como Mono/Stereo y después como estéreo, sumando a mono.
  std::string e;
  if (auto q = factory(entry, kMonoToStereo, e); q && q->prepare_io(rate, frames, 1, 2, e)) {
    error.clear();
    return std::make_unique<MonoFold>(std::move(q), true, frames);
  }
  if (auto q = factory(entry, 2, e); q && q->prepare(rate, frames, 2, e)) {
    error.clear();
    return std::make_unique<MonoFold>(std::move(q), true, frames);
  }
  return nullptr;
}
}  // namespace

void Mixer::publish() {
  // Compensación por grupo: todos los canales del grupo salen con la latencia del más lento.
  std::array<uint32_t, kGroups + 1> group_max{};
  for (const auto& s : model_) {
    if (s.group > 0) group_max[size_t(s.group)] = std::max(group_max[size_t(s.group)], strip_latency(s));
  }
  for (auto& s : model_) {
    const uint32_t want = s.group > 0 ? group_max[size_t(s.group)] - strip_latency(s) : 0;
    if (want != s.comp_samples || (want > 0 && !s.comp)) {
      s.comp_samples = want;
      s.comp.reset();
      if (want > 0) {
        auto d = std::make_shared<host::DelayProcessor>(want);
        std::string e;
        d->prepare(rate_, max_frames_, s.channels, e);
        s.comp = std::move(d);
      }
    }
  }

  auto* g = new Graph;
  g->strips.resize(model_.size());
  for (size_t i = 0; i < model_.size(); ++i) {
    for (int j = 0; j < kAllSlots; ++j) {
      g->strips[i].slots[size_t(j)].proc = model_[i].slots[size_t(j)].proc;
      g->strips[i].slots[size_t(j)].byp = model_[i].slots[size_t(j)].byp;
      g->strips[i].slots[size_t(j)].ch = model_[i].slots[size_t(j)].ch;
    }
    g->strips[i].comp = model_[i].comp;
    g->strips[i].channels = model_[i].channels;
    g->strips[i].stereo_from = model_[i].stereo_from;
  }
  Graph* old = graph_.exchange(g);
  // Esperar a que el hilo de audio suelte el grafo viejo antes de borrarlo.
  while (old && in_use_.load() == old) std::this_thread::sleep_for(std::chrono::microseconds(50));
  delete old;
}

bool Mixer::insert(int strip, int slot, const std::string& plugin_id, std::string& error) {
  if (!check(strip, slot, error) || slot < 0) {
    if (error.empty()) error = "slot inválido";
    return false;
  }
  CatalogEntry entry;
  ProcessorFactory factory;
  int mode = 1;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    mode = slot_mode(model_[size_t(strip)].stereo_from, slot);
    const auto it = std::find_if(catalog_.begin(), catalog_.end(),
                                 [&](const CatalogEntry& e) { return e.id == plugin_id; });
    if (it == catalog_.end()) {
      error = "no encuentro el plugin " + plugin_id;
      return false;
    }
    entry = *it;
    factory = factory_;
  }
  if (slot == kPitchSlot && !is_pitch_plugin(entry)) {
    error = entry.name + " no es un plugin de afinación (el slot de pitch acepta Auto-Tune, Waves Tune y similares)";
    return false;
  }
  // Cargar un plugin puede tardar: se hace sin bloquear el resto del control.
  const int ch = mode == 1 ? 1 : 2;
  std::unique_ptr<host::Processor> p = load_for_mode(factory, entry, mode, rate_, max_frames_, error);
  if (!p) return false;
  std::shared_ptr<host::DelayProcessor> byp;
  if (p->latency_samples() > 0) {
    byp = std::make_shared<host::DelayProcessor>(p->latency_samples());
    std::string e;
    byp->prepare(rate_, max_frames_, ch, e);
  }
  std::lock_guard<std::mutex> lk(mutex_);
  if (slot_mode(model_[size_t(strip)].stereo_from, slot) != mode) {
    error = "el canal cambió entre mono y estéreo mientras se cargaba el plugin";
    return false;
  }
  auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  sm.ch = ch;
  sm.mode = mode;
  sm.id = entry.id;
  sm.name = entry.name;
  sm.proc = std::shared_ptr<host::Processor>(std::move(p));
  sm.byp = std::move(byp);
  sm.taps.clear();
  sm.proc->set_tempo(tempo_);
  auto& sc = ctl_[size_t(strip)].slots[size_t(slot)];
  sc.bypass = false;
  sc.last_ns = sc.ns.load();
  sc.load = 0;
  publish();
  return true;
}

bool Mixer::remove(int strip, int slot, std::string& error) {
  if (!check(strip, slot, error) || slot < 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  if (!sm.proc) return true;
  sm = SlotModel{};
  ctl_[size_t(strip)].slots[size_t(slot)].bypass = false;
  ctl_[size_t(strip)].slots[size_t(slot)].load = 0;
  publish();
  return true;
}

bool Mixer::move(int strip, int from, int to, std::string& error) {
  if (!check(strip, from, error) || !check(strip, to, error) || from < 0 || to < 0) return false;
  if (from == to) return true;
  if ((from == kPitchSlot) != (to == kPitchSlot)) {
    error = "el slot de pitch no se puede intercambiar con los demás";
    return false;
  }
  if ((from == kFeedbackSlot) != (to == kFeedbackSlot)) {
    error = "el slot de de-feedback no se puede intercambiar con los demás";
    return false;
  }
  int sf = -1;
  {
  std::lock_guard<std::mutex> lk(mutex_);
  auto& slots = model_[size_t(strip)].slots;
  auto& ctl = ctl_[size_t(strip)].slots;
  std::swap(slots[size_t(from)], slots[size_t(to)]);
  // El punto donde el canal pasa a estéreo viaja con el plugin que lo convierte.
  auto& msf = model_[size_t(strip)].stereo_from;
  if (msf == from) msf = to;
  else if (msf == to && slots[size_t(from)].proc) msf = from;
  sf = msf;
  const bool a = ctl[size_t(from)].bypass.load(), b = ctl[size_t(to)].bypass.load();
  ctl[size_t(from)].bypass = b;
  ctl[size_t(to)].bypass = a;
  std::swap(ctl[size_t(from)].load, ctl[size_t(to)].load);
  for (auto i : {from, to}) ctl[size_t(i)].last_ns = ctl[size_t(i)].ns.load();
  publish();
  }
  // Si un plugin cruzó entre la parte mono y la estéreo, se recarga con sus canales nuevos.
  return set_stereo_from(strip, sf, error);
}

bool Mixer::set_slot_bypass(int strip, int slot, bool v, std::string& error) {
  if (!check(strip, slot, error) || slot < 0) return false;
  ctl_[size_t(strip)].slots[size_t(slot)].bypass = v;
  return true;
}

bool Mixer::set_strip_bypass(int strip, bool v, std::string& error) {
  if (!check(strip, -1, error)) return false;
  ctl_[size_t(strip)].bypass = v;
  return true;
}

bool Mixer::set_mute(int strip, bool v, std::string& error) {
  if (!check(strip, -1, error)) return false;
  ctl_[size_t(strip)].mute = v;
  return true;
}

bool Mixer::set_input(int strip, int input, std::string& error) {
  if (!check(strip, -1, error)) return false;
  if (input < -1 || input >= inputs_) {
    error = "entrada inválida: " + std::to_string(input + 1);
    return false;
  }
  ctl_[size_t(strip)].input = input;
  return true;
}

void Mixer::set_output_count(int n) {
  outputs_ = std::max(0, n);
  for (size_t s = 0; s < model_.size(); ++s) ctl_[s].output = int(s) < outputs_ ? int(s) : -1;
}

bool Mixer::set_output(int strip, int output, std::string& error) {
  if (!check(strip, -1, error)) return false;
  if (output < -1 || output >= outputs_) {
    error = "salida inválida: " + std::to_string(output + 1);
    return false;
  }
  ctl_[size_t(strip)].output = output;
  return true;
}

bool Mixer::set_output_r(int strip, int output, std::string& error) {
  if (!check(strip, -1, error)) return false;
  if (output < -1 || output >= outputs_) {
    error = "salida inválida: " + std::to_string(output + 1);
    return false;
  }
  ctl_[size_t(strip)].output_r = output;
  return true;
}

bool Mixer::set_stereo(int strip, bool stereo, std::string& error) {
  if (!check(strip, -1, error)) return false;
  int cur;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    cur = model_[size_t(strip)].stereo_from;
  }
  if (stereo == (cur >= 0)) return true;
  return set_stereo_from(strip, stereo ? 0 : -1, error);
}

bool Mixer::set_stereo_from(int strip, int from, std::string& error) {
  if (!check(strip, -1, error)) return false;
  if (from < -1 || from >= kSlots) {
    error = "slot inválido para pasar a estéreo";
    return false;
  }
  struct Old {
    CatalogEntry entry;
    std::shared_ptr<host::Processor> proc;
  };
  std::array<Old, kAllSlots> old;
  ProcessorFactory factory;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto& m = model_[size_t(strip)];
    for (int j = 0; j < kAllSlots; ++j) {
      const auto& sl = m.slots[size_t(j)];
      if (!sl.proc || sl.mode == slot_mode(from, j)) continue;
      const auto it = std::find_if(catalog_.begin(), catalog_.end(),
                                   [&](const CatalogEntry& e) { return e.id == sl.id; });
      old[size_t(j)].entry = it != catalog_.end() ? *it : CatalogEntry{sl.id, sl.name, "", {}, {}};
      old[size_t(j)].proc = sl.proc;
    }
    factory = factory_;
  }
  // Cargar los plugins nuevos fuera del lock; si alguno falla, el canal queda como estaba.
  std::array<SlotModel, kAllSlots> fresh;
  for (int j = 0; j < kAllSlots; ++j) {
    const auto& o = old[size_t(j)];
    if (!o.proc) continue;
    const int mode = slot_mode(from, j);
    const int ch = mode == 1 ? 1 : 2;
    std::string e;
    std::unique_ptr<host::Processor> p = load_for_mode(factory, o.entry, mode, rate_, max_frames_, e);
    if (!p) {
      error = o.entry.name + ": " + (e.empty() ? "no se pudo cargar en " + std::string(ch == 2 ? "estéreo" : "mono") : e);
      return false;
    }
    // Mismo ajuste: estado completo si el plugin lo da, si no, los parámetros.
    std::string blob;
    if (!(o.proc->get_state(blob) && p->set_state(blob))) {
      for (const auto& pi : o.proc->params()) p->set_param(pi.id, o.proc->get_param(pi.id));
    }
    auto& f = fresh[size_t(j)];
    f.id = o.entry.id;
    f.name = o.entry.name;
    f.ch = ch;
    f.mode = mode;
    if (p->latency_samples() > 0) {
      f.byp = std::make_shared<host::DelayProcessor>(p->latency_samples());
      f.byp->prepare(rate_, max_frames_, ch, e);
    }
    f.proc = std::shared_ptr<host::Processor>(std::move(p));
  }
  std::lock_guard<std::mutex> lk(mutex_);
  auto& m = model_[size_t(strip)];
  for (int j = 0; j < kAllSlots; ++j) {
    if (!old[size_t(j)].proc) continue;
    // Si mientras tanto cambió el slot, se respeta lo nuevo (si quedó con otros canales, se saca).
    if (m.slots[size_t(j)].proc == old[size_t(j)].proc) {
      fresh[size_t(j)].taps = m.slots[size_t(j)].taps;
      fresh[size_t(j)].proc->set_tempo(tempo_);
      m.slots[size_t(j)] = fresh[size_t(j)];
    }
    else if (m.slots[size_t(j)].proc && m.slots[size_t(j)].mode != slot_mode(from, j)) m.slots[size_t(j)] = SlotModel{};
  }
  const int ch = from >= 0 ? 2 : 1;
  m.stereo_from = from;
  if (m.channels != ch) {
    m.channels = ch;
    m.comp.reset();  // se rearma con la cantidad de canales nueva
    m.comp_samples = 0;
  }
  auto& c = ctl_[size_t(strip)];
  if (ch == 2 && c.output_r.load() < 0) {
    const int o = c.output.load();
    c.output_r = (o >= 0 && o + 1 < outputs_) ? o + 1 : o;
  }
  publish();
  return true;
}

bool Mixer::set_name(int strip, const std::string& name, std::string& error) {
  if (!check(strip, -1, error)) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  model_[size_t(strip)].name = name.substr(0, 32);
  return true;
}

bool Mixer::set_group(int strip, int group, std::string& error) {
  if (!check(strip, -1, error)) return false;
  if (group < 0 || group > kGroups) {
    error = "grupo de delay inválido: " + std::to_string(group);
    return false;
  }
  std::lock_guard<std::mutex> lk(mutex_);
  model_[size_t(strip)].group = group;
  publish();
  return true;
}

bool Mixer::params(int strip, int slot, std::vector<host::ParamInfo>& out,
                   std::vector<float>& values, std::string& error) const {
  if (!check(strip, slot, error) || slot < 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  const auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  if (!sm.proc) {
    error = "el slot está vacío";
    return false;
  }
  out = sm.proc->params();
  values.clear();
  for (const auto& p : out) values.push_back(sm.proc->get_param(p.id));
  return true;
}

bool Mixer::set_param(int strip, int slot, uint32_t id, float value, std::string& error) {
  if (!check(strip, slot, error) || slot < 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  const auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  if (!sm.proc) {
    error = "el slot está vacío";
    return false;
  }
  if (!sm.proc->set_param(id, value)) {
    error = "no pude cambiar el parámetro " + std::to_string(id);
    return false;
  }
  return true;
}

bool Mixer::set_tap(int strip, int slot, uint32_t id, const std::string& division, std::string& error) {
  if (!check(strip, slot, error) || slot < 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  if (!sm.proc) {
    error = "el slot está vacío";
    return false;
  }
  if (division.empty()) sm.taps.erase(id);
  else sm.taps[id] = division;
  return true;
}

void Mixer::set_tempo(double bpm) {
  std::lock_guard<std::mutex> lk(mutex_);
  tempo_ = bpm;
  for (auto& s : model_)
    for (auto& sl : s.slots)
      if (sl.proc) sl.proc->set_tempo(bpm);
}

std::shared_ptr<host::Processor> Mixer::processor(int strip, int slot) const {
  std::string e;
  if (!check(strip, slot, e) || slot < 0) return nullptr;
  std::lock_guard<std::mutex> lk(mutex_);
  return model_[size_t(strip)].slots[size_t(slot)].proc;
}

std::vector<const host::Processor*> Mixer::processors() const {
  std::lock_guard<std::mutex> lk(mutex_);
  std::vector<const host::Processor*> out;
  for (const auto& s : model_)
    for (const auto& sl : s.slots)
      if (sl.proc) out.push_back(sl.proc.get());
  return out;
}

std::string Mixer::param_text(int strip, int slot, uint32_t id, float value) const {
  std::string e;
  if (!check(strip, slot, e) || slot < 0) return "";
  std::lock_guard<std::mutex> lk(mutex_);
  const auto& sm = model_[size_t(strip)].slots[size_t(slot)];
  return sm.proc ? sm.proc->param_text(id, value) : "";
}

std::vector<StripInfo> Mixer::info() const {
  std::lock_guard<std::mutex> lk(mutex_);
  std::vector<StripInfo> out(model_.size());
  for (size_t i = 0; i < model_.size(); ++i) {
    const auto& m = model_[i];
    auto& o = out[i];
    o.name = m.name;
    o.group = m.group;
    o.input = ctl_[i].input;
    o.output = ctl_[i].output;
    o.output_r = ctl_[i].output_r;
    o.stereo = m.channels == 2;
    o.stereo_from = m.stereo_from;
    o.mute = ctl_[i].mute;
    o.bypass = ctl_[i].bypass;
    o.latency = strip_latency(m);
    o.comp = m.comp_samples;
    for (int j = 0; j < kAllSlots; ++j) {
      const auto& s = m.slots[size_t(j)];
      auto& so = o.slots[size_t(j)];
      so.used = bool(s.proc);
      if (!so.used) continue;
      so.id = s.id;
      so.name = s.name;
      so.bypass = ctl_[i].slots[size_t(j)].bypass;
      so.latency = s.proc->latency_samples();
      so.taps = s.taps;
    }
  }
  return out;
}

Meters Mixer::read_meters() {
  std::lock_guard<std::mutex> lk(mutex_);
  const auto now = std::chrono::steady_clock::now();
  const double elapsed = std::chrono::duration<double, std::nano>(now - last_meter_).count();
  last_meter_ = now;
  Meters m;
  const size_t n = model_.size();
  m.in_peak.resize(n);
  m.out_peak.resize(n);
  m.load.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& c = ctl_[i];
    m.in_peak[i] = c.in_peak.exchange(0.0f);
    m.out_peak[i] = c.out_peak.exchange(0.0f);
    for (int j = 0; j < kAllSlots; ++j) {
      auto& s = c.slots[size_t(j)];
      const uint64_t ns = s.ns.load();
      const double inst = elapsed > 0 ? double(ns - s.last_ns) / elapsed : 0.0;
      s.last_ns = ns;
      // Suavizado: la carga real de un plugin varía bloque a bloque.
      s.load = model_[i].slots[size_t(j)].proc ? float(0.8 * s.load + 0.2 * inst) : 0.0f;
      m.load[i][size_t(j)] = s.load;
      m.total_load += s.load;
    }
  }
  const uint64_t ens = engine_ns_.load();
  m.engine_load = elapsed > 0 ? float(double(ens - engine_last_ns_) / elapsed) : 0.0f;
  engine_last_ns_ = ens;
  m.engine_peak = engine_peak_.exchange(0.0f);
  m.overruns = overruns_.load();
  return m;
}

void Mixer::process_feedback(StripCtl& c, Graph::Slot& sl, bool on, float* const* io, int channels,
                             uint32_t frames) {
  float* dry[2] = {dry_[0].data(), dry_[1].data()};
  for (int k = 0; k < channels; ++k) std::copy(io[k], io[k] + frames, dry[k]);
  if (sl.byp) sl.byp->process(dry, channels, frames);  // misma latencia que el plugin
  if (c.fb_proc != sl.proc.get()) {
    c.fb_proc = sl.proc.get();
    c.fb_mix = 0.0f;
  }
  const auto t0 = std::chrono::steady_clock::now();
  sl.proc->set_active(on || c.fb_mix > 0.0f);  // al apagar, hasta que termina el fundido
  sl.proc->process(io, channels, frames);
  const auto t1 = std::chrono::steady_clock::now();
  c.slots[size_t(kFeedbackSlot)].ns.fetch_add(
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()), std::memory_order_relaxed);
  const float target = on ? 1.0f : 0.0f;
  const float step = 1.0f / (0.010f * float(rate_));  // 10 ms
  float mix = c.fb_mix;
  for (uint32_t i = 0; i < frames; ++i) {
    mix = mix < target ? std::min(target, mix + step) : std::max(target, mix - step);
    for (int k = 0; k < channels; ++k) io[k][i] = mix * io[k][i] + (1.0f - mix) * dry[k][i];
  }
  c.fb_mix = mix;
}

void Mixer::process(const float* const* in, int in_channels, float* const* out, int out_channels,
                    uint32_t frames) {
  const auto t_start = std::chrono::steady_clock::now();
  Graph* g;
  do {
    g = graph_.load();
    in_use_.store(g);
  } while (graph_.load() != g);

  if (frames > max_frames_) frames = max_frames_;
  const float ramp = 1.0f / (0.002f * float(rate_));  // mute en 2 ms, sin clicks
  for (int o = 0; o < out_channels; ++o) std::fill(out[o], out[o] + frames, 0.0f);
  const size_t n = g->strips.size();
  for (size_t s = 0; s < n; ++s) {
    auto& c = ctl_[s];
    auto& gs = g->strips[s];
    const int ch = gs.channels;
    float* buf = scratch_[2 * s].data();
    float* buf_r = scratch_[2 * s + 1].data();
    const int input = c.input.load(std::memory_order_relaxed);
    float pk = 0;
    if (input >= 0 && input < in_channels) {
      const float* src = in[input];
      for (uint32_t i = 0; i < frames; ++i) {
        buf[i] = src[i];
        pk = std::max(pk, std::fabs(src[i]));
      }
    } else {
      std::fill(buf, buf + frames, 0.0f);
    }
    if (pk > c.in_peak.load(std::memory_order_relaxed)) c.in_peak.store(pk, std::memory_order_relaxed);

    // Estéreo desde un slot: ahí la señal mono se copia a los dos lados y desde ese plugin en
    // adelante se trabaja en L/R.
    const int sf = gs.stereo_from;
    float* io[2] = {buf, buf_r};
    const bool strip_byp = c.bypass.load(std::memory_order_relaxed);
    for (int k = 0; k < kAllSlots; ++k) {
      // Primero el de-feedback, que necesita el micrófono sin procesar; después la afinación y
      // los slots 1..8.
      const int j = k == 0 ? kFeedbackSlot : k == 1 ? kPitchSlot : k - 2;
      if (j == sf) std::copy(buf, buf + frames, buf_r);
      auto& sl = gs.slots[size_t(j)];
      if (!sl.proc) continue;
      // (justo después de mover un plugin entre la parte mono y la estéreo, hasta que se
      // recarga, trabaja con los canales con los que fue preparado)
      const int sch = std::min(slot_channels(sf, j), sl.ch);
      const bool off = strip_byp || c.slots[size_t(j)].bypass.load(std::memory_order_relaxed);
      if (j == kFeedbackSlot) {
        process_feedback(c, sl, !off, io, sch, frames);
        continue;
      }
      if (off) {
        if (sl.byp) sl.byp->process(io, sch, frames);
        continue;
      }
      const auto t0 = std::chrono::steady_clock::now();
      sl.proc->process(io, sch, frames);
      const auto t1 = std::chrono::steady_clock::now();
      c.slots[size_t(j)].ns.fetch_add(
          uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()),
          std::memory_order_relaxed);
    }
    if (gs.comp) gs.comp->process(io, ch, frames);

    const float target = c.mute.load(std::memory_order_relaxed) ? 0.0f : 1.0f;
    float gain = c.gain;
    float opk = 0;
    const int output = c.output.load(std::memory_order_relaxed);
    float* dst = (output >= 0 && output < out_channels) ? out[output] : nullptr;
    const int output_r = c.output_r.load(std::memory_order_relaxed);
    float* dst_r = (ch == 2 && output_r >= 0 && output_r < out_channels) ? out[output_r] : nullptr;
    for (uint32_t i = 0; i < frames; ++i) {
      if (gain < target) gain = std::min(target, gain + ramp);
      else if (gain > target) gain = std::max(target, gain - ramp);
      const float v = buf[i] * gain;
      if (dst) dst[i] += v;
      opk = std::max(opk, std::fabs(v));
      if (ch == 2) {
        const float r = buf_r[i] * gain;
        if (dst_r) dst_r[i] += r;
        opk = std::max(opk, std::fabs(r));
      }
    }
    c.gain = gain;
    if (opk > c.out_peak.load(std::memory_order_relaxed)) c.out_peak.store(opk, std::memory_order_relaxed);
  }
  in_use_.store(nullptr);
  const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t_start).count();
  engine_ns_.fetch_add(uint64_t(ns), std::memory_order_relaxed);
  const float ratio = frames ? float(ns / (double(frames) / rate_ * 1e9)) : 0.0f;
  if (ratio > engine_peak_.load(std::memory_order_relaxed)) engine_peak_.store(ratio, std::memory_order_relaxed);
  if (ratio > 1.0f) overruns_.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace dspaes::mixer
