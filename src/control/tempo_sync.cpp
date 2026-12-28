#include "control/tempo_sync.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace dspaes::control {

namespace {
// Minúsculas, solo letras y números: "Pre-Delay (ms)" -> "predelayms".
std::string squash(const std::string& s) {
  std::string o;
  for (char c : s)
    if (std::isalnum(static_cast<unsigned char>(c))) o += char(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

bool has_any(const std::string& s, std::initializer_list<const char*> words) {
  return std::any_of(words.begin(), words.end(), [&](const char* w) { return s.find(w) != std::string::npos; });
}

// ms por unidad; 0 = no es una unidad de tiempo.
double unit_scale(const std::string& unit) {
  const auto u = squash(unit);
  if (u == "ms" || u == "msec" || u == "msecs" || u == "millisecond" || u == "milliseconds") return 1;
  if (u == "s" || u == "sec" || u == "secs" || u == "second" || u == "seconds") return 1000;
  return 0;
}

// Sin unidad en ningún lado: en un delay o predelay con recorrido de decenas o más, son ms.
bool assume_ms(TimeKind k) { return k == TimeKind::Delay || k == TimeKind::PreDelay; }

std::optional<double> ms_at(const host::Processor& p, const host::ParamInfo& pi, float v, bool assume) {
  const std::string t = p.param_text(pi.id, v);
  if (!t.empty()) return parse_ms(t, pi.unit, assume);
  const double k = unit_scale(pi.unit);
  if (k > 0) return double(v) * k;
  return std::nullopt;
}

struct Curve {
  std::vector<std::pair<float, double>> points;  // valor, ms (solo los que son tiempos)
  double min_ms = 0, max_ms = 0;
};
std::optional<Curve> sample(const host::Processor& p, const host::ParamInfo& pi, int n) {
  if (!(pi.max > pi.min)) return std::nullopt;
  const auto kind = kind_by_name(p, pi);
  bool assume = assume_ms(kind) && pi.unit.empty();
  Curve c;
  for (int i = 0; i < n; ++i) {
    const float v = pi.min + (pi.max - pi.min) * float(i) / float(n - 1);
    if (auto ms = ms_at(p, pi, v, assume)) c.points.push_back({v, *ms});
    // La mayoría de los parámetros no son tiempos: se descartan sin recorrerlos enteros.
    if (i == 4 && c.points.size() < 2) return std::nullopt;
  }
  if (int(c.points.size()) * 2 < n) return std::nullopt;
  const auto [lo, hi] = std::minmax_element(c.points.begin(), c.points.end(),
                                            [](const auto& a, const auto& b) { return a.second < b.second; });
  c.min_ms = lo->second;
  c.max_ms = hi->second;
  if (c.min_ms < 0 || c.max_ms <= c.min_ms) return std::nullopt;
  // Sin unidad y con recorrido corto (0..1, 0..10) no se puede saber qué mide.
  if (assume && c.max_ms < 20 && !ms_at(p, pi, pi.max, false)) return std::nullopt;
  return c;
}
}  // namespace

TimeKind kind_by_name(const host::Processor& p, const host::ParamInfo& pi) {
  const auto n = squash(pi.name);
  if (has_any(n, {"predelay", "predly", "predel"})) return TimeKind::PreDelay;
  if (has_any(n, {"feedback", "attack", "release", "decay", "reverb", "smooth", "glide", "duck", "mix", "level", "gain", "pan", "width", "depth", "rate",
                  "amount", "send", "color", "tone", "freq", "cut", "mod", "sync", "note", "tempo", "bpm", "diff", "filter",
                  "size", "density", "wet", "dry", "spread"})) return TimeKind::Time;
  if (has_any(n, {"delay", "dly", "echo"})) return TimeKind::Delay;
  // En un delay el parámetro puede llamarse solo "Time"; en una reverb eso es la cola.
  if (n.find("time") != std::string::npos && has_any(squash(p.name()), {"delay", "dly", "echo"})) return TimeKind::Delay;
  return TimeKind::Time;
}

const std::vector<Division>& divisions() {
  static const std::vector<Division> d = {
      {"1/1", "1/1 (redonda)", 4},
      {"1/2D", "1/2 con puntillo", 3},
      {"1/2", "1/2 (blanca)", 2},
      {"1/2T", "1/2 tresillo", 4.0 / 3},
      {"1/4D", "1/4 con puntillo", 1.5},
      {"1/4", "1/4 (negra)", 1},
      {"1/4T", "1/4 tresillo", 2.0 / 3},
      {"1/8D", "1/8 con puntillo", 0.75},
      {"1/8", "1/8 (corchea)", 0.5},
      {"1/8T", "1/8 tresillo", 1.0 / 3},
      {"1/16D", "1/16 con puntillo", 0.375},
      {"1/16", "1/16 (semicorchea)", 0.25},
      {"1/16T", "1/16 tresillo", 1.0 / 6},
      {"1/32", "1/32", 0.125},
      {"1/64", "1/64", 0.0625},
      {"1/128", "1/128", 0.03125},
  };
  return d;
}

const Division* find_division(const std::string& id) {
  for (const auto& d : divisions())
    if (id == d.id) return &d;
  return nullptr;
}

std::optional<double> parse_ms(const std::string& text, const std::string& unit, bool assume) {
  size_t i = 0;
  while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
  // Número escrito a mano (no strtod): no depende del idioma del sistema y acepta coma.
  double n = 0, dec = 0;
  bool digits = false;
  for (; i < text.size(); ++i) {
    const char c = text[i];
    if (std::isdigit(static_cast<unsigned char>(c))) {
      digits = true;
      if (dec > 0) {
        n += (c - '0') * dec;
        dec /= 10;
      } else {
        n = n * 10 + (c - '0');
      }
    } else if ((c == '.' || c == ',') && dec == 0) {
      dec = 0.1;
    } else {
      break;
    }
  }
  if (!digits) return std::nullopt;
  std::string rest = text.substr(i);
  rest.erase(std::remove_if(rest.begin(), rest.end(), [](unsigned char c) { return std::isspace(c) || c == 0; }), rest.end());
  if (rest.empty()) {
    const double k = unit_scale(unit);
    if (k > 0) return n * k;
    return assume && unit.empty() ? std::optional<double>(n) : std::nullopt;
  }
  const double k = std::isalpha(static_cast<unsigned char>(rest[0])) ? unit_scale(rest) : 0;
  return k > 0 ? std::optional<double>(n * k) : std::nullopt;
}

TimeKind time_kind(const host::Processor& p, const host::ParamInfo& pi) {
  return sample(p, pi, 13) ? kind_by_name(p, pi) : TimeKind::None;
}

std::optional<double> value_ms(const host::Processor& p, const host::ParamInfo& pi, float value) {
  return ms_at(p, pi, value, assume_ms(kind_by_name(p, pi)) && pi.unit.empty());
}

std::optional<TimeMatch> match_time(const host::Processor& p, const host::ParamInfo& pi, double ms) {
  const auto c = sample(p, pi, 65);
  if (!c || !(ms > 0)) return std::nullopt;
  TimeMatch m;
  const double eps = 1e-6 * c->max_ms;
  while (ms * m.factor > c->max_ms + eps) m.factor /= 2;
  while (ms * m.factor < c->min_ms - eps && ms * m.factor * 2 <= c->max_ms + eps) m.factor *= 2;
  m.ms = ms * m.factor;
  if (m.ms < c->min_ms - eps) return std::nullopt;

  // El valor ya es el tiempo (en ms o s): se usa exacto, sin el redondeo del texto.
  if (const double k = unit_scale(pi.unit); k > 0) {
    const double tol = std::max(1.0, 0.01 * c->max_ms);
    if (std::all_of(c->points.begin(), c->points.end(),
                    [&](const auto& q) { return std::fabs(q.second - double(q.first) * k) <= tol; })) {
      m.value = std::clamp(float(m.ms / k), pi.min, pi.max);
      return m;
    }
  }

  // Si no, se busca el tramo que contiene el tiempo y se lo achica por mitades.
  for (size_t i = 0; i + 1 < c->points.size(); ++i) {
    auto [va, ta] = c->points[i];
    auto [vb, tb] = c->points[i + 1];
    if (m.ms < std::min(ta, tb) - eps || m.ms > std::max(ta, tb) + eps) continue;
    for (int k = 0; k < 24; ++k) {
      const float mid = 0.5f * (va + vb);
      const auto t = value_ms(p, pi, mid);
      if (!t) break;
      if ((*t < m.ms) == (ta < tb)) {
        va = mid;
        ta = *t;
      } else {
        vb = mid;
        tb = *t;
      }
    }
    m.value = std::fabs(ta - m.ms) < std::fabs(tb - m.ms) ? va : vb;
    return m;
  }
  return std::nullopt;
}

}  // namespace dspaes::control
