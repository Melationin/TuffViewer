#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>

namespace tuff::vkc {

// Receives raw file bytes in order, only on the synchronous reader thread.
struct SourceObserver {
  virtual void consume(const uint8_t* bytes, size_t count) noexcept = 0;
  virtual ~SourceObserver() = default;
};

// The loader is the sole writer. Values are weighted milestones, not an ETA.
// CLI rendering and Explorer thumbnail jobs leave the sink disconnected.
struct LoadProgress {
  enum Stage : int {
    Resources=2, Decode=8, FinishDecode=38, Merge=41, Atlas=47,
    Entities=52, Signs=61, Bounds=64, Device=66, Textures=70, Voxels=73,
    Lighting=78, Graphics=81, Pipeline=84, SinglePipeline=91,
    Ready=100
  };
  std::atomic<int>* percent = nullptr;
  SourceObserver* input = nullptr;

  void set(int value) const {
    if (percent && value > percent->load(std::memory_order_relaxed))
      percent->store(value, std::memory_order_relaxed);
  }
  void fraction(Stage start, Stage end, double done) const {
    set(start + std::clamp(int((end-start)*done), 0, end-start-1));
  }
};

} // namespace tuff::vkc
