#include "host/au_processor.hpp"

#include <cmath>

#if defined(__APPLE__)

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace dspaes::host {
namespace {

std::string cf_to_string(CFStringRef s) {
  if (!s) return {};
  char buf[512];
  if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) return buf;
  return {};
}

std::string fourcc(OSType v) {
  char c[5] = {char(v >> 24), char(v >> 16), char(v >> 8), char(v), 0};
  return c;
}

std::string component_name(AudioComponent comp) {
  CFStringRef name = nullptr;
  if (AudioComponentCopyName(comp, &name) != noErr || !name) return {};
  std::string s = cf_to_string(name);
  CFRelease(name);
  return s;
}

template <typename F>
void for_each_effect(F&& f) {
  for (OSType type : {OSType(kAudioUnitType_Effect), OSType(kAudioUnitType_MusicEffect)}) {
    AudioComponentDescription d{};
    d.componentType = type;
    AudioComponent comp = nullptr;
    while ((comp = AudioComponentFindNext(comp, &d)) != nullptr) f(comp);
  }
}

}  // namespace

std::vector<AuInfo> list_audio_units() {
  std::vector<AuInfo> out;
  for_each_effect([&](AudioComponent comp) {
    AudioComponentDescription d{};
    AudioComponentGetDescription(comp, &d);
    out.push_back(AuInfo{component_name(comp), fourcc(d.componentType), fourcc(d.componentSubType),
                         fourcc(d.componentManufacturer)});
  });
  std::sort(out.begin(), out.end(), [](const AuInfo& a, const AuInfo& b) { return a.name < b.name; });
  return out;
}

std::unique_ptr<AuProcessor> AuProcessor::create(const std::string& wanted, std::string& error) {
  AudioComponent exact = nullptr, partial = nullptr;
  std::string exact_name, partial_name;
  for_each_effect([&](AudioComponent comp) {
    const std::string n = component_name(comp);
    if (!exact && n == wanted) {
      exact = comp;
      exact_name = n;
    } else if (!partial && n.find(wanted) != std::string::npos) {
      partial = comp;
      partial_name = n;
    }
  });
  AudioComponent comp = exact ? exact : partial;
  if (!comp) {
    error = "no encontré el Audio Unit \"" + wanted + "\" (ver la lista con au-list)";
    return nullptr;
  }
  AudioComponentInstance au = nullptr;
  const OSStatus st = AudioComponentInstanceNew(comp, &au);
  if (st != noErr || !au) {
    error = "no pude abrir \"" + wanted + "\" (error " + std::to_string(st) + ")";
    return nullptr;
  }
  return std::unique_ptr<AuProcessor>(new AuProcessor(au, exact ? exact_name : partial_name));
}

AuProcessor::~AuProcessor() {
  if (au_) {
    if (initialized_) AudioUnitUninitialize(au_);
    AudioComponentInstanceDispose(au_);
  }
}

