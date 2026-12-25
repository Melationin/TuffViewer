#pragma once

#include <stdexcept>
#include <future>
#include <utility>
#include "viewer_camera.hpp"
#include "thumbnail.hpp"

namespace viewer {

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
  bool animateFluids = false;
  std::array<uint32_t,4> fluidLayers{};
  bool motionAA = false;
  bool filterGlass = true;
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
    frame.fluidLayers = fluidLayers;
    frame.showEntities = entities;
    frame.showSigns = signs;
    frame.filterGlass = !rayTracing && filterGlass;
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

struct Projection {
  dda::RenderOptions source;
  std::string filename;
  dda::SceneBounds bounds{};
  dda::RenderResult info;
  tuff::vkc::GpuRaymarch gpu;
  tuff::vkc::HeadlessSnapshotStats stats;
  tuff::vkc::HeadlessSnapshotConfig cfg;
  bool fallback = false;
  double gpuMs = 0;
  int passCount = 0;
  int retryBatchAt = 4;
  uint32_t entityCount = 0, signCount = 0;
  std::array<std::vector<uint32_t>,4> fluidFrames;
  bool hasAnimation = false;

  std::array<uint32_t,4> animationAt(uint64_t tick) const {
    std::array<uint32_t,4> layers{};
    for (size_t i=0; i<layers.size(); ++i) {
      const auto& frames = fluidFrames[i];
      if (!frames.empty()) layers[i] = frames[tick % frames.size()];
    }
    return layers;
  }

  explicit Projection(const dda::RenderOptions& options, bool recovering = false, bool profile = false,
                      tuff::vkc::LoadProgress progress = {}) : source(options) {
    cfg.allowPathTracing = true;
    cfg.profileStages = profile;
    cfg.smallerSubmissions = recovering;
    filename = tuff::vkc::utf8FromWide(options.schematicPath.filename().wstring());
    dda::Scene scene;
    std::string error;
    if (!dda::loadScene(options, scene, info, error, true, nullptr, 0, progress)) renderFailure(error);
    upload(scene,progress);
  }

  explicit Projection(const dda::RenderOptions& options, dda::Scene& live)
      : source(options) {
    filename=tuff::vkc::utf8FromWide(options.schematicPath.filename().wstring());
    cfg.allowPathTracing=false;
    cfg.livePreview=true;
    upload(live,{});
  }

  void upload(dda::Scene& scene,tuff::vkc::LoadProgress progress) {
    std::string error;
    entityCount = scene.details.parsedEntityCount;
    signCount = scene.details.signCount;
    bounds = scene.bounds;
    prepareAssets(scene);
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.ssaa = 1;
    cfg.shaderDir = source.shaderDir;
    std::array<uint8_t, 16*16*4> lightmap;
    lightmap.fill(255);
    if (!gpu.upload(scene.assets, scene.world, lightmap, cfg, stats, error, &scene.details, progress))
      renderFailure(error);
  }

  void prepareAssets(dda::Scene& scene) {
    fluidFrames = std::move(scene.assets.fluidFrames);
    hasAnimation=false;
    for (const auto& track : fluidFrames) hasAnimation |= !track.empty();
    fallback = scene.assets.loadedFromJar == 0;
    // Preserve the actual fraction of glass covered by the frame and streaks.
    // The ordinary cutout mip chain stores rescaled alpha for binary testing.
    auto& glass = scene.assets.blockInfos.at(size_t(tuff::vkc::RenderBlockId::Glass));
    const auto& atlas = scene.assets.blockTextures;
    const auto layer = glass.faceTex[0] & 0xfffu;
    const size_t texels = size_t(atlas.width) * atlas.height;
    if (layer < atlas.layerCount && texels && !atlas.mips.empty()) {
      uint32_t sum = 0;
      for (size_t i = 0; i < texels; ++i)
        sum += atlas.mips[0].at((layer * texels + i) * 4 + 3);
      glass.pad[0] = 1u + uint32_t((sum + texels / 2) / texels);
    }
  }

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
    tuff::vkc::HeadlessSnapshotStats measure;
    camera.fitVisible(bounds, aspect, [&](const auto& view, int w, int h) {
      probe.width = w;
      probe.height = h;
      const uint8_t* pixels = nullptr;
      std::string error;
      if (!gpu.draw(probe, view, measure, error, &pixels)) renderFailure(error);
      return pixels;
    });
  }

