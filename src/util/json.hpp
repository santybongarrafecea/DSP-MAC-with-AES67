// JSON mínimo (sin dependencias) para el protocolo de control y el archivo de estado.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dspaes::util {

class Json {
 public:
  enum class Type { Null, Bool, Number, String, Array, Object };
  using Array = std::vector<Json>;
  using Object = std::map<std::string, Json>;

  Json() = default;
  Json(std::nullptr_t) {}
  Json(bool b) : type_(Type::Bool), b_(b) {}
  Json(int v) : type_(Type::Number), n_(v) {}
  Json(unsigned v) : type_(Type::Number), n_(v) {}
  Json(long v) : type_(Type::Number), n_(double(v)) {}
  Json(long long v) : type_(Type::Number), n_(double(v)) {}
  Json(unsigned long v) : type_(Type::Number), n_(double(v)) {}
  Json(unsigned long long v) : type_(Type::Number), n_(double(v)) {}
  Json(double v) : type_(Type::Number), n_(v) {}
  Json(float v) : type_(Type::Number), n_(v) {}
  Json(const char* s) : type_(Type::String), s_(s) {}
  Json(std::string s) : type_(Type::String), s_(std::move(s)) {}
  Json(Array a) : type_(Type::Array), a_(std::make_shared<Array>(std::move(a))) {}
  Json(Object o) : type_(Type::Object), o_(std::make_shared<Object>(std::move(o))) {}

  // Copia profunda: modificar una copia no cambia el original.
  Json(const Json& o) { *this = o; }
  Json(Json&&) noexcept = default;
  Json& operator=(const Json& o) {
    if (this == &o) return *this;
    type_ = o.type_;
    b_ = o.b_;
    n_ = o.n_;
    s_ = o.s_;
    a_ = o.a_ ? std::make_shared<Array>(*o.a_) : nullptr;
    o_ = o.o_ ? std::make_shared<Object>(*o.o_) : nullptr;
    return *this;
  }
  Json& operator=(Json&&) noexcept = default;

  static Json array() { return Json(Array{}); }
  static Json object() { return Json(Object{}); }

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::Null; }
  bool is_bool() const { return type_ == Type::Bool; }
  bool is_number() const { return type_ == Type::Number; }
  bool is_string() const { return type_ == Type::String; }
  bool is_array() const { return type_ == Type::Array; }
  bool is_object() const { return type_ == Type::Object; }

  bool as_bool(bool def = false) const { return type_ == Type::Bool ? b_ : def; }
  double as_number(double def = 0) const { return type_ == Type::Number ? n_ : def; }
  int as_int(int def = 0) const { return type_ == Type::Number ? int(n_) : def; }
  const std::string& as_string() const;

  // Arreglos.
  size_t size() const;
  const Json& operator[](size_t i) const;
  void push_back(Json v);
  const Array& items() const;

  // Objetos. operator[] con clave crea la entrada (convierte un null en objeto).
  Json& operator[](const std::string& key);
  const Json& get(const std::string& key) const;  // null si no existe
  bool has(const std::string& key) const;
  const Object& members() const;

  std::string dump() const;
  static bool parse(const std::string& text, Json& out, std::string& error);

 private:
  void dump_to(std::string& out) const;

  Type type_ = Type::Null;
  bool b_ = false;
  double n_ = 0;
  std::string s_;
  std::shared_ptr<Array> a_;
  std::shared_ptr<Object> o_;
};

}  // namespace dspaes::util
