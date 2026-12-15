#include "engine/coreaudio_engine.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>
#include <cstddef>
#endif

namespace dspaes::engine {

#ifndef __APPLE__

bool coreaudio_supported() { return false; }
std::vector<AudioDeviceInfo> list_audio_devices() { return {}; }
struct CoreAudioEngine::Impl {};
CoreAudioEngine::CoreAudioEngine() = default;
CoreAudioEngine::~CoreAudioEngine() = default;
bool CoreAudioEngine::start(const CoreAudioConfig&, ProcessFn, std::string& error) {
  error = "las placas por Core Audio solo funcionan en macOS";
  return false;
}
void CoreAudioEngine::stop() {}
CoreAudioStats CoreAudioEngine::stats() const { return {}; }
int CoreAudioEngine::input_channels() const { return 0; }
int CoreAudioEngine::output_channels() const { return 0; }
std::string CoreAudioEngine::device_name() const { return {}; }

#else

namespace {

std::string cf_string(CFStringRef s) {
  if (!s) return {};
  char buf[512];
  if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) return buf;
  return {};
}

AudioObjectPropertyAddress addr(AudioObjectPropertySelector sel,
                                AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return AudioObjectPropertyAddress{sel, scope, kAudioObjectPropertyElementMain};
}

std::string device_string(AudioObjectID dev, AudioObjectPropertySelector sel) {
  auto a = addr(sel);
  CFStringRef s = nullptr;
  UInt32 size = sizeof s;
  if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &s) != noErr || !s) return {};
  std::string r = cf_string(s);
  CFRelease(s);
  return r;
}

int channel_count(AudioObjectID dev, AudioObjectPropertyScope scope) {
  auto a = addr(kAudioDevicePropertyStreamConfiguration, scope);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) != noErr || size == 0) return 0;
  std::vector<uint8_t> mem(size);
  auto* abl = reinterpret_cast<AudioBufferList*>(mem.data());
  if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, abl) != noErr) return 0;
  int n = 0;
  for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) n += int(abl->mBuffers[i].mNumberChannels);
  return n;
}

UInt32 get_u32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
  auto a = addr(sel, scope);
  UInt32 v = 0, size = sizeof v;
  if (AudioObjectGetPropertyData(obj, &a, 0, nullptr, &size, &v) != noErr) return 0;
  return v;
}

AudioObjectID default_output() {
  auto a = addr(kAudioHardwarePropertyDefaultOutputDevice);
  AudioObjectID id = kAudioObjectUnknown;
  UInt32 size = sizeof id;
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, &id);
  return id;
}

std::vector<AudioObjectID> all_devices() {
  auto a = addr(kAudioHardwarePropertyDevices);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr) return {};
  std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, ids.data()) != noErr) return {};
  return ids;
}

AudioDeviceInfo describe(AudioObjectID dev, AudioObjectID def) {
  AudioDeviceInfo d;
  d.uid = device_string(dev, kAudioDevicePropertyDeviceUID);
  d.name = device_string(dev, kAudioObjectPropertyName);
  d.inputs = channel_count(dev, kAudioObjectPropertyScopeInput);
  d.outputs = channel_count(dev, kAudioObjectPropertyScopeOutput);
  d.is_default = dev == def;
  {
    auto a = addr(kAudioDevicePropertyNominalSampleRate);
    Float64 r = 0;
    UInt32 size = sizeof r;
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &r) == noErr) d.rate = r;
  }
  {
    auto a = addr(kAudioDevicePropertyAvailableNominalSampleRates);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) == noErr && size > 0) {
      std::vector<AudioValueRange> ranges(size / sizeof(AudioValueRange));
      if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, ranges.data()) == noErr) {
        for (double r : {44100.0, 48000.0, 88200.0, 96000.0}) {
          for (const auto& rg : ranges) {
            if (r >= rg.mMinimum - 0.5 && r <= rg.mMaximum + 0.5) {
              d.rates.push_back(r);
              break;
            }
          }
        }
      }
    }
  }
  {
    auto a = addr(kAudioDevicePropertyBufferFrameSizeRange);
    AudioValueRange rg{0, 0};
    UInt32 size = sizeof rg;
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &rg) == noErr) {
      d.min_buffer = UInt32(rg.mMinimum);
      d.max_buffer = UInt32(rg.mMaximum);
    }
  }
  return d;
}

