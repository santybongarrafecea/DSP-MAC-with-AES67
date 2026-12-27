// Catálogo de procesadores que se pueden insertar en un slot: los propios y, en macOS,
// los Audio Unit instalados (Waves incluidos).
#pragma once

#include <string>
#include <vector>

namespace dspaes::mixer {

struct CatalogEntry {
  std::string id;         // lo que se guarda en el estado: "au:CLA-76", "builtin:hpf"
  std::string name;       // para mostrar: nombre completo sin "Mono"/"Stereo" ni fabricante
  std::string maker;      // "Waves", "Apple", "DSP"
  std::vector<std::string> variants;  // AU: nombres reales; VST3: "ruta|id de clase|nombre"
  std::string format;                 // "AU", "VST3" o vacío (propios)
  bool hidden = false;  // VST3 que también está como AU: no se ofrece (se prefiere el AU), pero
                        // sigue cargando en shows viejos que lo usan
};

// Canales que se le piden a la fábrica para el plugin que convierte el canal de mono a
// estéreo: se prefiere su versión "Mono/Stereo" (1 entrada, 2 salidas).
constexpr int kMonoToStereo = -2;

// Plugins de afinación (Auto-Tune, Waves Tune, Melodyne...): los únicos que acepta el slot de pitch.
bool is_pitch_plugin(const CatalogEntry& e);

// El de-feedback propio (red neuronal, ver host/defeedback_processor.hpp).
constexpr const char* kDeFeedbackId = "builtin:defeedback";

// Supresores de acople (el propio, X-FDBK...), por nombre: van primeros en la lista del slot de
// de-feedback. Es solo el orden; ese slot acepta cualquier plugin.
bool is_feedback_plugin(const CatalogEntry& e);

// Nombre para mostrar: saca el prefijo del fabricante ("Waves: ") y las marcas de
// formato ("Mono", "Stereo", "(m)", "(s)", "M/S"...).
std::string display_name(const std::string& au_name, std::string* maker = nullptr);

// Agrupa una lista de nombres AU en entradas (una por plugin, con sus variantes).
std::vector<CatalogEntry> build_catalog(const std::vector<std::string>& au_names);

// Solo los procesadores propios (ganancia, pasa altos, retardo).
std::vector<CatalogEntry> builtin_catalog();

// Agrupa los VST3 encontrados (variante = "ruta|id|nombre").
struct Vst3Found {
  std::string path, cid, name, vendor;
};
std::vector<CatalogEntry> build_vst3_catalog(const std::vector<Vst3Found>& found);

// Procesadores propios + Audio Units (macOS) + los VST3 ya escaneados (sin cargar nada).
std::vector<CatalogEntry> catalog_with(const std::vector<Vst3Found>& vst3);

// Catálogo del sistema (escanea VST3 en este mismo proceso; solo para tests): procesadores propios, Audio Units (macOS) y VST3 (si se compiló con
// VST3). Los errores de plugins que no cargan van a errors.
std::vector<CatalogEntry> system_catalog(const std::vector<std::string>& extra_vst3_dirs = {},
                                         std::vector<std::string>* errors = nullptr);

// Elige la variante según los canales: 1 (Mono), 2 (Stereo) o kMonoToStereo (Mono/Stereo; si
// no hay, Stereo).
std::string pick_variant(const CatalogEntry& e, int channels);

}  // namespace dspaes::mixer
