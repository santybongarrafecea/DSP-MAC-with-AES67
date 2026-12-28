// Host de Audio Units (AUv2) en macOS. Así se cargan los plugins Waves en la Mac.
#pragma once

#if defined(__APPLE__)

#include <AudioToolbox/AudioToolbox.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "host/processor.hpp"

namespace dspaes::host {

struct AuInfo {
  std::string name;  // "Waves: CLA-76 Stereo"
  std::string type, subtype, manufacturer;  // códigos de 4 letras
};

// Lista los efectos Audio Unit instalados (tipos aufx y aumf).
std::vector<AuInfo> list_audio_units();

class AuProcessor : public Processor {
 public:
  // Busca por nombre: exacto primero, si no el primero que contenga el texto.
  static std::unique_ptr<AuProcessor> create(const std::string& name, std::string& error);
  ~AuProcessor() override;

  std::string name() const override { return name_; }
  bool prepare(double sample_rate, uint32_t max_frames, int channels, std::string& error) override {
    return prepare_io(sample_rate, max_frames, channels, channels, error);
  }
  bool prepare_io(double sample_rate, uint32_t max_frames, int in, int out, std::string& error) override;
  void process(float* const* io, int channels, uint32_t frames) override;
  uint32_t latency_samples() const override;
  std::vector<ParamInfo> params() const override;
  bool set_param(uint32_t id, float value) override;
  float get_param(uint32_t id) const override;
  std::string param_text(uint32_t id, float value) const override;
  bool get_state(std::string& blob) const override;
  bool set_state(const std::string& blob) override;
  void set_tempo(double bpm) override { tempo_ = bpm; }
  NativeKind native_kind() const override { return NativeKind::AudioUnit; }
  void* native_handle() const override { return au_; }

 private:
  AuProcessor(AudioComponentInstance au, std::string name) : au_(au), name_(std::move(name)) {}
  static OSStatus input_callback(void* ref, AudioUnitRenderActionFlags* flags,
                                 const AudioTimeStamp* ts, UInt32 bus, UInt32 frames,
                                 AudioBufferList* io);

  // Lo que el plugin le pregunta al host: tempo, compás y transporte (siempre en marcha).
  static OSStatus beat_callback(void* ref, Float64* beat, Float64* tempo);
  static OSStatus time_callback(void* ref, UInt32* to_next_beat, Float32* numerator, UInt32* denominator,
                                Float64* measure_beat);
  static OSStatus transport_callback(void* ref, Boolean* playing, Boolean* changed, Float64* sample,
                                     Boolean* cycling, Float64* cycle_start, Float64* cycle_end);

  AudioComponentInstance au_ = nullptr;
  std::string name_;
  bool initialized_ = false;
  int channels_ = 0;  // salidas
  int in_ch_ = 0;     // entradas
  double rate_ = 48000;
  std::atomic<double> sample_time_{0};
  std::atomic<double> tempo_{120}, beat_{0};
  std::vector<std::vector<float>> in_, out_;
  std::vector<uint8_t> abl_storage_;
  uint32_t current_frames_ = 0;
};

}  // namespace dspaes::host

#endif
