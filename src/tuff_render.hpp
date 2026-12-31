#pragma once

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include "cpu_snapshot.hpp"
#include "scene.hpp"

namespace tuff::render {

struct Quality {
#ifdef TUFF_NO_OIDN
  static constexpr bool hasOidn = false;
#else
  static constexpr bool hasOidn = true;
#endif
  enum { Sky, Black, Transparent, Custom };
  int background = Sky;
  float color[3] = {.55f,.64f,.75f};
  int motionPercent = 60;
  int stillPercent = 100;
  int samples = 64;
  int cpuAA = 0;
  bool motionAA = false;
  bool filterGlass = true;
  bool volumetricTranslucent = false;
  float mediumTransmissionPercent = 98.f;
  bool shadows = false;
  bool rayTracing = false;
  bool hardwareRT = false;
  bool ggxVndf = false;
  bool areaMis = false;
  bool owenSobol = true;
  bool adaptivePathBatch = true, adaptiveDdaBatch = true;
  bool denoise = hasOidn;
  float denoiseStrength = .85f;
  int pathMotionPercent = 50, pathStillPercent = 100;
  float pathTime = .25f;
  int maxBounces = 4;
  float exposure = 1.f;
  int bounceRange = 96;
  float bounceStrength = 1.f;
  bool entities = true;
  bool signs = true;
  float timeOfDay = .25f;

  void apply(tuff::vkc::HeadlessSnapshotConfig& frame) const {
    frame.showEntities = entities;
    frame.showSigns = signs;
    frame.filterGlass = !rayTracing && filterGlass;
    frame.volumetricTranslucent = !rayTracing && volumetricTranslucent;
    frame.mediumTransmission = mediumTransmissionPercent / 100.f;
    frame.enableSunShadow = !rayTracing && shadows;
    frame.rayTracing = rayTracing;
    frame.hardwareRT = rayTracing && hardwareRT;
    frame.ggxVndf = rayTracing && ggxVndf;
    frame.areaMis = rayTracing && areaMis;
    frame.owenSobol = rayTracing && owenSobol;
    frame.denoiseStrength = hasOidn && rayTracing && denoise ? denoiseStrength : 0.f;
    frame.maxBounces = maxBounces;
    frame.exposure = exposure;
    frame.bounceRange = bounceRange;
    frame.bounceStrength = bounceStrength;
    frame.timeOfDay = rayTracing ? pathTime : timeOfDay;
    frame.overrideSky = background != Sky;
    frame.backgroundRgba = background == Transparent ? 0u : 0xff000000u;
    if (background == Custom) {
      for (int i=0; i<3; ++i)
        frame.backgroundRgba |= uint32_t(std::round(std::clamp(color[i],0.f,1.f)*255)) << (8*i);
    }
  }
};

struct DeviceLost : std::runtime_error {
  using std::runtime_error::runtime_error;
};

[[noreturn]] inline void renderFailure(const std::string& reason) {
  if (reason.find("VK_ERROR_DEVICE_LOST") != std::string::npos) throw DeviceLost(reason);
  throw std::runtime_error(reason);
}

struct ExportProgress {
  std::atomic<bool> cancel{false};
  std::atomic<float> fraction{0.f};
};

// Owns one prepared scene. Preview, export and batch views use the same
// camera/configuration contract. A caller serializes access per renderer.
struct Renderer {
  dda::RenderOptions source;
  std::string filename;
  dda::SceneBounds bounds{};
  dda::RenderResult info;
  tuff::vkc::GpuRaymarch gpu;
  tuff::vkc::HeadlessSnapshotStats stats;
  tuff::vkc::HeadlessSnapshotConfig cfg;
  bool fallback = false, entityRasterFallback = false, groupedDisplays = false;
  uint32_t entityCount = 0, signCount = 0;

  explicit Renderer(const dda::RenderOptions&, bool recovering = false, bool profile = false,
                    vkc::LoadProgress progress = {}, bool allowPaths = true, bool hardwarePaths = false);
  bool prepareRayTracing(std::string& error, bool hardware);
  bool onCpu() const { return source.backend == dda::Backend::Cpu; }
  bool drawFrame(const vkc::HeadlessSnapshotConfig&, const vkc::SnapshotView&,
                 vkc::HeadlessSnapshotStats&, std::string&, const uint8_t** pixels,
                 std::vector<uint8_t>* capture = nullptr);
  bool exportPng(vkc::HeadlessSnapshotConfig frame, const vkc::SnapshotView& view, int pathSamples,
                 const std::filesystem::path& output, ExportProgress& progress);
  double cpuMs = 0;
  unsigned cpuThreads = 0;

 private:
  std::filesystem::file_time_type inputTime{};
  std::unique_ptr<dda::Scene> cpu;
  std::unique_ptr<vkc::CpuSceneCache> cache;
  std::vector<uint8_t> rgba;
  std::array<uint8_t,16*16*4> lightmap;
};

} // namespace tuff::render
