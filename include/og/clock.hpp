#pragma once
// Timing primitives. The hot path stamps TSC ticks (a few ns each); they are
// converted to nanoseconds only when reporting.
#include <cstdint>
#include <ctime>
#include <x86intrin.h>

namespace og {

inline uint64_t rdtsc() noexcept {
  unsigned aux;
  return __rdtscp(&aux);
}

inline uint64_t mono_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

inline uint64_t wall_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

// Converts TSC ticks to nanoseconds, calibrated once against CLOCK_MONOTONIC.
struct TscClock {
  double ns_per_tick = 1.0;

  static TscClock calibrate(uint64_t window_ns = 100'000'000) noexcept {
    uint64_t t0 = mono_ns(), c0 = rdtsc();
    while (mono_ns() - t0 < window_ns) {
    }
    uint64_t t1 = mono_ns(), c1 = rdtsc();
    return TscClock{double(t1 - t0) / double(c1 - c0)};
  }

  double to_ns(uint64_t ticks) const noexcept { return double(ticks) * ns_per_tick; }
};

}  // namespace og
