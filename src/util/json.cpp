#include "util/json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace dspaes::util {

namespace {
const Json kNull;
const std::string kEmpty;
const Json::Array kEmptyArray;
const Json::Object kEmptyObject;

void escape(const std::string& s, std::string& out) {
  out += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += char(c);
        }
    }
  }
  out += '"';
}

struct Parser {
  const std::string& t;
  size_t i = 0;
  std::string err;

  void ws() {
    while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i;
  }
  bool fail(const char* msg) {
    if (err.empty()) err = std::string(msg) + " (posición " + std::to_string(i) + ")";
    return false;
  }
  bool lit(const char* w) {
    size_t n = 0;
    while (w[n]) ++n;
    if (t.compare(i, n, w) != 0) return false;
    i += n;
    return true;
  }
  static void utf8(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
      out += char(cp);
    } else if (cp < 0x800) {
      out += char(0xC0 | (cp >> 6));
      out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += char(0xE0 | (cp >> 12));
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    } else {
      out += char(0xF0 | (cp >> 18));
      out += char(0x80 | ((cp >> 12) & 0x3F));
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    }
  }
  bool hex4(uint32_t& v) {
    if (i + 4 > t.size()) return fail("escape \\u incompleto");
    v = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = t[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
      else return fail("escape \\u inválido");
    }
    return true;
  }
  bool str(std::string& out) {
    if (t[i] != '"') return fail("se esperaba una cadena");
    ++i;
    while (i < t.size()) {
      const char c = t[i++];
      if (c == '"') return true;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (i >= t.size()) break;
      const char e = t[i++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          uint32_t cp = 0;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && t.compare(i, 2, "\\u") == 0) {
            i += 2;
            uint32_t lo = 0;
            if (!hex4(lo)) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          utf8(cp, out);
          break;
        }
        default: return fail("escape inválido");
      }
    }
    return fail("cadena sin cerrar");
  }
  bool value(Json& out, int depth) {
    if (depth > 64) return fail("anidado demasiado profundo");
    ws();
    if (i >= t.size()) return fail("fin inesperado");
    const char c = t[i];
    if (c == '{') {
      ++i;
      out = Json::object();
      ws();
      if (i < t.size() && t[i] == '}') {
        ++i;
        return true;
      }
      while (true) {
        ws();
        std::string key;
        if (i >= t.size() || !str(key)) return fail("se esperaba una clave");
        ws();
        if (i >= t.size() || t[i] != ':') return fail("se esperaba ':'");
        ++i;
        Json v;
        if (!value(v, depth + 1)) return false;
        out[key] = std::move(v);
        ws();
        if (i < t.size() && t[i] == ',') {
          ++i;
          continue;
        }
        if (i < t.size() && t[i] == '}') {
          ++i;
          return true;
        }
        return fail("se esperaba ',' o '}'");
      }
    }
    if (c == '[') {
      ++i;
      out = Json::array();
      ws();
      if (i < t.size() && t[i] == ']') {
        ++i;
        return true;
      }
      while (true) {
        Json v;
        if (!value(v, depth + 1)) return false;
        out.push_back(std::move(v));
        ws();
        if (i < t.size() && t[i] == ',') {
          ++i;
          continue;
        }
        if (i < t.size() && t[i] == ']') {
          ++i;
          return true;
        }
        return fail("se esperaba ',' o ']'");
      }
    }
    if (c == '"') {
      std::string s;
      if (!str(s)) return false;
      out = Json(std::move(s));
      return true;
    }
    if (lit("true")) {
      out = Json(true);
      return true;
    }
    if (lit("false")) {
      out = Json(false);
      return true;
    }
    if (lit("null")) {
      out = Json();
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      const char* start = t.c_str() + i;
      char* end = nullptr;
      const double v = std::strtod(start, &end);
      if (end == start) return fail("número inválido");
      i += size_t(end - start);
      out = Json(v);
      return true;
    }
    return fail("valor inesperado");
  }
};
}  // namespace

const std::string& Json::as_string() const { return type_ == Type::String ? s_ : kEmpty; }

size_t Json::size() const {
  if (type_ == Type::Array) return a_->size();
  if (type_ == Type::Object) return o_->size();
  return 0;
}

const Json& Json::operator[](size_t i) const {
  if (type_ != Type::Array || i >= a_->size()) return kNull;
  return (*a_)[i];
}

void Json::push_back(Json v) {
  if (type_ != Type::Array) *this = array();
  a_->push_back(std::move(v));
}

const Json::Array& Json::items() const { return type_ == Type::Array ? *a_ : kEmptyArray; }

Json& Json::operator[](const std::string& key) {
  if (type_ != Type::Object) *this = object();
  return (*o_)[key];
}

const Json& Json::get(const std::string& key) const {
  if (type_ != Type::Object) return kNull;
  const auto it = o_->find(key);
  return it == o_->end() ? kNull : it->second;
}

bool Json::has(const std::string& key) const {
  return type_ == Type::Object && o_->count(key) > 0;
}

const Json::Object& Json::members() const { return type_ == Type::Object ? *o_ : kEmptyObject; }

void Json::dump_to(std::string& out) const {
  switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += b_ ? "true" : "false"; break;
    case Type::Number: {
      if (!std::isfinite(n_)) {
        out += "null";
      } else if (n_ == std::floor(n_) && std::fabs(n_) < 1e15) {
        out += std::to_string((long long)n_);
      } else {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.6g", n_);
        out += buf;
      }
      break;
    }
    case Type::String: escape(s_, out); break;
    case Type::Array: {
      out += '[';
      bool first = true;
      for (const auto& v : *a_) {
        if (!first) out += ',';
        first = false;
        v.dump_to(out);
      }
      out += ']';
      break;
    }
    case Type::Object: {
      out += '{';
      bool first = true;
      for (const auto& [k, v] : *o_) {
        if (!first) out += ',';
        first = false;
        escape(k, out);
        out += ':';
        v.dump_to(out);
      }
      out += '}';
      break;
    }
  }
}

std::string Json::dump() const {
  std::string out;
  dump_to(out);
  return out;
}

bool Json::parse(const std::string& text, Json& out, std::string& error) {
  Parser p{text, 0, {}};
  Json v;
  if (!p.value(v, 0)) {
    error = p.err;
    return false;
  }
  p.ws();
  if (p.i != text.size()) {
    error = "texto sobrante después del JSON";
    return false;
  }
  out = std::move(v);
  return true;
}

}  // namespace dspaes::util
