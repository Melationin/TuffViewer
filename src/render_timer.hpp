#pragma once

#include <chrono>

namespace tuff::render {

// Only sample sequential stage boundaries, never the per-voxel hot paths.
class StageClock {
  using Clock = std::chrono::steady_clock;
  Clock::time_point last = Clock::now();

 public:
  double lap() {
    const auto now = Clock::now();
    const double ms = std::chrono::duration<double,std::milli>(now-last).count();
    last = now;
    return ms;
  }
};

} // namespace tuff::render
