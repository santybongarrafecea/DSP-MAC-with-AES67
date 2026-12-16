#include "control/key_sync.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

namespace dspaes::control {

namespace {
const char* kSharp[12] = {"c", "c#", "d", "d#", "e", "f", "f#", "g", "g#", "a", "a#", "b"};
const char* kFlat[12] = {"c", "db", "d", "eb", "e", "f", "gb", "g", "ab", "a", "bb", "b"};

std::string replace_all(std::string s, const std::string& a, const std::string& b) {
  for (size_t p = s.find(a); p != std::string::npos; p = s.find(a, p + b.size())) s.replace(p, a.size(), b);
  return s;
}

// Minúsculas, ♯/♭ y "sharp"/"flat" a #/b.
std::string norm(std::string s) {
  s = replace_all(s, "\xE2\x99\xAF", "#");  // ♯
  s = replace_all(s, "\xE2\x99\xAD", "b");  // ♭
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  s = replace_all(s, " sharp", "#");
  s = replace_all(s, "-sharp", "#");
  s = replace_all(s, " flat", "b");
  s = replace_all(s, "-flat", "b");
  return s;
}

std::vector<std::string> tokens(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == '/' || c == ' ' || c == '(' || c == ')' || c == ',' || c == '|' || c == '-') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string squash(const std::string& s) {
  std::string o;
  for (char c : s)
    if (c != ' ' && c != '-' && c != '_' && c != '.') o += c;
  return o;
}

// spelling: 1 = solo como sostenido/natural, 2 = solo como bemol, 0 = cualquiera de los dos.
bool text_is_root(const std::string& text, int root, int spelling) {
  const auto t = norm(text);
  for (const auto& tok : tokens(t)) {
    if (spelling != 2 && tok == kSharp[root]) return true;
    if (spelling != 1 && tok == kFlat[root]) return true;
  }
  return false;
}

std::vector<std::string> scale_names(const std::string& scale) {
  if (scale == "major") return {"major", "maj", "ionian", "mayor"};
  if (scale == "minor") return {"minor", "min", "naturalminor", "aeolian", "menor"};
  if (scale == "chromatic") return {"chromatic", "chrom", "chromat", "cromatica"};
  if (scale == "harmonic_minor") return {"harmonicminor", "harmminor", "minorharmonic"};
  if (scale == "melodic_minor") return {"melodicminor", "melminor", "minormelodic"};
  return {scale};
}

bool text_is_scale(const std::string& text, const std::string& scale) {
  const auto t = squash(norm(text));
  for (const auto& n : scale_names(scale))
    if (t == n) return true;
  return false;
}

bool is_key_param(const std::string& name) {
  const auto n = norm(name);
  if (n.find("keyboard") != std::string::npos || n.find("key track") != std::string::npos) return false;
  return n == "key" || n == "root" || n == "tonic" || n.find("key") == 0 || n.find("root") != std::string::npos ||
         n.find(" key") != std::string::npos;
}

bool is_scale_param(const std::string& name) {
  const auto n = norm(name);
  return n.find("scale") != std::string::npos && n.find("detune") == std::string::npos &&
         n.find("rescale") == std::string::npos;
}

// Recorre los valores posibles del parámetro y devuelve el primero cuyo texto cumple pred.
template <class Pred>
std::optional<float> find_value(const host::Processor& p, const host::ParamInfo& pi, Pred pred) {
  const float lo = std::min(pi.min, pi.max), hi = std::max(pi.min, pi.max);
  const bool integral = std::fabs(lo - std::round(lo)) < 1e-6f && std::fabs(hi - std::round(hi)) < 1e-6f &&
                        hi - lo >= 2 && hi - lo <= 256;  // 0..1 suele ser normalizado (VST3)
  const int steps = integral ? int(hi - lo) : 512;
  for (int i = 0; i <= steps; ++i) {
    const float v = integral ? lo + float(i) : lo + (hi - lo) * float(i) / float(steps);
    const std::string t = p.param_text(pi.id, v);
    if (!t.empty() && pred(t)) return v;
  }
  return std::nullopt;
}
}  // namespace

std::optional<int> root_from(const std::string& letter, const std::string& accidental) {
  static const int base[7] = {9, 11, 0, 2, 4, 5, 7};  // A B C D E F G
  if (letter.size() != 1) return std::nullopt;
  const char c = char(std::toupper(static_cast<unsigned char>(letter[0])));
  if (c < 'A' || c > 'G') return std::nullopt;
  int r = base[c - 'A'];
  if (accidental == "#") r += 1;
  else if (accidental == "b") r += 11;
  return r % 12;
}

std::string key_name(const Key& k) {
  std::string n = (k.prefer_flat ? kFlat : kSharp)[k.root % 12];
  n[0] = char(std::toupper(static_cast<unsigned char>(n[0])));
  return n;
}

KeyMatch match_key(const host::Processor& p, const Key& k) {
  KeyMatch m;
  for (const auto& pi : p.params()) {
    if (!m.key_param && is_key_param(pi.name)) {
      // Primero con la escritura elegida (Db se queda Db si el plugin tiene "Db"); si el plugin
      // solo tiene la otra (C#), se usa esa, que suena igual.
      auto v = find_value(p, pi, [&](const std::string& t) { return text_is_root(t, k.root, k.prefer_flat ? 2 : 1); });
      if (!v) v = find_value(p, pi, [&](const std::string& t) { return text_is_root(t, k.root, 0); });
      if (v) {
        m.key_param = pi.id;
        m.key_value = v;
        m.key_param_name = pi.name;
        continue;
      }
    }
    if (!m.scale_param && is_scale_param(pi.name)) {
      if (auto v = find_value(p, pi, [&](const std::string& t) { return text_is_scale(t, k.scale); })) {
        m.scale_param = pi.id;
        m.scale_value = v;
        m.scale_param_name = pi.name;
      }
    }
  }
  return m;
}

}  // namespace dspaes::control