  // Called by the loader after a successful GPU upload, before the first
  // interactive frame uses this device. No second world or GPU scene is needed.
  void cacheThumbnail(const thumb::Image& entry) {
    if (entry.hit) {
      thumb::publishOpened(source.schematicPath, entry, entry.rgba.data());
      return;
    }
    Camera camera;
    Quality quality;
    quality.entities = quality.signs = false;
    quality.background = Quality::Transparent;
    fitVisible(camera, 1., quality);
    tuff::vkc::HeadlessSnapshotConfig frame;
    quality.apply(frame);
    frame.width = frame.height = thumb::size;
    frame.ssaa = 4;
    frame.smallerSubmissions = true;
    frame.shaderDir = cfg.shaderDir;
    tuff::vkc::HeadlessSnapshotStats measure;
    const uint8_t* pixels = nullptr;
    std::string error;
    if (!gpu.draw(frame, camera.view(bounds), measure, error, &pixels)) renderFailure(error);
    thumb::publishOpened(source.schematicPath, entry, pixels);
  }

  const uint8_t* draw(const Camera& camera, int width, int height, bool moving,
                      const Quality& quality = {}, bool accumulate = false) {
    const double scale = std::min({1.0, 1920.0 / width, 1080.0 / height}) *
                         (quality.rayTracing ? (moving ? quality.pathMotionPercent : quality.pathStillPercent)
                                             : (moving ? quality.motionPercent : quality.stillPercent)) * .01;
    cfg.width = std::max(1u, unsigned(std::round(width * scale)));
    cfg.height = std::max(1u, unsigned(std::round(height * scale)));
    // A moving texture must not be averaged into the previous animation frame.
    const bool animated = !quality.rayTracing && quality.animateFluids && quality.fluidLayers != std::array<uint32_t,4>{};
    const uint32_t lastStep = cfg.ssaa*cfg.ssaa;
    cfg.ssaa = (moving ? !quality.rayTracing && quality.motionAA : animated && quality.samples >= 4) ? 2 : 1;
    if (animated || cfg.fluidLayers != quality.fluidLayers) accumulate = false;
    if (cfg.showEntities != quality.entities || cfg.showSigns != quality.signs) accumulate = false;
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
        quality.adaptiveDdaBatch && !animated && passCount+4<=quality.samples;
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
    if (!gpu.draw(cfg, camera.view(bounds), stats, error, &pixels))
      renderFailure(error);
    gpuMs = stats.totalGpuRenderMs - before;
    // Motion AA and animated fluids are resolved in a single, non-progressive frame.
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

  void startLoad(dda::RenderOptions options, bool restore = false) {
    using tuff::vkc::LoadProgress;
    loadPercent.store(0, std::memory_order_relaxed);
    std::future<thumb::Image> thumbnail;
    if (!restore) {
      try {
        thumbnail = std::async(std::launch::async, thumb::lookup, options.schematicPath,
                               options.clientJarPath);
      } catch (...) {} // A missing cache worker must not prevent opening.
    }
    auto next = std::async(std::launch::async, [options=std::move(options),restore,entry=std::move(thumbnail),
                                               progress=LoadProgress{&loadPercent}]() mutable {
      auto result = std::make_unique<Projection>(options,restore,false,progress);
      if (entry.valid()) {
        progress.set(LoadProgress::Thumbnail);
        try {
          result->cacheThumbnail(entry.get());
        } catch (const std::exception& e) {
          // Thumbnail storage is optional, including on read-only profiles.
          OutputDebugStringA(e.what());
        }
      }
      progress.set(LoadProgress::Ready);
      return result;
    });
    restoring = restore;
    pending = std::move(next);
  }

  void finishLoad() {
    auto next = pending.get();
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
