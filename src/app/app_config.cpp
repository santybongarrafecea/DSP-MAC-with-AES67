#include "app/app_config.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace dspaes::app {

using util::Json;

Json AppConfig::to_json() const {
  Json j = Json::object();
  j["audio"] = audio;
  j["device"] = device;
  j["device_name"] = device_name;
  j["sample_rate"] = sample_rate;
  j["buffer"] = buffer;
  j["iface"] = iface;
  Json r = Json::array();
  for (const auto& s : rx) r.push_back(Json(s));
  j["rx"] = r;
  j["tx_name"] = tx_name;
  j["tx_flows"] = tx_flows;
  j["link_ms"] = link_ms;
  j["midi_input"] = midi_input;
  j["http_port"] = http_port;
  return j;
}

AppConfig AppConfig::from_json(const Json& j) {
  AppConfig c;
  auto str = [&](const char* k, std::string& v) {
    if (j.has(k) && j.get(k).is_string()) v = j.get(k).as_string();
  };
  str("audio", c.audio);
  if (c.audio != "coreaudio" && c.audio != "aes67" && c.audio != "demo") c.audio = "coreaudio";
  str("device", c.device);
  str("device_name", c.device_name);
  c.sample_rate = j.get("sample_rate").as_number(c.sample_rate);
  c.buffer = j.get("buffer").as_int(c.buffer);
  if (c.buffer < 16 || c.buffer > 4096) c.buffer = 64;
  str("iface", c.iface);
  if (j.get("rx").is_array()) {
    for (const auto& s : j.get("rx").items())
      if (s.is_string() && !s.as_string().empty()) c.rx.push_back(s.as_string());
  }
  str("tx_name", c.tx_name);
  c.tx_flows = j.get("tx_flows").as_int(c.tx_flows);
  if (c.tx_flows < 1 || c.tx_flows > 8) c.tx_flows = 2;
  c.link_ms = j.get("link_ms").as_number(c.link_ms);
  str("midi_input", c.midi_input);
  c.http_port = j.get("http_port").as_int(c.http_port);
  if (c.http_port <= 0 || c.http_port > 65535) c.http_port = 8080;
  return c;
}

bool AppConfig::load(const std::string& path, std::string& error) {
  std::ifstream f(path);
  if (!f) {
    error = "no existe " + path;
    return false;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  Json j;
  if (!Json::parse(ss.str(), j, error)) return false;
  *this = from_json(j);
  return true;
}

namespace {
void mkdirs(const std::string& dir) {
  for (size_t i = 1; i <= dir.size(); ++i) {
    if (i == dir.size() || dir[i] == '/') ::mkdir(dir.substr(0, i).c_str(), 0755);
  }
}
}  // namespace

bool AppConfig::save(const std::string& path, std::string& error) const {
  const auto slash = path.find_last_of('/');
  if (slash != std::string::npos) mkdirs(path.substr(0, slash));
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp);
    if (!f) {
      error = "no puedo escribir " + path;
      return false;
    }
    f << to_json().dump() << "\n";
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    error = "no puedo escribir " + path;
    return false;
  }
  return true;
}

std::string support_dir() {
  const char* home = std::getenv("HOME");
  const std::string h = home ? home : ".";
#ifdef __APPLE__
  return h + "/Library/Application Support/DSP AES67";
#else
  return h + "/.config/dsp-aes67";
#endif
}

std::string default_config_path() { return support_dir() + "/config.json"; }
std::string default_state_path() { return support_dir() + "/mixer.json"; }

}  // namespace dspaes::app
