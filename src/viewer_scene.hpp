#pragma once

#include <stdexcept>
#include <future>
#include <utility>
#include "viewer_camera.hpp"
#include "tuff_render.hpp"
#include "thumbnail.hpp"

namespace viewer {

using tuff::render::Quality;
using tuff::render::DeviceLost;
using tuff::render::renderFailure;

struct Projection : tuff::render::Renderer {
  using Renderer::Renderer;
  double gpuMs = 0;
  int passCount = 0;
  int retryBatchAt = 4;
  void fitVisible(Camera& camera, double aspect, const Quality& quality) {
    tuff::vkc::HeadlessSnapshotConfig probe;
    probe.shaderDir = cfg.shaderDir;
    probe.smallerSubmissions = cfg.smallerSubmissions;
    probe.ssaa = 1;
    probe.overrideSky = true;
    probe.backgroundRgba = 0;
    probe.showEntities = quality.entities;
    probe.showSigns = quality.signs;
    probe.filterGlass = quality.filterGlass;
    probe.volumetricTranslucent = !quality.rayTracing && quality.volumetricTranslucent;
    probe.mediumTransmission = quality.mediumTransmissionPercent / 100.f;
    tuff::vkc::HeadlessSnapshotStats measure;
    camera.fitVisible(bounds, aspect, [&](const auto& view, int w, int h) {
      probe.width = w;
      probe.height = h;
      const uint8_t* pixels = nullptr;
      std::string error;
      if (!drawFrame(probe, view, measure, error, &pixels)) renderFailure(error);
      return pixels;
    });
  }

  // Upload and presentation can be separated by a failed swap-chain present.
  std::unique_ptr<thumb::OpenKey> thumbnail;
  std::vector<uint8_t> firstFrame;
  unsigned firstW=0, firstH=0;
  bool previewUploaded=false;

  std::vector<uint8_t>* captureTarget() {
    if (!thumbnail || !firstFrame.empty() || cfg.rayTracing) return nullptr;
    firstW=cfg.width;
    firstH=cfg.height;
    return &firstFrame;
  }

  const uint8_t* draw(const Camera& camera, int width, int height, bool moving,
                      const Quality& quality = {}, bool accumulate = false) {
    const double scale = std::min({1.0, 1920.0 / width, 1080.0 / height}) *
                         (quality.rayTracing ? (moving ? quality.pathMotionPercent : quality.pathStillPercent)
                                             : (moving ? quality.motionPercent : quality.stillPercent)) * .01;
    cfg.width = std::max(1u, unsigned(std::round(width * scale)));
    cfg.height = std::max(1u, unsigned(std::round(height * scale)));
    // CPU DDA resolves a still frame in a single pass.
    if (onCpu()) {
      quality.apply(cfg);
      cfg.ssaa = moving ? (quality.motionAA ? 2u : 1u) : 1u << quality.cpuAA;
      cfg.historySamples = 0;
      const uint8_t* pixels = nullptr;
      std::string error;
      const auto start = cpuMs;
      if (!drawFrame(cfg,camera.view(bounds),stats,error,&pixels,captureTarget())) renderFailure(error);
      gpuMs = cpuMs-start;
      passCount = moving ? 0 : quality.samples;
      return pixels;
    }
    const uint32_t lastStep = cfg.ssaa*cfg.ssaa;
    cfg.ssaa = (moving && !quality.rayTracing && quality.motionAA) ? 2 : 1;
    if (cfg.showEntities != quality.entities || cfg.showSigns != quality.signs) accumulate = false;
    if (!quality.rayTracing && (cfg.volumetricTranslucent != quality.volumetricTranslucent ||
        (quality.volumetricTranslucent && cfg.mediumTransmission != quality.mediumTransmissionPercent / 100.f)))
      accumulate = false;
    if (cfg.rayTracing != quality.rayTracing ||
        (quality.rayTracing && (cfg.hardwareRT != quality.hardwareRT || cfg.ggxVndf != quality.ggxVndf || cfg.areaMis != quality.areaMis ||
                                cfg.owenSobol != quality.owenSobol ||
                                int(cfg.maxBounces) != quality.maxBounces || cfg.exposure != quality.exposure ||
                                int(cfg.bounceRange) != quality.bounceRange ||
                                cfg.bounceStrength != quality.bounceStrength))) accumulate = false;
    quality.apply(cfg);
    if (!accumulate || moving) {
      passCount = 0;
      retryBatchAt = 4;
    }
    // Prime the centre ray and measure single-sample frames before batching.
    // Slow scenes and device-recovery mode keep the smaller workload.
    const bool batch = quality.rayTracing ? quality.adaptivePathBatch :
        quality.adaptiveDdaBatch && passCount+4<=quality.samples;
    if (batch && !cfg.smallerSubmissions &&
        passCount >= retryBatchAt && gpuMs > 0.) {
      if (gpuMs <= (lastStep == 4 ? 22. : 5.)) cfg.ssaa = 2;
      else if (lastStep == 4) retryBatchAt = passCount + 16;
    }
    cfg.historySamples = passCount;
    // A centered first sample, then a low-discrepancy subpixel sequence.
    cfg.jitterX = std::remainder(float(passCount) * .754877666f, 1.f);
    cfg.jitterY = std::remainder(float(passCount) * .569840296f, 1.f);
    const uint8_t* pixels = nullptr;
    std::string error;
    const double before = stats.totalGpuRenderMs;
    if (!drawFrame(cfg, camera.view(bounds), stats, error, &pixels,captureTarget()))
      renderFailure(error);
    gpuMs = stats.totalGpuRenderMs - before;
    // Motion AA is resolved in a single, non-progressive frame.
    passCount += (quality.rayTracing || cfg.historySamples) ? int(cfg.ssaa*cfg.ssaa) : 1;
    return pixels;
  }
};

// A device reset invalidates all allocations on the device. Rebuild from the
// source while the old projection metadata and independent preview stay visible.
struct ProjectionSession {
  std::unique_ptr<Projection> scene;
  // Destroy the future (and join the load worker) before its progress sink.
  std::atomic<int> loadPercent{0};
  std::future<std::unique_ptr<Projection>> pending;
  bool restoring = false;
  bool paused = false;
  bool retried = false;

