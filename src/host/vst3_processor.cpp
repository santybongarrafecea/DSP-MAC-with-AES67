#if defined(DSP_WITH_VST3)

#include "host/vst3_processor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vsttypes.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/connectionproxy.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

namespace dspaes::host {

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

HostApplication& host_app() {
  static HostApplication* app = new HostApplication();  // vive todo el programa
  return *app;
}

// Los módulos (bibliotecas .vst3) se cargan una sola vez y se comparten entre instancias.
std::mutex g_modules_mutex;
std::map<std::string, VST3::Hosting::Module::Ptr> g_modules;

VST3::Hosting::Module::Ptr load_module(const std::string& path, std::string& error) {
  std::lock_guard<std::mutex> lk(g_modules_mutex);
  auto it = g_modules.find(path);
  if (it != g_modules.end()) return it->second;
  auto m = VST3::Hosting::Module::create(path, error);
  if (m) g_modules[path] = m;
  return m;
}

void find_bundles(const std::filesystem::path& dir, std::vector<std::string>& out, int depth = 0) {
  std::error_code ec;
  if (depth > 3 || !std::filesystem::is_directory(dir, ec)) return;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    const auto& p = e.path();
    if (p.extension() == ".vst3") {
      out.push_back(p.string());
    } else if (e.is_directory(ec)) {
      find_bundles(p, out, depth + 1);
    }
  }
}

// Cola sin bloqueo (un productor: control; un consumidor: audio) de cambios de parámetros.
struct ParamQueue {
  static constexpr size_t N = 512;
  std::array<std::pair<ParamID, ParamValue>, N> items;
  std::atomic<size_t> head{0}, tail{0};
  bool push(ParamID id, ParamValue v) {
    const size_t h = head.load(std::memory_order_relaxed);
    const size_t next = (h + 1) % N;
    if (next == tail.load(std::memory_order_acquire)) return false;
    items[h] = {id, v};
    head.store(next, std::memory_order_release);
    return true;
  }
  bool pop(ParamID& id, ParamValue& v) {
    const size_t t = tail.load(std::memory_order_relaxed);
    if (t == head.load(std::memory_order_acquire)) return false;
    id = items[t].first;
    v = items[t].second;
    tail.store((t + 1) % N, std::memory_order_release);
    return true;
  }
};

// Recibe los cambios que hace el usuario en la ventana del plugin y los pasa al audio.
class ComponentHandler : public IComponentHandler {
 public:
  explicit ComponentHandler(ParamQueue& q) : q_(q) {}
  tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API performEdit(ParamID id, ParamValue v) override {
    q_.push(id, v);
    return kResultOk;
  }
  tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
  tresult PLUGIN_API restartComponent(int32) override { return kResultOk; }
  tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
    if (FUnknownPrivate::iidEqual(iid, IComponentHandler::iid) ||
        FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
      *obj = static_cast<IComponentHandler*>(this);
      return kResultOk;
    }
    *obj = nullptr;
    return kNoInterface;
  }
  uint32 PLUGIN_API addRef() override { return 1; }  // vive lo mismo que el procesador
  uint32 PLUGIN_API release() override { return 1; }

 private:
  ParamQueue& q_;
};

class Vst3Impl : public Processor {
 public:
  ~Vst3Impl() override {
    if (ctrl_) ctrl_->setComponentHandler(nullptr);
    if (proc_ && processing_) proc_->setProcessing(false);
    if (comp_ && active_) comp_->setActive(false);
    if (conn_comp_ && conn_ctrl_) {
      conn_comp_->disconnect(conn_ctrl_);
      conn_ctrl_->disconnect(conn_comp_);
    }
    if (ctrl_ && separate_ctrl_) ctrl_->terminate();
    if (comp_) comp_->terminate();
  }