bool AuProcessor::prepare_io(double sample_rate, uint32_t max_frames, int in_ch, int channels,
                             std::string& error) {
  channels_ = channels;
  in_ch_ = in_ch;
  rate_ = sample_rate;

  AudioStreamBasicDescription f{};
  f.mSampleRate = sample_rate;
  f.mFormatID = kAudioFormatLinearPCM;
  f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
  f.mBytesPerPacket = 4;
  f.mFramesPerPacket = 1;
  f.mBytesPerFrame = 4;
  f.mBitsPerChannel = 32;
  for (AudioUnitScope scope : {kAudioUnitScope_Input, kAudioUnitScope_Output}) {
    f.mChannelsPerFrame = UInt32(scope == kAudioUnitScope_Input ? in_ch : channels);
    const OSStatus st = AudioUnitSetProperty(au_, kAudioUnitProperty_StreamFormat, scope, 0, &f,
                                             sizeof f);
    if (st != noErr) {
      error = "\"" + name_ + "\" no acepta " + std::to_string(in_ch) + " entrada(s) y " + std::to_string(channels) +
              " salida(s) (¿versión Mono/Stereo equivocada?), error " + std::to_string(st);
      return false;
    }
  }
  UInt32 max_slice = std::max<UInt32>(max_frames, 512);
  AudioUnitSetProperty(au_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0,
                       &max_slice, sizeof max_slice);

  AURenderCallbackStruct cb{&AuProcessor::input_callback, this};
  OSStatus st = AudioUnitSetProperty(au_, kAudioUnitProperty_SetRenderCallback,
                                     kAudioUnitScope_Input, 0, &cb, sizeof cb);
  if (st != noErr) {
    error = "\"" + name_ + "\": no pude conectar la entrada, error " + std::to_string(st);
    return false;
  }
  // Tempo para los plugins con modo "Host" o "Sync". Si el plugin no lo usa, no pasa nada.
  HostCallbackInfo host{};
  host.hostUserData = this;
  host.beatAndTempoProc = &AuProcessor::beat_callback;
  host.musicalTimeLocationProc = &AuProcessor::time_callback;
  host.transportStateProc = &AuProcessor::transport_callback;
  AudioUnitSetProperty(au_, kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global, 0, &host, sizeof host);
  st = AudioUnitInitialize(au_);
  if (st != noErr) {
    error = "\"" + name_ + "\": no se pudo inicializar, error " + std::to_string(st) +
            " (¿licencia de Waves activa en Waves Central?)";
    return false;
  }
  initialized_ = true;

  in_.assign(size_t(in_ch), std::vector<float>(max_slice, 0.0f));
  out_.assign(size_t(channels), std::vector<float>(max_slice, 0.0f));
  abl_storage_.assign(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer) * size_t(channels),
                      0);
  return true;
}

OSStatus AuProcessor::input_callback(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                                     UInt32, UInt32 frames, AudioBufferList* io) {
  auto* self = static_cast<AuProcessor*>(ref);
  const UInt32 n = std::min<UInt32>(io->mNumberBuffers, UInt32(self->in_ch_));
  for (UInt32 c = 0; c < n; ++c) {
    float* src = self->in_[c].data();
    if (io->mBuffers[c].mData == nullptr) {
      io->mBuffers[c].mData = src;  // el plugin acepta nuestro buffer directamente
    } else {
      std::memcpy(io->mBuffers[c].mData, src, frames * sizeof(float));
    }
    io->mBuffers[c].mDataByteSize = frames * sizeof(float);
  }
  return noErr;
}

OSStatus AuProcessor::beat_callback(void* ref, Float64* beat, Float64* tempo) {
  const auto* self = static_cast<AuProcessor*>(ref);
  if (beat) *beat = self->beat_.load(std::memory_order_relaxed);
  if (tempo) *tempo = self->tempo_.load(std::memory_order_relaxed);
  return noErr;
}

OSStatus AuProcessor::time_callback(void* ref, UInt32* to_next_beat, Float32* numerator, UInt32* denominator,
                                    Float64* measure_beat) {
  const auto* self = static_cast<AuProcessor*>(ref);
  const double beat = self->beat_.load(std::memory_order_relaxed);
  if (to_next_beat) {
    *to_next_beat = UInt32((std::ceil(beat) - beat) * 60.0 / self->tempo_.load(std::memory_order_relaxed) * self->rate_);
  }
  if (numerator) *numerator = 4;
  if (denominator) *denominator = 4;
  if (measure_beat) *measure_beat = std::floor(beat / 4) * 4;
  return noErr;
}

OSStatus AuProcessor::transport_callback(void* ref, Boolean* playing, Boolean* changed, Float64* sample,
                                         Boolean* cycling, Float64* cycle_start, Float64* cycle_end) {
  const auto* self = static_cast<AuProcessor*>(ref);
  if (playing) *playing = true;
  if (changed) *changed = false;
  if (sample) *sample = self->sample_time_.load(std::memory_order_relaxed);
  if (cycling) *cycling = false;
  if (cycle_start) *cycle_start = 0;
  if (cycle_end) *cycle_end = 0;
  return noErr;
}

