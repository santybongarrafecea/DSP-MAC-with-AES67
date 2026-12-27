#include "mixer/catalog.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>

#if defined(__APPLE__)
#include "host/au_processor.hpp"
#endif
#if defined(DSP_WITH_VST3)
#include "host/vst3_processor.hpp"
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
    e.format = "AU";
  }
  std::vector<CatalogEntry> out;
  for (auto& [id, e] : by_id) out.push_back(std::move(e));
  std::sort(out.begin(), out.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
    return lower(a.maker + a.name) < lower(b.maker + b.name);
  });
  return out;
}

std::vector<CatalogEntry> builtin_catalog() {
  return {
      {"builtin:gain", "Ganancia", "DSP", {}, ""},
      {"builtin:hpf", "Pasa altos", "DSP", {}, ""},
      {"builtin:delay", "Retardo", "DSP", {}, ""},
      {kDeFeedbackId, "De-feedback", "DSP", {}, ""},
  };
}

std::vector<CatalogEntry> build_vst3_catalog(const std::vector<Vst3Found>& found) {
  std::map<std::string, CatalogEntry> by_id;
  for (const auto& f : found) {
    const std::string name = display_name(f.name);
    const std::string id = "vst3:" + (f.vendor.empty() ? "" : f.vendor + ": ") + name;
    auto& e = by_id[id];
    e.id = id;
    e.name = name;
    e.maker = f.vendor;
    e.format = "VST3";
    e.variants.push_back(f.path + "|" + f.cid + "|" + f.name);
  }
  std::vector<CatalogEntry> out;
  for (auto& [id, e] : by_id) out.push_back(std::move(e));
  return out;
}

std::vector<CatalogEntry> system_catalog(const std::vector<std::string>& extra_vst3_dirs,
                                         std::vector<std::string>* errors) {
  std::vector<Vst3Found> found;
#if defined(DSP_WITH_VST3)
  for (const auto& v : host::scan_vst3(extra_vst3_dirs, errors)) {
    found.push_back({v.path, v.cid, v.name, v.vendor});
  }
#else
  (void)extra_vst3_dirs;
  (void)errors;
#endif
  return catalog_with(found);
}

std::vector<CatalogEntry> catalog_with(const std::vector<Vst3Found>& found) {
  std::vector<CatalogEntry> out = builtin_catalog();
  const size_t own = out.size();  // los propios quedan primeros
#if defined(__APPLE__)
  std::vector<std::string> names;
  for (const auto& a : host::list_audio_units()) names.push_back(a.name);
  for (auto& e : build_catalog(names)) out.push_back(std::move(e));
#endif
  // Si un plugin está como AU y como VST3, se ofrece solo el AU.
  auto key = [](const CatalogEntry& e) {
    std::string k;
    for (char c : lower(e.maker + "|" + e.name))
      if (std::isalnum(static_cast<unsigned char>(c)) || c == '|') k += c;
    return k;
  };
  std::set<std::string> au_keys;
  for (const auto& e : out)
    if (e.format == "AU") au_keys.insert(key(e));
  for (auto& e : build_vst3_catalog(found)) {
    e.hidden = au_keys.count(key(e)) > 0;
    out.push_back(std::move(e));
  }
  std::stable_sort(out.begin() + std::ptrdiff_t(own), out.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
    return lower(a.maker + "\x01" + a.name + "\x01" + a.format) <
           lower(b.maker + "\x01" + b.name + "\x01" + b.format);
  });
  return out;
}

namespace {
// Qué variante es, por su nombre: 1 mono, 2 estéreo, 3 mono a estéreo, 0 sin marca.
int variant_kind(const std::string& v) {
  const auto bar = v.rfind('|');  // en VST3 el nombre está al final de "ruta|id|nombre"
  const std::string l = lower(bar == std::string::npos ? v : v.substr(bar + 1));
  for (const char* ms : {"mono/stereo", "mono-stereo", "mono>stereo", "mono->stereo", "mono to stereo", "(m/s)",
                         " m/s", "(m>s)", "m->s"}) {
    if (l.find(ms) != std::string::npos) return 3;
  }
  if (l.find("stereo") != std::string::npos || l.find("(s)") != std::string::npos) return 2;
  if (l.find("mono") != std::string::npos || l.find("(m)") != std::string::npos) return 1;
  return 0;
}
}  // namespace

std::string pick_variant(const CatalogEntry& e, int channels) {
  if (e.variants.empty()) return "";
  // Orden de preferencia de cada caso; 0 = sin marca (suele aceptar cualquier cantidad).
  std::vector<int> pref;
  if (channels == kMonoToStereo) pref = {3, 2, 0};
  else if (channels == 1) pref = {1, 0};
  else pref = {2, 0};
  for (int want : pref)
    for (const auto& v : e.variants)
      if (variant_kind(v) == want) return v;
  return e.variants.front();
}

bool is_feedback_plugin(const CatalogEntry& e) {
  if (e.id == kDeFeedbackId) return true;
  const std::string n = lower(e.name);
  for (const char* k : {"feedback", "fdbk", "howl"}) {
    if (n.find(k) != std::string::npos) return true;
  }
  return false;
}

bool is_pitch_plugin(const CatalogEntry& e) {
  std::string n = e.name + " " + e.maker;
  for (auto& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
  if (n.find("tuner") != std::string::npos) return false;  // afinadores (solo miden)
  for (const char* k : {"tune", "pitch", "melodyne", "graillon", "antares"}) {
    if (n.find(k) != std::string::npos) return true;
  }
  return false;
}

}  // namespace dspaes::mixer
