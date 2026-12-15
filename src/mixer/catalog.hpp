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
  std::vector<std::string> variants;  // nombres reales del AU (mono, estéreo...)
};

// Nombre para mostrar: saca el prefijo del fabricante ("Waves: ") y las marcas de
// formato ("Mono", "Stereo", "(m)", "(s)", "M/S"...).
std::string display_name(const std::string& au_name, std::string* maker = nullptr);

// Agrupa una lista de nombres AU en entradas (una por plugin, con sus variantes).
std::vector<CatalogEntry> build_catalog(const std::vector<std::string>& au_names);

// Catálogo del sistema: procesadores propios + Audio Units instalados (solo macOS).
std::vector<CatalogEntry> system_catalog();

// Elige la variante del AU según la cantidad de canales del canal del mixer.
std::string pick_variant(const CatalogEntry& e, int channels);

}  // namespace dspaes::mixer
