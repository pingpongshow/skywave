// Gaussian noise for the tests that is the same on every platform.
// std::normal_distribution may turn the same generator into different
// numbers with each standard library, so a test tuned on one of them met
// other noise elsewhere.
#pragma once
#include <cmath>
#include <random>

namespace skytest {

class Normal {
 public:
  Normal(double mean, double stddev) : mean_(mean), std_(stddev) {}
  double operator()(std::mt19937& rng) {
    if (have_) {
      have_ = false;
      return mean_ + std_ * spare_;
    }
    const double u1 = (double(rng()) + 0.5) / 4294967296.0;
    const double u2 = (double(rng()) + 0.5) / 4294967296.0;
    const double r = std::sqrt(-2.0 * std::log(u1));
    spare_ = r * std::sin(2.0 * M_PI * u2);
    have_ = true;
    return mean_ + std_ * r * std::cos(2.0 * M_PI * u2);
  }

 private:
  double mean_, std_, spare_ = 0.0;
  bool have_ = false;
};

}  // namespace skytest
