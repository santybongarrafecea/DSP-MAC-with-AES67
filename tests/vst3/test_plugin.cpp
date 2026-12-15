// Plugin VST3 de prueba: multiplica por "Gain" (0..1, por defecto 0,5) y declara
// 32 muestras de latencia. Solo se usa en los tests del host.
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"

#include <csignal>
#include <thread>

using namespace Steinberg;
using namespace Steinberg::Vst;

// Variantes rotas para probar el escáner: una se cuelga al cargarse y otra se cae.
#if defined(DSP_TEST_HANG)
static struct Hang {
  Hang() {
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
} g_hang;
#elif defined(DSP_TEST_CRASH)
static struct Crash {
  Crash() { std::raise(SIGSEGV); }
} g_crash;
#endif

namespace {
const FUID kUid(0x5D1E3A10, 0x2B6C4F7A, 0x9E0D8C11, 0x44A7B3C2);
constexpr ParamID kGain = 100;

class TestGain : public SingleComponentEffect {
 public:
  static FUnknown* create(void*) { return static_cast<IAudioProcessor*>(new TestGain); }

  tresult PLUGIN_API initialize(FUnknown* ctx) SMTG_OVERRIDE {
    const tresult r = SingleComponentEffect::initialize(ctx);
    if (r != kResultOk) return r;
    addAudioInput(STR16("In"), SpeakerArr::kStereo);
    addAudioOutput(STR16("Out"), SpeakerArr::kStereo);
    parameters.addParameter(STR16("Gain"), nullptr, 0, 0.5, ParameterInfo::kCanAutomate, kGain);
    return kResultOk;
  }
  tresult PLUGIN_API setBusArrangements(SpeakerArrangement* in, int32 nin, SpeakerArrangement* out,
                                        int32 nout) SMTG_OVERRIDE {
    // Acepta mono o estéreo, igual en entrada y salida.
    if (nin != 1 || nout != 1 || in[0] != out[0]) return kResultFalse;
    if (in[0] != SpeakerArr::kMono && in[0] != SpeakerArr::kStereo) return kResultFalse;
    removeAudioBusses();
    addAudioInput(STR16("In"), in[0]);
    addAudioOutput(STR16("Out"), out[0]);
    return kResultTrue;
  }
  uint32 PLUGIN_API getLatencySamples() SMTG_OVERRIDE { return 32; }
  tresult PLUGIN_API canProcessSampleSize(int32 s) SMTG_OVERRIDE {
    return s == kSample32 ? kResultTrue : kResultFalse;
  }
  tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE {
    if (data.inputParameterChanges) {
      for (int32 i = 0; i < data.inputParameterChanges->getParameterCount(); ++i) {
        auto* q = data.inputParameterChanges->getParameterData(i);
        int32 off;
        ParamValue v;
        if (q && q->getParameterId() == kGain && q->getPoint(q->getPointCount() - 1, off, v) == kResultOk) {
          gain_ = v;
        }
      }
    }
    if (data.numInputs == 0 || data.numOutputs == 0) return kResultOk;
    const int32 ch = data.outputs[0].numChannels;
    for (int32 c = 0; c < ch; ++c) {
      const float* in = data.inputs[0].channelBuffers32[c];
      float* out = data.outputs[0].channelBuffers32[c];
      for (int32 i = 0; i < data.numSamples; ++i) out[i] = in[i] * float(gain_);
    }
    return kResultOk;
  }

 private:
  double gain_ = 0.5;
};
}  // namespace

BEGIN_FACTORY_DEF("DSP Tests", "https://example.invalid", "mailto:none@example.invalid")
DEF_CLASS2(INLINE_UID_FROM_FUID(kUid), PClassInfo::kManyInstances, kVstAudioEffectClass,
           "Test Gain Stereo", Vst::kDistributable, "Fx", "1.0.0", kVstVersionString,
           TestGain::create)
END_FACTORY
