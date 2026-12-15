#include <cmath>
#include <random>

#include "check.hpp"
#include "ptp/servo.hpp"

using namespace dspaes::ptp;

int main() {
  std::mt19937 rng(1234);
  std::normal_distribution<double> jitter(0.0, 20000.0);  // 20 us de jitter por software

  const int64_t base = 1765800000000000000LL;  // offset enorme: reloj local arbitrario
  const double drift = 12.5e-6;                // 12.5 ppm
  const int64_t period = 125000000;            // Sync a 8 Hz
  auto truth = [&](int64_t t) { return base + static_cast<int64_t>(drift * double(t)); };

  Servo servo;
  int outliers_injected = 0;
  for (int k = 0; k < 8 * 60; ++k) {
    const int64_t t = 1000000000LL + k * period;
    double noise = jitter(rng);
    if (k > 40 && k % 37 == 0) {  // picos de 2 ms (scheduler, Wi-Fi, etc.)
      noise += 2e6;
      ++outliers_injected;
    }
    servo.sample(t, truth(t) + static_cast<int64_t>(noise));
  }
  CHECK(servo.locked());
  CHECK(std::fabs(servo.rate_ppm() - 12.5) < 0.5);
  CHECK(servo.outliers_total() >= static_cast<uint64_t>(outliers_injected) - 1);
  const int64_t t_end = 1000000000LL + 8 * 60 * period;
  const double err = double(servo.offset_at(t_end) - truth(t_end));
  std::printf("error de predicción: %.1f us, deriva %.3f ppm, sigma %.1f us\n", err / 1e3,
              servo.rate_ppm(), servo.sigma_ns() / 1e3);
  CHECK(std::fabs(err) < 15000.0);
  CHECK(servo.sigma_ns() < 40000.0);

  // Salto real del reloj del master: 5 ms. El servo tiene que reiniciarse y reenganchar.
  bool saw_reset = false;
  for (int k = 0; k < 8 * 20; ++k) {
    const int64_t t = t_end + k * period;
    const auto r = servo.sample(t, truth(t) + 5000000 + static_cast<int64_t>(jitter(rng)));
    saw_reset |= (r == Servo::Result::Reset);
  }
  CHECK(saw_reset);
  const int64_t t2 = t_end + 8 * 20 * period;
  CHECK(std::fabs(double(servo.offset_at(t2) - (truth(t2) + 5000000))) < 20000.0);
  CHECK(servo.locked());
  TEST_MAIN_END();
}
