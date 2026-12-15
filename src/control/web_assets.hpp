// Archivos de la UI web incluidos en el ejecutable (los genera cmake/embed.cmake).
#pragma once

#include <string>
#include <vector>

namespace dspaes::control {

struct WebAsset {
  std::string path;          // "/index.html"
  std::string content_type;
  std::string body;
};

std::vector<WebAsset> web_assets();

}  // namespace dspaes::control