  bool open(const std::string& path, const std::string& cid, std::string& error) {
    module_ = load_module(path, error);
    if (!module_) return false;
    const auto uid = VST3::UID::fromString(cid);
    if (!uid) {
      error = "id de clase inválido: " + cid;
      return false;
    }
    const auto& factory = module_->getFactory();
    for (const auto& ci : factory.classInfos()) {
      if (ci.ID() == *uid) name_ = ci.name();
    }
    comp_ = factory.createInstance<IComponent>(*uid);
    if (!comp_) {
      error = "no pude crear el plugin " + name_;
      return false;
    }
    if (comp_->initialize(&host_app()) != kResultOk) {
      error = name_ + ": falló initialize";
      comp_ = nullptr;
      return false;
    }
    proc_ = FUnknownPtr<IAudioProcessor>(comp_);
    if (!proc_) {
      error = name_ + " no procesa audio";
      return false;
    }
    // El controlador (parámetros) puede ser el mismo objeto o uno aparte.
    ctrl_ = FUnknownPtr<IEditController>(comp_);
    if (!ctrl_) {
      TUID ctrl_cid;
      if (comp_->getControllerClassId(ctrl_cid) == kResultOk) {
        ctrl_ = factory.createInstance<IEditController>(VST3::UID(ctrl_cid));
        if (ctrl_ && ctrl_->initialize(&host_app()) == kResultOk) {
          separate_ctrl_ = true;
          FUnknownPtr<IConnectionPoint> a(comp_), b(ctrl_);
          if (a && b) {
            conn_comp_ = owned(new ConnectionProxy(a));
            conn_ctrl_ = owned(new ConnectionProxy(b));
            conn_comp_->connect(b);
            conn_ctrl_->connect(a);
          }
          MemoryStream state;
          if (comp_->getState(&state) == kResultOk) {
            state.seek(0, IBStream::kIBSeekSet, nullptr);
            ctrl_->setComponentState(&state);
          }
        } else {
          ctrl_ = nullptr;
        }
      }
    }
    if (ctrl_) ctrl_->setComponentHandler(&handler_);
    return true;
  }

  std::string name() const override { return name_; }
  NativeKind native_kind() const override { return NativeKind::Vst3Controller; }

  // Estado: [largo u32][estado del componente][estado del controlador], como hace un DAW.
  bool get_state(std::string& blob) const override {
    MemoryStream cs, ks;
    if (comp_->getState(&cs) != kResultOk) return false;
    if (ctrl_) ctrl_->getState(&ks);
    const uint32_t n = uint32_t(cs.getSize());
    blob.clear();
    for (int i = 0; i < 4; ++i) blob.push_back(char((n >> (8 * i)) & 0xff));
    blob.append(cs.getData(), size_t(cs.getSize()));
    blob.append(ks.getData() ? ks.getData() : "", ks.getData() ? size_t(ks.getSize()) : 0);
    return true;
  }

  bool set_state(const std::string& blob) override {
    if (blob.size() < 4) return false;
    uint32_t n = 0;
    for (int i = 0; i < 4; ++i) n |= uint32_t(uint8_t(blob[size_t(i)])) << (8 * i);
    if (blob.size() < 4 + size_t(n)) return false;
    std::string comp_part = blob.substr(4, n), ctrl_part = blob.substr(4 + n);
    MemoryStream cs(comp_part.data(), TSize(comp_part.size()));
    if (comp_->setState(&cs) != kResultOk) return false;
    if (ctrl_) {
      MemoryStream cs2(comp_part.data(), TSize(comp_part.size()));
      ctrl_->setComponentState(&cs2);
      if (!ctrl_part.empty()) {
        MemoryStream ks(ctrl_part.data(), TSize(ctrl_part.size()));
        ctrl_->setState(&ks);
      }
    }
    return true;
  }
  void* native_handle() const override { return ctrl_.get(); }