// Latencia de un lado de la placa, en muestras: dispositivo + margen de seguridad + stream.
UInt32 side_latency(AudioObjectID dev, AudioObjectPropertyScope scope) {
  UInt32 frames = get_u32(dev, kAudioDevicePropertyLatency, scope) +
                  get_u32(dev, kAudioDevicePropertySafetyOffset, scope);
  auto a = addr(kAudioDevicePropertyStreams, scope);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) == noErr && size >= sizeof(AudioStreamID)) {
    std::vector<AudioStreamID> streams(size / sizeof(AudioStreamID));
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, streams.data()) == noErr) {
      frames += get_u32(streams[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal);
    }
  }
  return frames;
}

}  // namespace

bool coreaudio_supported() { return true; }

std::vector<AudioDeviceInfo> list_audio_devices() {
  std::vector<AudioDeviceInfo> out;
  const auto def = default_output();
  for (auto id : all_devices()) {
    auto d = describe(id, def);
    if (d.inputs == 0 && d.outputs == 0) continue;
    out.push_back(std::move(d));
  }
  return out;
}

struct CoreAudioEngine::Impl {
  AudioObjectID dev = kAudioObjectUnknown;
  AudioUnit au = nullptr;
  ProcessFn process;
  std::string name;
  double rate = 48000;
  uint32_t buffer = 64;
  int inputs = 0, outputs = 0;
  // Buffers de entrada (uno por canal) y punteros para el mixer.
  std::vector<uint8_t> in_abl_mem;
  AudioBufferList* in_abl = nullptr;
  std::vector<std::vector<float>> in_buf;
  std::vector<const float*> in_ptr;
  std::vector<std::vector<float>> out_scratch;  // solo si la placa no tiene salidas
  std::vector<float*> out_ptr;
  std::atomic<uint64_t> callbacks{0}, overloads{0};
  UInt32 in_lat = 0, out_lat = 0;
  bool running = false;
  bool listening = false;

  OSStatus render(AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts, UInt32 frames,
                  AudioBufferList* io) {
    const UInt32 cap = in_buf.empty() ? frames : UInt32(in_buf[0].size());
    if (frames > cap) frames = cap;
    if (inputs > 0) {
      for (int c = 0; c < inputs; ++c) {
        in_abl->mBuffers[c].mNumberChannels = 1;
        in_abl->mBuffers[c].mDataByteSize = frames * sizeof(float);
        in_abl->mBuffers[c].mData = in_buf[size_t(c)].data();
      }
      if (AudioUnitRender(au, flags, ts, 1, frames, in_abl) != noErr) {
        for (auto& b : in_buf) std::fill(b.begin(), b.begin() + frames, 0.0f);
      }
    }
    if (io) {
      for (int c = 0; c < outputs && c < int(io->mNumberBuffers); ++c) {
        out_ptr[size_t(c)] = static_cast<float*>(io->mBuffers[c].mData);
      }
    }
    process(in_ptr.data(), inputs, out_ptr.data(), int(out_ptr.size()), frames,
            uint64_t(ts->mSampleTime));
    callbacks.fetch_add(1, std::memory_order_relaxed);
    return noErr;
  }

  static OSStatus output_cb(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts,
                            UInt32, UInt32 frames, AudioBufferList* io) {
    return static_cast<Impl*>(ref)->render(flags, ts, frames, io);
  }
  static OSStatus input_only_cb(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts,
                                UInt32, UInt32 frames, AudioBufferList*) {
    return static_cast<Impl*>(ref)->render(flags, ts, frames, nullptr);
  }
  static OSStatus overload_cb(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* ref) {
    static_cast<Impl*>(ref)->overloads.fetch_add(1, std::memory_order_relaxed);
    return noErr;
  }
};

CoreAudioEngine::CoreAudioEngine() : impl_(new Impl) {}
CoreAudioEngine::~CoreAudioEngine() {
  stop();
  delete impl_;
}

