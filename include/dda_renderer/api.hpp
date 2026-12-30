#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace dda {

enum class Backend : uint8_t {
  Gpu = 0, // Headless Vulkan 1.3 Compute DDA (full-frame output, subject to device limits)
  Cpu = 1, // Pure-CPU multi-threaded DDA (zero Vulkan / zero GPU / 0 MB VRAM)
};

struct CameraOverride {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  float yawRad = 0.78539816f;
  float pitchRad = -0.47996554f;
};

struct RenderOptions {
  std::filesystem::path schematicPath;      // .litematic / .schem / .nbt
  std::filesystem::path clientJarPath;      // Client JAR, or empty to use the Viewer material search order
  std::filesystem::path outputPath;         // Single PNG output path (optional if fourCornersPrefix set)
  std::filesystem::path fourCornersPrefix;  // Prefix for _NE/_NW/_SW/_SE.png (optional)
  std::filesystem::path shaderDir;          // Optional override for raymarch_parallel.comp.spv directory

  bool rasterDisplays = true; // Rasterize entities, including block displays. False selects BVH.
  bool entityHardwareRT = false; // Request Vulkan Ray Query for BVH entities only.
  Backend backend = Backend::Gpu;
  uint32_t width = 3840;
  uint32_t height = 2160;
  uint32_t ssaa = 2;                        // 1, 2 (2x2 RGSS), or 4 (4x4)
  float fovDeg = 28.0f;                     // Vertical FOV in degrees (1..140)
  float pitchDeg = -27.5f;                  // Camera pitch in degrees (-85..85)
  float yawDeg = 45.0f;                     // Single-view azimuth in degrees (default 45 = NE)
  bool orthographic = false;                // Parallel projection (zero perspective distortion)
  bool sunShadow = false;                   // Ray-traced sun shadow
  bool volumetricTranslucent = false;       // Beer-Lambert homogeneous medium vs vanilla surface
  bool sliceEnabled = false;
  int32_t sliceMinY = -64;
  int32_t sliceMaxY = 384;
  float timeOfDay = 0.25f;                  // 0.25 = bright noon
  size_t memoryLimitMB = 4096;              // Soft/hard process RAM budget in MB (default 4 GB; 0 = unlimited)
  std::optional<CameraOverride> cameraOverride;
  bool showEntities = true;
  bool showSigns = true;
  bool transparent = false;
  uint32_t pathSamples = 0; // 0 selects DDA. GPU path tracing accepts 1..4096.
  bool denoise = true;
  bool timings = false; // Collect a stage breakdown using the regular render pipelines.
};

struct RenderTimings {
  // Disjoint wall times. GPU timestamps below are nested in drawMs.
  double materialsMs=0, atlasMs=0, detailsMs=0, boundsMs=0;
  double cpuSetupMs=0, deviceMs=0, texturesMs=0, voxelsMs=0, graphicsMs=0, pipelinesMs=0;
  double pngInitMs=0, drawMs=0, pngWriteMs=0, pngFinishMs=0, releaseMs=0;
  double gpuComputeMs=0, gpuGraphicsMs=0, gpuReadbackMs=0;
};

struct RenderResult {
  std::string schematicName;
  std::string deviceName;
  int32_t sizeX = 0;
  int32_t sizeY = 0;
  int32_t sizeZ = 0;
  uint64_t nonAirBlocks = 0;
  uint32_t regionCount = 0;
  uint32_t brickCount = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t viewCount = 0;
  uint32_t cpuThreads = 0;
  double loadMs = 0.0;
  double packMs = 0.0;
  double uploadMs = 0.0;
  double renderMs = 0.0;
  double saveMs = 0.0;
  double totalMs = 0.0;
  double gridMB = 0.0;
  double vramMB = 0.0;
  double ramRenderMB = 0.0;
  double ramAfterFreeMB = 0.0;
  double peakRamMB = 0.0;
  std::vector<std::filesystem::path> outputFiles;
  RenderTimings stages;
};

// Loads a schematic (.litematic / .schem / .nbt), packs a paletted 2-level sparse DDA grid,
// and renders one or four bird's-eye PNG views on GPU (Vulkan Compute) or pure CPU.
bool renderSchematic(const RenderOptions& opts, RenderResult& outResult, std::string& outError);

} // namespace dda
