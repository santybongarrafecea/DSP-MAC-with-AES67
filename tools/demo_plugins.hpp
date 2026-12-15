// Plugins de demostración para probar la UI sin Waves ni consola: simulan uso de DSP
// (esperando activamente) y latencia (con un retardo real).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "host/processor.hpp"
#include "mixer/catalog.hpp"

namespace dspaes::demo {

std::vector<mixer::CatalogEntry> demo_catalog();
// nullptr si el id no es de demo.
std::unique_ptr<host::Processor> create_demo(const std::string& id);

}  // namespace dspaes::demo