  bool prepare(double sample_rate, uint32_t max_frames, int channels, std::string& error) override {
    if (proc_->canProcessSampleSize(kSample32) != kResultTrue) {
      error = name_ + " no acepta audio en 32 bits float";
      return false;
    }
    // Solo el bus principal de audio activo; sidechains y MIDI apagados.
    const int32 nin = comp_->getBusCount(kAudio, kInput);
    const int32 nout = comp_->getBusCount(kAudio, kOutput);
    if (nout < 1) {
      error = name_ + " no tiene salida de audio";
      return false;
    }
    std::vector<SpeakerArrangement> in_arr(static_cast<size_t>(nin)), out_arr(static_cast<size_t>(nout));
    const SpeakerArrangement want = channels == 1 ? SpeakerArr::kMono : SpeakerArr::kStereo;
    for (int32 i = 0; i < nin; ++i) proc_->getBusArrangement(kInput, i, in_arr[size_t(i)]);
    for (int32 i = 0; i < nout; ++i) proc_->getBusArrangement(kOutput, i, out_arr[size_t(i)]);
    if (nin > 0) in_arr[0] = want;
    out_arr[0] = want;
    proc_->setBusArrangements(in_arr.data(), nin, out_arr.data(), nout);  // si no acepta, se adapta abajo
    for (int32 i = 0; i < nin; ++i) comp_->activateBus(kAudio, kInput, i, i == 0);
    for (int32 i = 0; i < nout; ++i) comp_->activateBus(kAudio, kOutput, i, i == 0);
    for (int32 d : {int32(kInput), int32(kOutput)}) {
      for (int32 i = 0; i < comp_->getBusCount(kEvent, BusDirection(d)); ++i) {
        comp_->activateBus(kEvent, BusDirection(d), i, false);
      }
    }

    ProcessSetup setup{kRealtime, kSample32, int32(max_frames), sample_rate};
    if (proc_->setupProcessing(setup) != kResultOk) {
      error = name_ + ": no acepta " + std::to_string(int(sample_rate)) + " Hz";
      return false;
    }
    // Buffers para todos los buses (los inactivos reciben silencio).
    auto make_buses = [&](BusDirection dir, int32 n, std::vector<AudioBusBuffers>& buses,
                          std::vector<std::vector<float*>>& ptrs) {
      buses.assign(size_t(n), AudioBusBuffers{});
      ptrs.assign(size_t(n), {});
      for (int32 i = 0; i < n; ++i) {
        SpeakerArrangement arr = 0;
        proc_->getBusArrangement(dir, i, arr);
        const int32 ch = SpeakerArr::getChannelCount(arr);
        for (int32 c = 0; c < ch; ++c) {
          storage_.emplace_back(max_frames, 0.0f);
          ptrs[size_t(i)].push_back(storage_.back().data());
        }
        buses[size_t(i)].numChannels = ch;
        buses[size_t(i)].channelBuffers32 = ptrs[size_t(i)].empty() ? nullptr : ptrs[size_t(i)].data();
      }
    };
    storage_.clear();
    storage_.reserve(64);
    make_buses(kInput, nin, in_buses_, in_ptrs_);
    make_buses(kOutput, nout, out_buses_, out_ptrs_);
    channels_ = channels;

    const int32 nparams = ctrl_ ? ctrl_->getParameterCount() : 0;
    changes_.setMaxParameters(nparams > 0 ? nparams : 1);

    context_.state = ProcessContext::kPlaying;
    context_.sampleRate = sample_rate;
    context_.tempo = tempo_.load();
    context_.timeSigNumerator = 4;
    context_.timeSigDenominator = 4;
    context_.state |= ProcessContext::kTempoValid | ProcessContext::kTimeSigValid |
                      ProcessContext::kProjectTimeMusicValid;

    data_.processMode = kRealtime;
    data_.symbolicSampleSize = kSample32;
    data_.numInputs = nin;
    data_.inputs = in_buses_.empty() ? nullptr : in_buses_.data();
    data_.numOutputs = nout;
    data_.outputs = out_buses_.data();
    data_.inputParameterChanges = &changes_;
    data_.outputParameterChanges = nullptr;
    data_.inputEvents = nullptr;
    data_.outputEvents = nullptr;
    data_.processContext = &context_;

    if (comp_->setActive(true) != kResultOk) {
      error = name_ + ": no se pudo activar";
      return false;
    }
    active_ = true;
    proc_->setProcessing(true);  // algunos plugins devuelven kNotImplemented: está bien
    processing_ = true;
    return true;
  }

  void process(float* const* io, int channels, uint32_t frames) override {
    // Cambios de parámetros pendientes, al principio del bloque.
    changes_.clearQueue();
    ParamID id;
    ParamValue v;
    while (pq_.pop(id, v)) {
      int32 idx = 0;
      if (auto* q = changes_.addParameterData(id, idx)) {
        int32 pidx = 0;
        q->addPoint(0, v, pidx);
      }
    }
    // Entrada: canal del mixer al bus principal (mono a todos sus canales si hace falta).
    if (!in_buses_.empty()) {
      auto& b = in_buses_[0];
      for (int32 c = 0; c < b.numChannels; ++c) {
        const float* src = io[std::min(c, int32(channels) - 1)];
        std::copy(src, src + frames, b.channelBuffers32[c]);
      }
    }
    context_.tempo = tempo_.load(std::memory_order_relaxed);
    data_.numSamples = int32(frames);
    proc_->process(data_);
    context_.projectTimeSamples += frames;
    context_.projectTimeMusic += frames * context_.tempo / (60.0 * context_.sampleRate);

    auto& ob = out_buses_[0];
    for (int c = 0; c < channels; ++c) {
      if (ob.numChannels == 0) break;
      if (c < ob.numChannels) {
        std::copy(ob.channelBuffers32[c], ob.channelBuffers32[c] + frames, io[c]);
      } else {
        std::copy(ob.channelBuffers32[0], ob.channelBuffers32[0] + frames, io[c]);
      }
    }
    // Plugin estéreo en un canal mono: se toma el promedio de L y R.
    if (channels == 1 && ob.numChannels == 2) {
      for (uint32_t i = 0; i < frames; ++i) {
        io[0][i] = 0.5f * (ob.channelBuffers32[0][i] + ob.channelBuffers32[1][i]);
      }
    }
  }

