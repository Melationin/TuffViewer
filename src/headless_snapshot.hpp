#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <limits>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "assets.hpp"

namespace dda { struct RenderTimings; }
#include "load_progress.hpp"
#include "entity_types.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {


struct SnapshotView {
  CameraPose camera{};
  float fovDeg = 55.0f;
  float renderDistanceBlocks = 2048.0f;
  bool orthographic = false;
  float orthoHalfHeight = 256.0f;
  std::filesystem::path outputPath;
  std::string label;
};

struct DdaGroup {
#define FIELD(name) uint32_t name;
#include "../shaders/dda_fields.inc"
#undef FIELD
};

struct HeadlessSnapshotConfig {
  uint32_t width = 3840;
  uint32_t height = 2160;
  uint32_t ssaa = 2; // 1, 2 (2x2 RGSS), or 4 (4x4 stratified)
  float timeOfDay = 0.25f;
  bool enableSunShadow = false;
  bool allowPathTracing = false;
  bool rayTracing = false;
  bool hardwareRT = false;
  bool accumulateOnly = false; // PT: update GPU history without presenting or returning RGBA
  bool countPathRays=false; // smoke test only, replaces RGBA output
  uint32_t benchmarkPathBudget = 0; // compare both pipelines with identical submission boundaries
  bool ggxVndf = false;
  bool areaMis = false;
  bool owenSobol = false;
  float denoiseStrength = 0.f; // display filter only, excluded from the history key
  uint32_t maxBounces = 4;
  float exposure = 1.f;
  uint32_t bounceRange = 8;
  float bounceStrength = 0.75f;
  bool volumetricTranslucent = false;
  float mediumTransmission = .98f; // Interior transmittance per block, excluding the surface.
  float mediumAbsorption() const {
    // exp(-sigma * distance) = transmission ^ distance. Only integrate positive distances.
    if (mediumTransmission <= 0.f) return std::numeric_limits<float>::infinity();
    return mediumTransmission < 1.f ? -std::log(mediumTransmission) : 0.f;
  }
  // Optional tile in a larger image. A zero canvas size uses the current frame.
  uint32_t canvasWidth = 0, canvasHeight = 0, tileX = 0, tileY = 0;
  bool overrideSky = false;
  uint32_t backgroundRgba = 0xff000000u;
  bool filterGlass = false;
  bool showEntities = true, showSigns = true;
  // A viewer pass reuses the previous output only for an unchanged view.
  bool smallerSubmissions = false;
  const std::atomic<bool>* cancel = nullptr; // checked between completed submissions
  uint32_t historySamples = 0;
  float jitterX = 0, jitterY = 0;
  SliceConfig slice{};
  std::filesystem::path shaderDir;
  // Opt in at upload. Only draws with a destination use the instrumented shader.
  bool profileStages = false;
  std::vector<DdaGroup>* profileGroups = nullptr;
};

struct HeadlessSnapshotStats {
  std::string gpuName;
  double uploadMs = 0.0;
  double totalGpuRenderMs = 0.0;
  // Per-frame workload, including all separately fenced submissions.
  bool rayQueryAvailable=false;
  bool entityHardwareRT=false;
  uint32_t displayRayGroups=0; // Groups actually queried by the selected pipeline.
  double rtMeshMs=0, rtBuildMs=0, rtResident=0, rtPeak=0;
  uint64_t rtTriangles=0;
  double oidnMs = 0;
  std::string oidnBackend;
  double peakSubmitMs = 0.0;
  double ddaMs = 0, graphicsMs = 0, readbackMs = 0;
  bool shaderClock = false;
  uint32_t computeSubmits = 0, entitySubmits = 0;
  uint64_t entityTriangles = 0;
  uint32_t entityBvhInstances = 0;
  bool reusedEntities = false;
  double totalSaveMs = 0.0;
  double vramUsedMB = 0.0;
  std::array<uint8_t, 8> adapterLuid{};
  bool hasAdapterLuid = false;
};

// Keeps the uploaded world, pipeline and mapped staging buffer across frames.
class GpuRaymarch {
 public:
  GpuRaymarch();
  ~GpuRaymarch();
  // Only a cold device needs a worker. The future owns no scene data.
  static std::future<std::string> startDevice(bool profiling, bool requestRT);
  void release();
  bool rayQueryEnabled() const;
  void swap(GpuRaymarch& other) noexcept { impl_.swap(other.impl_); }
  bool lightGridReady() const;
  bool rayTracingReady(bool hardware=false) const;
  // May be called by a worker while this renderer is otherwise idle.
  bool prepareRayTracing(std::string& error,bool hardware=false);
  bool upload(const AssetPack& assets, RaymarchWorldData& world,
              const std::array<uint8_t, 16 * 16 * 4>& lightmap,
              const HeadlessSnapshotConfig& capacity, HeadlessSnapshotStats& stats,
              std::string& error, EntityRenderScene* details = nullptr, LoadProgress progress = {},
              dda::RenderTimings* timings = nullptr);
  // Pass pixels for a complete frame. RGBA remains valid until the next draw.
  bool draw(const HeadlessSnapshotConfig& cfg, const SnapshotView& view,
            HeadlessSnapshotStats& stats, std::string& error, const uint8_t** pixels,
            const HeadlessSnapshotConfig* presentation = nullptr,
            std::vector<uint8_t>* capture = nullptr);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace tuff::vkc
