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

struct ExportProgress {
  std::atomic<bool> cancel{false};
  std::atomic<float> fraction{0.f};
};

// The worker owns the projection's GPU until it finishes. The UI continues
// presenting its last D3D texture, then invalidates the still-frame history.
inline bool exportPng(Projection& projection, const Camera& camera, const Quality& quality,
                      const ExportOptions& options, const std::filesystem::path& output,
                      ExportProgress& progress) {
  using namespace tuff::vkc;
  if (!options.valid()) throw std::runtime_error("宽高必须在 1 到 65536 之间");
  if (_wcsicmp(output.extension().c_str(),L".png"))
    throw std::runtime_error("请使用 .png 扩展名");
  auto temp = output;
  temp += L".part-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("无法创建文件，请检查目录和写入权限");
  CloseHandle(file);
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { if (!path.empty()) DeleteFileW(path.c_str()); }
  } cleanup{temp};

  StreamingImageWriter writer;
  const uint32_t w = options.width, h = options.height;
  if (!writer.begin(temp,w,h)) throw std::runtime_error("无法初始化 PNG 编码器");
  HeadlessSnapshotConfig frame;
  quality.apply(frame);
  frame.smallerSubmissions = projection.cfg.smallerSubmissions;
  const uint32_t samples = quality.rayTracing ? std::clamp(options.pathSamples,1,4096) : 1;
  frame.ssaa = quality.rayTracing ? (samples%4==0 ? 2u : 1u) : 1u << options.aa;
  const uint32_t step = quality.rayTracing ? frame.ssaa*frame.ssaa : 1;
  frame.canvasWidth = w;
  frame.canvasHeight = h;
  const auto view = camera.view(projection.bounds);
  HeadlessSnapshotStats stats;
  frame.width = w;
  frame.height = h;
  frame.cancel = &progress.cancel;
  const float filter = frame.denoiseStrength;
  const uint8_t* rgba = nullptr;
  std::string error;
  for (uint32_t pass = 0; pass < samples; pass += step) {
    if (progress.cancel) return false;
    frame.historySamples = pass;
    frame.accumulateOnly = pass + step < samples;
    frame.denoiseStrength = frame.accumulateOnly ? 0.f : filter;
    if (!projection.gpu.draw(frame, view, stats, error, &rgba)) {
      if (progress.cancel && error.empty()) return false;
      renderFailure(error);
    }
    progress.fraction = .9f * float(pass + step) / samples;
  }
  if (progress.cancel) return false;
  if (!writer.writeBandRgba(rgba, h))
    throw std::runtime_error("PNG 写入失败，请检查磁盘空间");
  if (!writer.finish()) throw std::runtime_error("PNG 编码失败");
  if (progress.cancel) return false;
  if (!MoveFileExW(temp.c_str(),output.c_str(),MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    throw std::runtime_error("无法保存 PNG，请检查文件是否被占用");
  cleanup.path.clear();
  progress.fraction = 1.f;
  return true;
}

} // namespace viewer
