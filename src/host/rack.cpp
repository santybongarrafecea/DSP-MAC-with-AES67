#include "host/rack.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

namespace dspaes::host {
namespace {

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

// Separa en palabras respetando "comillas".
bool tokenize(const std::string& s, std::vector<std::string>& out, std::string& error) {
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size()) break;
    if (s[i] == '"') {
      const size_t end = s.find('"', i + 1);
      if (end == std::string::npos) {
        error = "falta cerrar comillas";
        return false;
      }
      out.push_back(s.substr(i + 1, end - i - 1));
      i = end + 1;
    } else {
      size_t end = i;
      while (end < s.size() && !std::isspace(static_cast<unsigned char>(s[end]))) ++end;
      out.push_back(s.substr(i, end - i));
      i = end;
    }
  }
  return true;
}

}  // namespace

bool parse_rack(const std::string& text, std::vector<StripSpec>& out, std::string& error) {
  std::istringstream in(text);
  std::string line;
  int line_no = 0;
  auto fail = [&](const std::string& msg) {
    error = "línea " + std::to_string(line_no) + ": " + msg;
    return false;
  };
  while (std::getline(in, line)) {
    ++line_no;
    const auto hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);
    line = trim(line);
    if (line.empty()) continue;

    const auto colon = line.find(':');
    if (colon == std::string::npos) return fail("falta ':' entre los canales y la cadena");
    StripSpec spec;
    const std::string chans = trim(line.substr(0, colon));
    const auto dash = chans.find('-');
    const int a = std::atoi(chans.c_str());
    const int b = dash == std::string::npos ? a : std::atoi(chans.c_str() + dash + 1);
    if (a < 1 || b < a) return fail("canales inválidos: \"" + chans + "\"");
    spec.first = a - 1;
    spec.count = b - a + 1;

    std::string chain = line.substr(colon + 1);
    // Los ';' dentro de comillas no separan.
    std::vector<std::string> items;
    std::string cur;
    bool quoted = false;
    for (char ch : chain) {
      if (ch == '"') quoted = !quoted;
      if (ch == ';' && !quoted) {
        items.push_back(cur);
        cur.clear();
      } else {
        cur += ch;
      }
    }
    items.push_back(cur);

    for (const auto& raw : items) {
      std::vector<std::string> tok;
      std::string terr;
      if (!tokenize(raw, tok, terr)) return fail(terr);
      if (tok.empty()) continue;
      StripSpec::Item item;
      item.type = tok[0];
      for (size_t i = 1; i < tok.size(); ++i) {
        const auto eq = tok[i].find('=');
        // En "au", los argumentos con '=' son parámetros: "Threshold=-6".
        if (eq != std::string::npos && i > 1) {
          item.params.emplace_back(trim(tok[i].substr(0, eq)),
                                   float(std::atof(tok[i].c_str() + eq + 1)));
        } else {
          item.args.push_back(tok[i]);
        }
      }
      spec.chain.push_back(std::move(item));
    }
    if (spec.chain.empty()) return fail("la cadena está vacía");
    out.push_back(std::move(spec));
  }
  return true;
}

bool Rack::build(const std::vector<StripSpec>& specs, int channels, double sample_rate,
                 uint32_t max_frames, bool compensate_latency, std::string& error) {
  strips_.clear();
  comp_.clear();
  max_latency_ = 0;
  std::vector<int> owner(size_t(channels), -1);

  for (const auto& spec : specs) {
    if (spec.first + spec.count > channels) {
      error = "la cadena de los canales " + std::to_string(spec.first + 1) + "-" +
              std::to_string(spec.first + spec.count) + " supera los " + std::to_string(channels) +
              " canales del motor";
      return false;
    }
    for (int c = spec.first; c < spec.first + spec.count; ++c) {
      if (owner[size_t(c)] >= 0) {
        error = "el canal " + std::to_string(c + 1) + " está en dos cadenas";
        return false;
      }
      owner[size_t(c)] = int(strips_.size());
    }
    Strip strip;
    strip.first = spec.first;
    strip.count = spec.count;
    for (const auto& item : spec.chain) {
      std::string perr;
      auto p = create_processor(item.type, item.args, perr);
      if (!p) {
        error = perr;
        return false;
      }
      if (!p->prepare(sample_rate, max_frames, spec.count, perr)) {
        error = perr;
        return false;
      }
      for (const auto& [pname, value] : item.params) {
        if (!set_param_by_name(*p, pname, value, perr)) {
          error = perr;
          return false;
        }
      }
      strip.latency += p->latency_samples();
      strip.chain.push_back(std::move(p));
    }
    max_latency_ = std::max(max_latency_, strip.latency);
    strips_.push_back(std::move(strip));
  }

  comp_.resize(size_t(channels));
  if (compensate_latency && max_latency_ > 0) {
    for (int c = 0; c < channels; ++c) {
      const int s = owner[size_t(c)];
      const uint32_t lat = s >= 0 ? strips_[size_t(s)].latency : 0;
      if (lat < max_latency_) {
        auto d = std::make_unique<DelayProcessor>(max_latency_ - lat);
        std::string derr;
        d->prepare(sample_rate, max_frames, 1, derr);
        comp_[size_t(c)] = std::move(d);
      }
    }
  }
  return true;
}

void Rack::process(float* const* io, int channels, uint32_t frames) {
  for (auto& s : strips_) {
    if (s.first + s.count > channels) continue;
    float* const* sub = io + s.first;
    for (auto& p : s.chain) p->process(sub, s.count, frames);
  }
  for (int c = 0; c < channels && size_t(c) < comp_.size(); ++c) {
    if (comp_[size_t(c)]) comp_[size_t(c)]->process(io + c, 1, frames);
  }
}

}  // namespace dspaes::host
