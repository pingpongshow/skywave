// Guard against samples that are not audio: NaN, infinity, or a value so
// large that its power overflows. One of them inside a running sum or a
// FIR history turns everything after it into NaN.
#pragma once

#include <cmath>
#include <complex>
#include <span>
#include <vector>

namespace skw {

// Full scale is 1.0; the limit only has to keep float energies finite.
inline constexpr float kMaxSampleAbs = 1e6f;

// False for NaN too (every comparison with it is false).
inline bool saneSample(float v) { return std::fabs(v) <= kMaxSampleAbs; }
inline bool saneSample(const std::complex<float>& v) {
  return saneSample(v.real()) && saneSample(v.imag());
}

// If `in` holds an insane sample, fills `out` with a copy in which such
// samples are zero and returns true; otherwise leaves `out` alone.
template <typename T>
bool sanitizeSamples(std::span<const T> in, std::vector<T>& out) {
  bool bad = false;
  for (const T& v : in) bad |= !saneSample(v);
  if (!bad) return false;
  out.assign(in.begin(), in.end());
  for (T& v : out) {
    if (!saneSample(v)) v = T{};
  }
  return true;
}

}  // namespace skw
