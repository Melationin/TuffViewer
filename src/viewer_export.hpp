#pragma once
#include <windows.h>
#include <atomic>
#include "viewer_scene.hpp"

namespace viewer {

struct ExportOptions {
  int width = 3840;
  int height = 2160;
  int aa = 1; // 0 = single sample, 1 = 2x2, 2 = 4x4

  int pathSamples = 16;

  bool valid() const {
    return width > 0 && height > 0 && width <= 65536 && height <= 65536 && aa >= 0 && aa <= 2;
  }
};

using tuff::render::ExportProgress;

// The worker owns the projection's renderer until it finishes. The UI continues
// presenting its last D3D texture, then invalidates the still-frame history.
inline bool exportPng(Projection& projection, const Camera& camera, const Quality& quality,
                      const ExportOptions& options, const std::filesystem::path& output,
                      ExportProgress& progress) {
  using namespace tuff::vkc;
  if (!options.valid()) throw std::runtime_error("宽高必须在 1 到 65536 之间");
  HeadlessSnapshotConfig frame;
  quality.apply(frame);
  frame.width = options.width;
  frame.height = options.height;
  frame.ssaa = 1u << options.aa;
  return projection.exportPng(frame,camera.view(projection.bounds),options.pathSamples,output,progress);
}

} // namespace viewer