  void set_tempo(double bpm) override { tempo_ = bpm; }

  uint32_t latency_samples() const override { return proc_ ? proc_->getLatencySamples() : 0; }

  std::vector<ParamInfo> params() const override {
    std::vector<ParamInfo> out;
    if (!ctrl_) return out;
    const int32 n = ctrl_->getParameterCount();
    for (int32 i = 0; i < n; ++i) {
      ParameterInfo pi{};
      if (ctrl_->getParameterInfo(i, pi) != kResultOk) continue;
      if (pi.flags & (ParameterInfo::kIsReadOnly | ParameterInfo::kIsHidden)) continue;
      ParamInfo p;
      p.id = pi.id;
      p.name = Steinberg::Vst::StringConvert::convert(pi.title);
      p.unit = Steinberg::Vst::StringConvert::convert(pi.units);
      p.min = 0;
      p.max = 1;
      p.def = float(pi.defaultNormalizedValue);
      p.steps = int(pi.stepCount);  // VST3: 0 continuo, 1 on/off, N = N+1 posiciones
      out.push_back(std::move(p));
    }
    return out;
  }

  bool set_param(uint32_t id, float value) override {
    if (!ctrl_) return false;
    ctrl_->setParamNormalized(id, value);
    return pq_.push(id, value);
  }

  float get_param(uint32_t id) const override {
    return ctrl_ ? float(ctrl_->getParamNormalized(id)) : 0.0f;
  }

  std::string param_text(uint32_t id, float value) const override {
    if (!ctrl_) return "";
    String128 s{};
    if (ctrl_->getParamStringByValue(id, value, s) != kResultOk) return "";
    std::string t = Steinberg::Vst::StringConvert::convert(s);
    // La unidad va aparte en ParameterInfo; se agrega si el plugin no la incluyó.
    ParameterInfo pi{};
    for (int32 i = 0; i < ctrl_->getParameterCount(); ++i) {
      if (ctrl_->getParameterInfo(i, pi) == kResultOk && pi.id == id) {
        const std::string u = Steinberg::Vst::StringConvert::convert(pi.units);
        if (!u.empty() && t.find(u) == std::string::npos) t += " " + u;
        break;
      }
    }
    return t;
  }

 private:
  VST3::Hosting::Module::Ptr module_;
  std::string name_;
  IPtr<IComponent> comp_;
  IPtr<IAudioProcessor> proc_;
  IPtr<IEditController> ctrl_;
  bool separate_ctrl_ = false;
  IPtr<ConnectionProxy> conn_comp_, conn_ctrl_;
  bool active_ = false, processing_ = false;
  int channels_ = 1;
  std::vector<std::vector<float>> storage_;
  std::vector<AudioBusBuffers> in_buses_, out_buses_;
  std::vector<std::vector<float*>> in_ptrs_, out_ptrs_;
  ParameterChanges changes_;
  ProcessContext context_{};
  std::atomic<double> tempo_{120};
  ProcessData data_{};
  ParamQueue pq_;
  ComponentHandler handler_{pq_};
};

}  // namespace

std::vector<std::string> list_vst3_bundles(const std::vector<std::string>& extra_dirs) {
  std::vector<std::string> paths = VST3::Hosting::Module::getModulePaths();
  for (const auto& d : extra_dirs) find_bundles(d, paths);
  std::sort(paths.begin(), paths.end());
  paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  return paths;
}

bool scan_vst3_bundle(const std::string& path, std::vector<Vst3Info>& out, std::string& error) {
  auto m = load_module(path, error);
  if (!m) return false;
  for (const auto& ci : m->getFactory().classInfos()) {
    if (ci.category() != kVstAudioEffectClass) continue;
    bool instrument = false;
    for (const auto& s : ci.subCategories()) instrument |= s == "Instrument";
    if (instrument) continue;
    out.push_back({path, ci.ID().toString(), ci.name(), ci.vendor()});
  }
  return true;
}

std::vector<Vst3Info> scan_vst3(const std::vector<std::string>& extra_dirs,
                                std::vector<std::string>* errors) {
  std::vector<Vst3Info> out;
  for (const auto& path : list_vst3_bundles(extra_dirs)) {
    std::string err;
    if (!scan_vst3_bundle(path, out, err) && errors) errors->push_back(path + ": " + err);
  }
  return out;
}

std::unique_ptr<Processor> Vst3Processor::create(const std::string& path, const std::string& cid,
                                                 std::string& error) {
  auto p = std::make_unique<Vst3Impl>();
  if (!p->open(path, cid, error)) return nullptr;
  return p;
}

}  // namespace dspaes::host

#endif