void AuProcessor::process(float* const* io, int channels, uint32_t frames) {
  if (!initialized_) return;
  const int n = std::min(channels, channels_);
  const int ni = std::min(channels, in_ch_);
  for (int c = 0; c < ni; ++c) std::memcpy(in_[size_t(c)].data(), io[c], frames * sizeof(float));
  current_frames_ = frames;

  auto* abl = reinterpret_cast<AudioBufferList*>(abl_storage_.data());
  abl->mNumberBuffers = UInt32(channels_);
  for (int c = 0; c < channels_; ++c) {
    abl->mBuffers[c].mNumberChannels = 1;
    abl->mBuffers[c].mDataByteSize = frames * sizeof(float);
    abl->mBuffers[c].mData = out_[size_t(c)].data();
  }
  AudioTimeStamp ts{};
  ts.mSampleTime = sample_time_.load(std::memory_order_relaxed);
  ts.mFlags = kAudioTimeStampSampleTimeValid;
  AudioUnitRenderActionFlags flags = 0;
  const OSStatus st = AudioUnitRender(au_, &flags, &ts, 0, frames, abl);
  // Solo escribe el hilo de audio; los callbacks de arriba pueden venir de otro.
  sample_time_.store(sample_time_.load(std::memory_order_relaxed) + frames, std::memory_order_relaxed);
  beat_.store(beat_.load(std::memory_order_relaxed) + frames * tempo_.load(std::memory_order_relaxed) / (60.0 * rate_),
              std::memory_order_relaxed);
  if (st != noErr) return;  // si falla, el audio pasa sin procesar
  for (int c = 0; c < n; ++c) {
    // El plugin puede devolver sus propios buffers en lugar de los nuestros.
    const float* src = static_cast<const float*>(abl->mBuffers[c].mData);
    if (src) std::memcpy(io[c], src, frames * sizeof(float));
  }
}

uint32_t AuProcessor::latency_samples() const {
  Float64 secs = 0;
  UInt32 size = sizeof secs;
  if (AudioUnitGetProperty(au_, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &secs,
                           &size) != noErr) {
    return 0;
  }
  return uint32_t(secs * rate_ + 0.5);
}

std::vector<ParamInfo> AuProcessor::params() const {
  std::vector<ParamInfo> out;
  UInt32 size = 0;
  if (AudioUnitGetPropertyInfo(au_, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0,
                               &size, nullptr) != noErr ||
      size == 0) {
    return out;
  }
  std::vector<AudioUnitParameterID> ids(size / sizeof(AudioUnitParameterID));
  if (AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0,
                           ids.data(), &size) != noErr) {
    return out;
  }
  for (AudioUnitParameterID id : ids) {
    AudioUnitParameterInfo info{};
    UInt32 isz = sizeof info;
    if (AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, id,
                             &info, &isz) != noErr) {
      continue;
    }
    ParamInfo p;
    p.id = id;
    if ((info.flags & kAudioUnitParameterFlag_HasCFNameString) && info.cfNameString) {
      p.name = cf_to_string(info.cfNameString);
      if (info.flags & kAudioUnitParameterFlag_CFNameRelease) CFRelease(info.cfNameString);
    } else {
      p.name = info.name;
    }
    p.min = info.minValue;
    p.max = info.maxValue;
    p.def = info.defaultValue;
    switch (info.unit) {
      case kAudioUnitParameterUnit_Decibels: p.unit = "dB"; break;
      case kAudioUnitParameterUnit_Hertz: p.unit = "Hz"; break;
      case kAudioUnitParameterUnit_Milliseconds: p.unit = "ms"; break;
      case kAudioUnitParameterUnit_Seconds: p.unit = "s"; break;
      case kAudioUnitParameterUnit_Percent: p.unit = "%"; break;
      case kAudioUnitParameterUnit_Cents: p.unit = "cents"; break;
      case kAudioUnitParameterUnit_Ratio: p.unit = ":1"; break;
      default: break;
    }
    // Discreto: índices (selectores), on/off, o un parámetro con lista de nombres de valores.
    if (info.unit == kAudioUnitParameterUnit_Indexed || info.unit == kAudioUnitParameterUnit_Boolean) {
      p.steps = std::max(1, int(std::lround(info.maxValue - info.minValue)));
    } else {
      CFArrayRef names = nullptr;
      UInt32 nsz = sizeof names;
      if (AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterValueStrings, kAudioUnitScope_Global, id, &names,
                               &nsz) == noErr &&
          names) {
        const CFIndex n = CFArrayGetCount(names);
        if (n >= 2) p.steps = int(n - 1);
        CFRelease(names);
      }
    }
    if (info.flags & kAudioUnitParameterFlag_IsReadable) out.push_back(p);
  }
  return out;
}