bool CoreAudioEngine::start(const CoreAudioConfig& cfg, ProcessFn process, std::string& error) {
  stop();
  Impl& m = *impl_;
  m.process = std::move(process);

  // ---- Elegir la placa ----
  const auto def = default_output();
  AudioObjectID dev = kAudioObjectUnknown;
  if (cfg.device.empty()) {
    dev = def;
  } else {
    for (auto id : all_devices()) {
      if (device_string(id, kAudioDevicePropertyDeviceUID) == cfg.device) dev = id;
    }
    if (dev == kAudioObjectUnknown) {
      for (auto id : all_devices()) {
        if (device_string(id, kAudioObjectPropertyName).find(cfg.device) != std::string::npos) {
          dev = id;
          break;
        }
      }
    }
  }
  if (dev == kAudioObjectUnknown) {
    error = cfg.device.empty() ? "no hay una salida de audio por defecto"
                               : "no encuentro la placa \"" + cfg.device + "\" (¿está conectada?)";
    return false;
  }
  m.dev = dev;
  m.name = device_string(dev, kAudioObjectPropertyName);
  m.inputs = channel_count(dev, kAudioObjectPropertyScopeInput);
  m.outputs = channel_count(dev, kAudioObjectPropertyScopeOutput);
  if (m.inputs == 0 && m.outputs == 0) {
    error = "\"" + m.name + "\" no tiene entradas ni salidas";
    return false;
  }

  // ---- Frecuencia y buffer de la placa ----
  {
    auto a = addr(kAudioDevicePropertyNominalSampleRate);
    Float64 r = cfg.sample_rate;
    if (AudioObjectSetPropertyData(dev, &a, 0, nullptr, sizeof r, &r) != noErr) {
      error = "\"" + m.name + "\" no acepta " + std::to_string(int(cfg.sample_rate)) + " Hz";
      return false;
    }
    // El cambio de frecuencia es asíncrono: esperar a que se aplique (hasta 2 s).
    for (int i = 0; i < 40; ++i) {
      Float64 now = 0;
      UInt32 size = sizeof now;
      AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &now);
      if (std::fabs(now - cfg.sample_rate) < 1) break;
      usleep(50000);
    }
    m.rate = cfg.sample_rate;
  }
  {
    auto a = addr(kAudioDevicePropertyBufferFrameSize);
    UInt32 b = cfg.buffer;
    AudioObjectSetPropertyData(dev, &a, 0, nullptr, sizeof b, &b);
    m.buffer = get_u32(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
    if (m.buffer == 0) m.buffer = cfg.buffer;
  }

  // ---- AUHAL ----
  AudioComponentDescription desc{kAudioUnitType_Output, kAudioUnitSubType_HALOutput,
                                 kAudioUnitManufacturer_Apple, 0, 0};
  AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
  if (!comp || AudioComponentInstanceNew(comp, &m.au) != noErr) {
    error = "no pude crear la unidad de audio de Core Audio";
    return false;
  }
  auto fail = [&](const std::string& what, OSStatus st) {
    error = what + " (error " + std::to_string(int(st)) + ")";
    AudioComponentInstanceDispose(m.au);
    m.au = nullptr;
    return false;
  };
  UInt32 one = 1, zero = 0;
  OSStatus st = AudioUnitSetProperty(m.au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1,
                                     m.inputs > 0 ? &one : &zero, sizeof one);
  if (st != noErr) return fail("no pude activar las entradas", st);
  st = AudioUnitSetProperty(m.au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0,
                            m.outputs > 0 ? &one : &zero, sizeof one);
  if (st != noErr) return fail("no pude activar las salidas", st);
  st = AudioUnitSetProperty(m.au, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev,
                            sizeof dev);
  if (st != noErr) return fail("no pude elegir la placa", st);

  const UInt32 max_frames = std::max<UInt32>(m.buffer, 4096);
  AudioUnitSetProperty(m.au, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &max_frames,
                       sizeof max_frames);

  auto fmt = [&](int ch) {
    AudioStreamBasicDescription f{};
    f.mSampleRate = m.rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved |
                     kAudioFormatFlagsNativeEndian;
    f.mBytesPerPacket = sizeof(float);
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = sizeof(float);
    f.mChannelsPerFrame = UInt32(ch);
    f.mBitsPerChannel = 32;
    return f;
  };
  if (m.inputs > 0) {
    auto f = fmt(m.inputs);
    st = AudioUnitSetProperty(m.au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &f, sizeof f);
    if (st != noErr) return fail("formato de entrada no aceptado", st);
  }
  if (m.outputs > 0) {
    auto f = fmt(m.outputs);
    st = AudioUnitSetProperty(m.au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    if (st != noErr) return fail("formato de salida no aceptado", st);
  }

  // Buffers reservados antes de arrancar: el hilo de audio no reserva memoria.
  m.in_buf.assign(size_t(m.inputs), std::vector<float>(max_frames, 0.0f));
  m.in_ptr.clear();
  for (auto& b : m.in_buf) m.in_ptr.push_back(b.data());
  if (m.inputs > 0) {
    m.in_abl_mem.assign(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer) * size_t(m.inputs), 0);
    m.in_abl = reinterpret_cast<AudioBufferList*>(m.in_abl_mem.data());
    m.in_abl->mNumberBuffers = UInt32(m.inputs);
  }
  m.out_ptr.assign(size_t(m.outputs), nullptr);

  AURenderCallbackStruct cb{};
  cb.inputProcRefCon = &m;
  if (m.outputs > 0) {
    cb.inputProc = &Impl::output_cb;
    st = AudioUnitSetProperty(m.au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb,
                              sizeof cb);
  } else {
    cb.inputProc = &Impl::input_only_cb;
    st = AudioUnitSetProperty(m.au, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cb,
                              sizeof cb);
  }
  if (st != noErr) return fail("no pude instalar el callback de audio", st);

  st = AudioUnitInitialize(m.au);
  if (st != noErr) return fail("no pude inicializar la placa", st);
  st = AudioOutputUnitStart(m.au);
  if (st != noErr) {
    AudioUnitUninitialize(m.au);
    return fail("no pude arrancar el audio (¿permiso de micrófono?)", st);
  }

  auto ov = addr(kAudioDeviceProcessorOverload);
  m.listening = AudioObjectAddPropertyListener(dev, &ov, &Impl::overload_cb, &m) == noErr;
  m.in_lat = m.inputs > 0 ? side_latency(dev, kAudioObjectPropertyScopeInput) + m.buffer : 0;
  m.out_lat = m.outputs > 0 ? side_latency(dev, kAudioObjectPropertyScopeOutput) + m.buffer : 0;
  m.callbacks = 0;
  m.overloads = 0;
  m.running = true;
  return true;
}

