// Host de plugins VST3 (macOS y Linux), con el SDK oficial de Steinberg.
#pragma once

#if defined(DSP_WITH_VST3)

#include <memory>
#include <string>
#include <vector>

#include "host/processor.hpp"

namespace dspaes::host {

struct Vst3Info {
  std::string path;    // carpeta .vst3
  std::string cid;     // id de la clase (hex)
  std::string name;    // "CLA-76 Stereo"
  std::string vendor;  // "Waves"
};

// Busca efectos VST3 en las carpetas estándar del sistema (macOS: /Library/Audio/Plug-Ins/VST3
// y ~/Library/Audio/Plug-Ins/VST3; Linux: ~/.vst3, /usr/lib/vst3, /usr/local/lib/vst3) y en
// extra_dirs. Carga cada plugin para leer su lista de clases, como hacen los DAW.
std::vector<Vst3Info> scan_vst3(const std::vector<std::string>& extra_dirs,
                                std::vector<std::string>* errors = nullptr);

class Vst3Processor : public Processor {
 public:
  static std::unique_ptr<Processor> create(const std::string& path, const std::string& cid,
                                           std::string& error);
};

}  // namespace dspaes::host

#endif