bool AuProcessor::set_param(uint32_t id, float value) {
  return AudioUnitSetParameter(au_, id, kAudioUnitScope_Global, 0, value, 0) == noErr;
}

// Estado: el ClassInfo del AU (lo mismo que guarda Logic), como plist binario.
bool AuProcessor::get_state(std::string& blob) const {
  CFPropertyListRef plist = nullptr;
  UInt32 sz = sizeof plist;
  if (AudioUnitGetProperty(au_, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &plist, &sz) != noErr ||
      !plist) {
    return false;
  }
  CFDataRef data = CFPropertyListCreateData(kCFAllocatorDefault, plist, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
  CFRelease(plist);
  if (!data) return false;
  blob.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(data)), size_t(CFDataGetLength(data)));
  CFRelease(data);
  return true;
}

bool AuProcessor::set_state(const std::string& blob) {
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(blob.data()), CFIndex(blob.size()));
  if (!data) return false;
  CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
  CFRelease(data);
  if (!plist) return false;
  const OSStatus st =
      AudioUnitSetProperty(au_, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &plist, sizeof plist);
  CFRelease(plist);
  if (st != noErr) return false;
  // Avisa a la ventana del plugin (si está abierta) que cambiaron todos los parámetros.
  AudioUnitParameter any{au_, kAUParameterListener_AnyParameter, kAudioUnitScope_Global, 0};
  AUParameterListenerNotify(nullptr, nullptr, &any);
  return true;
}

// Texto del valor ("C#", "Minor", "-6.0 dB"): primero la lista de nombres de los parámetros
// con valores fijos, después lo que el plugin devuelva para ese valor.
std::string AuProcessor::param_text(uint32_t id, float value) const {
  AudioUnitParameterInfo info{};
  UInt32 isz = sizeof info;
  const bool have_info = AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, id,
                                              &info, &isz) == noErr;
  if (have_info && (info.flags & kAudioUnitParameterFlag_HasCFNameString) &&
      (info.flags & kAudioUnitParameterFlag_CFNameRelease) && info.cfNameString) {
    CFRelease(info.cfNameString);
  }
  CFArrayRef names = nullptr;
  UInt32 size = sizeof names;
  if (AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterValueStrings, kAudioUnitScope_Global, id, &names,
                           &size) == noErr && names) {
    const long idx = std::lround(value - (have_info ? info.minValue : 0.0f));
    std::string r;
    if (idx >= 0 && idx < CFArrayGetCount(names)) {
      r = cf_to_string(static_cast<CFStringRef>(CFArrayGetValueAtIndex(names, idx)));
    }
    CFRelease(names);
    if (!r.empty()) return r;
  }
  AudioUnitParameterStringFromValue sv{};
  AudioUnitParameterValue v = value;
  sv.inParamID = id;
  sv.inValue = &v;
  sv.outString = nullptr;
  size = sizeof sv;
  if (AudioUnitGetProperty(au_, kAudioUnitProperty_ParameterStringFromValue, kAudioUnitScope_Global, id, &sv,
                           &size) == noErr && sv.outString) {
    std::string r = cf_to_string(sv.outString);
    CFRelease(sv.outString);
    return r;
  }
  return "";
}

float AuProcessor::get_param(uint32_t id) const {
  AudioUnitParameterValue v = 0;
  AudioUnitGetParameter(au_, id, kAudioUnitScope_Global, 0, &v);
  return v;
}

}  // namespace dspaes::host

#endif