void CoreAudioEngine::stop() {
  Impl& m = *impl_;
  if (!m.au) return;
  if (m.listening) {
    auto ov = addr(kAudioDeviceProcessorOverload);
    AudioObjectRemovePropertyListener(m.dev, &ov, &Impl::overload_cb, &m);
    m.listening = false;
  }
  AudioOutputUnitStop(m.au);
  AudioUnitUninitialize(m.au);
  AudioComponentInstanceDispose(m.au);
  m.au = nullptr;
  m.running = false;
}

CoreAudioStats CoreAudioEngine::stats() const {
  const Impl& m = *impl_;
  CoreAudioStats s;
  s.running = m.running;
  s.device = m.name;
  s.rate = m.rate;
  s.buffer = m.buffer;
  s.inputs = m.inputs;
  s.outputs = m.outputs;
  s.callbacks = m.callbacks.load();
  s.overloads = m.overloads.load();
  s.input_latency_ms = m.rate > 0 ? 1000.0 * m.in_lat / m.rate : 0;
  s.output_latency_ms = m.rate > 0 ? 1000.0 * m.out_lat / m.rate : 0;
  return s;
}

int CoreAudioEngine::input_channels() const { return impl_->inputs; }
int CoreAudioEngine::output_channels() const { return impl_->outputs; }
std::string CoreAudioEngine::device_name() const { return impl_->name; }

#endif

}  // namespace dspaes::engine