  std::vector<std::future<void>> thumbnails;
  bool afterPresent() {
    if (!scene || !scene->previewUploaded || !scene->thumbnail || scene->firstFrame.empty()) return false;
    try {
      std::erase_if(thumbnails,[](auto& job) {
        return job.wait_for(std::chrono::seconds(0))==std::future_status::ready;
      });
      thumbnails.emplace_back(std::async(std::launch::async,
          [key=std::move(scene->thumbnail),pixels=std::move(scene->firstFrame),
           w=scene->firstW,h=scene->firstH]() mutable {
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        const auto hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        try { key->saveFrame(std::move(pixels),w,h); }
        catch (...) { OutputDebugStringA("Thumbnail cache write failed"); }
        if (SUCCEEDED(hr)) CoUninitialize();
      }));
      return true;
    } catch (...) { return false; }
  }

  void startLoad(dda::RenderOptions options, bool restore = false, bool hardwarePaths = false) {
    using tuff::vkc::LoadProgress;
    loadPercent.store(0, std::memory_order_relaxed);
    auto next = std::async(std::launch::async, [options=std::move(options),restore,hardwarePaths,
                                               progress=LoadProgress{&loadPercent}]() mutable {
      std::unique_ptr<thumb::OpenKey> key;
      try {
        key=std::make_unique<thumb::OpenKey>(options.schematicPath,options.clientJarPath);
        progress.input=key.get();
      } catch (...) { /* Thumbnail capture is optional. */ }
      auto result = std::make_unique<Projection>(options,restore,false,progress,true,hardwarePaths);
      result->thumbnail=std::move(key);
      progress.set(LoadProgress::Ready);
      return result;
    });
    restoring = restore;
    pending = std::move(next);
  }

  void finishLoad() {
    auto next = pending.get();
    // Keep the outstanding request across device recovery or a backend switch.
    const bool same=scene && next->source.schematicPath==scene->source.schematicPath &&
                    next->source.clientJarPath==scene->source.clientJarPath;
    if (same && !scene->thumbnail && (restoring || next->source.backend!=scene->source.backend ||
        next->source.rasterDisplays!=scene->source.rasterDisplays ||
        next->source.entityHardwareRT!=scene->source.entityHardwareRT)) next->thumbnail.reset();
    scene = std::move(next);
    retried = restoring;
    paused = false;
  }

  // One automatic attempt per opened projection. Never loop on a bad device.
  bool recover(bool manual = false) {
    if (!scene || pending.valid()) return false;
    paused = true;
    scene->gpu.release();
    if (retried && !manual) return false;
    retried = true;
    startLoad(scene->source,true);
    return true;
  }
};

} // namespace viewer
