#include "demo_plugins.hpp"

#include <chrono>

#include "host/builtin.hpp"

namespace dspaes::demo {

namespace {
struct Spec {
  const char* id;
  const char* name;
  double us;      // microsegundos de "trabajo" por bloque de 1 ms
  uint32_t lat;   // muestras
};
const Spec kSpecs[] = {
    {"demo:eq", "Demo EQ", 6, 0},
    {"demo:comp", "Demo Compresor", 12, 0},
    {"demo:deesser", "Demo De-esser", 10, 0},
    {"demo:multiband", "Demo Multibanda Dinámico", 35, 64},
    {"demo:linear", "Demo EQ de Fase Lineal", 45, 1024},
    {"demo:reverb", "Demo Reverb", 80, 0},
    {"demo:limiter", "Demo Limitador con Anticipación", 25, 48},
};

class DemoProcessor : public host::Processor {
 public:
  DemoProcessor(std::string name, double us, uint32_t lat) : name_(std::move(name)), us_(us), delay_(lat) {}
  std::string name() const override { return name_; }
  bool prepare(double rate, uint32_t max_frames, int ch, std::string& e) override {
    return delay_.prepare(rate, max_frames, ch, e);
  }
  void process(float* const* io, int ch, uint32_t n) override {
    const auto end = std::chrono::steady_clock::now() +
                     std::chrono::nanoseconds(int64_t(us_ * 1000.0 * n / 48.0));
    while (std::chrono::steady_clock::now() < end) {
    }
    delay_.process(io, ch, n);
  }
  uint32_t latency_samples() const override { return delay_.latency_samples(); }

 private:
  std::string name_;
  double us_;
  host::DelayProcessor delay_;
};
}  // namespace

std::vector<mixer::CatalogEntry> demo_catalog() {
  std::vector<mixer::CatalogEntry> out;
  for (const auto& s : kSpecs) out.push_back({s.id, s.name, "Demo", {}});
  return out;
}

std::unique_ptr<host::Processor> create_demo(const std::string& id) {
  for (const auto& s : kSpecs) {
    if (id == s.id) return std::make_unique<DemoProcessor>(s.name, s.us, s.lat);
  }
  return nullptr;
}

}  // namespace dspaes::demo
