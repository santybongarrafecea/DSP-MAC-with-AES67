#include "mixer/catalog.hpp"

#include <algorithm>
#include <cctype>
#include <map>

#if defined(__APPLE__)
#include "host/au_processor.hpp"
#endif

namespace dspaes::mixer {

namespace {
std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
std::string trim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '-' || s.back() == '_')) s.pop_back();
  size_t i = 0;
  while (i < s.size() && s[i] == ' ') ++i;
  return s.substr(i);
}
}  // namespace

std::string display_name(const std::string& au_name, std::string* maker) {
  std::string n = au_name;
  const auto colon = n.find(": ");
  if (colon != std::string::npos) {
    if (maker) *maker = n.substr(0, colon);
    n = n.substr(colon + 2);
  } else if (maker) {
    maker->clear();
  }
  // Marcas de formato al final del nombre (algunos plugins las ponen, otros no).
  static const char* suffixes[] = {" mono/stereo", " stereo/mono", " mono", " stereo", " (m)",
                                   " (s)", " (mono)", " (stereo)", " m/s", " ms", " (m/s)",
                                   " mono-stereo", " st", " mn"};
  bool changed = true;
  while (changed) {
    changed = false;
    const std::string l = lower(n);
    for (const char* s : suffixes) {
      const std::string suf = s;
      if (l.size() > suf.size() && l.compare(l.size() - suf.size(), suf.size(), suf) == 0) {
        n = trim(n.substr(0, n.size() - suf.size()));
        changed = true;
        break;
      }
    }
  }
  return trim(n);
}

std::vector<CatalogEntry> build_catalog(const std::vector<std::string>& au_names) {
  std::map<std::string, CatalogEntry> by_id;
  for (const auto& full : au_names) {
    std::string maker;
    const std::string name = display_name(full, &maker);
    const std::string id = "au:" + (maker.empty() ? "" : maker + ": ") + name;
    auto& e = by_id[id];
    e.id = id;
    e.name = name;
    e.maker = maker;
    e.variants.push_back(full);
  }
  std::vector<CatalogEntry> out;
  for (auto& [id, e] : by_id) out.push_back(std::move(e));
  std::sort(out.begin(), out.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
    return lower(a.maker + a.name) < lower(b.maker + b.name);
  });
  return out;
}

std::vector<CatalogEntry> system_catalog() {
  std::vector<CatalogEntry> out = {
      {"builtin:gain", "Ganancia", "DSP", {}},
      {"builtin:hpf", "Pasa altos", "DSP", {}},
      {"builtin:delay", "Retardo", "DSP", {}},
  };
#if defined(__APPLE__)
  std::vector<std::string> names;
  for (const auto& a : host::list_audio_units()) names.push_back(a.name);
  for (auto& e : build_catalog(names)) out.push_back(std::move(e));
#endif
  return out;
}

std::string pick_variant(const CatalogEntry& e, int channels) {
  if (e.variants.empty()) return "";
  const char* want = channels == 1 ? "mono" : "stereo";
  for (const auto& v : e.variants) {
    if (lower(v).find(want) != std::string::npos) return v;
  }
  // Sin marca de formato: suele ser el que acepta cualquier cantidad de canales.
  for (const auto& v : e.variants) {
    const std::string l = lower(v);
    if (l.find("mono") == std::string::npos && l.find("stereo") == std::string::npos) return v;
  }
  return e.variants.front();
}

}  // namespace dspaes::mixer
