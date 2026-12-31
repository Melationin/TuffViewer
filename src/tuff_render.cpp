#include <windows.h>
#include "tuff_render.hpp"
#include "render_timer.hpp"
#include <chrono>
#include <utility>

namespace tuff::render {

Renderer::Renderer(const dda::RenderOptions& options, bool recovering, bool profile,
                    vkc::LoadProgress progress, bool allowPaths, bool hardwarePaths) : source(options) {
  cfg.allowPathTracing = allowPaths && !onCpu();
  cfg.profileStages = profile;
  cfg.hardwareRT = cfg.allowPathTracing && hardwarePaths;
  if (cfg.allowPathTracing) {
    std::error_code ec;
    inputTime = std::filesystem::last_write_time(source.schematicPath,ec);
  }
  cfg.smallerSubmissions = recovering;
  filename = tuff::vkc::utf8FromWide(options.schematicPath.filename().wstring());
  dda::Scene scene;
  // CPU traces mesh instances. Clipped GPU geometry also needs individual
  // fragments, including displays normally grouped into glass layers.
  auto load = options;
  if (onCpu() || options.sliceEnabled) {
    load.rasterDisplays = true;
    load.entityHardwareRT = false;
  }
  const bool requestRT = cfg.hardwareRT || (!load.rasterDisplays && load.entityHardwareRT);
  std::future<std::string> device;
  if (!onCpu()) device = vkc::GpuRaymarch::startDevice(profile,requestRT);
  std::string error;
  if (!dda::loadScene(load, scene, info, error, true, nullptr, 0, progress)) renderFailure(error);
  entityCount = scene.details.parsedEntityCount;
  groupedDisplays = scene.details.entityHardwareRT && !scene.details.displays.empty();
  const bool wantsTree = scene.details.useEntityBvh &&
      (scene.details.entityBatchCount || !scene.details.alphaParts.empty());
  signCount = scene.details.signCount;
  bounds = scene.bounds;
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
  cfg.width = 1920;
  cfg.height = 1080;
  cfg.ssaa = 1;
  cfg.shaderDir = options.shaderDir;
  lightmap.fill(255);
  if (onCpu()) {
    StageClock setup;
    cpu = std::make_unique<dda::Scene>(std::move(scene));
    cache = std::make_unique<vkc::CpuSceneCache>(cpu->world,cpu->assets,&cpu->details);
    info.stages.cpuSetupMs=setup.lap();
    stats.gpuName = "Tuff Render CPU";
    return;
  }
  progress.set(vkc::LoadProgress::Device);
  StageClock wait;
  if (device.valid()) {
    error=device.get();
    if (!error.empty()) renderFailure(error);
  }
  const double remaining=wait.lap();
  auto uploadCfg=cfg;
  uploadCfg.hardwareRT=requestRT;
  if (!gpu.upload(scene.assets, scene.world, lightmap, uploadCfg, stats, error, &scene.details, progress,
                  options.timings ? &info.stages : nullptr))
    renderFailure(error);
  // Wall stages are disjoint. Only count device work outside scene loading.
  if (options.timings) info.stages.deviceMs += remaining;
  entityRasterFallback = wantsTree && !stats.entityBvhInstances;
}

bool Renderer::prepareRayTracing(std::string& error, bool hardware) {
  if (!hardware || gpu.rayQueryEnabled()) return gpu.prepareRayTracing(error,hardware);
  if (onCpu() || !cfg.allowPathTracing || !stats.rayQueryAvailable) {
    error="Vulkan ray queries unavailable";
    return false;
  }
  // Vulkan device features are immutable. Rebuild on demand rather than
  // retaining a second copy of all scene resources for every ordinary preview.
  auto unchanged = [&] {
    std::error_code ec;
    return std::filesystem::last_write_time(source.schematicPath,ec)==inputTime && !ec;
  };
  if (!unchanged()) {
    error="Projection changed or unavailable. Reopen it before enabling hardware tracing.";
    return false;
  }
  Renderer upgraded(source,cfg.smallerSubmissions,cfg.profileStages,{},true,true);
  if (!upgraded.gpu.rayQueryEnabled()) {
    error="Hardware ray tracing device unavailable";
    return false;
  }
  if (!upgraded.gpu.prepareRayTracing(error,true)) return false;
  if (!unchanged()) {
    error="Projection changed during hardware tracing setup";
    return false;
  }
  gpu.swap(upgraded.gpu);
  return true;
}

bool Renderer::drawFrame(const vkc::HeadlessSnapshotConfig& frame, const vkc::SnapshotView& view,
                         vkc::HeadlessSnapshotStats& metrics, std::string& error, const uint8_t** pixels,
                         std::vector<uint8_t>* capture) {
  if (!pixels) { error = "Missing frame output"; return false; }
  if (frame.rayTracing && !onCpu()) {
    if (frame.hardwareRT && !gpu.rayQueryEnabled() && !prepareRayTracing(error,true)) return false;
    return gpu.draw(frame,view,metrics,error,pixels);
  }
  auto layer=frame;
  layer.overrideSky=true;
  layer.backgroundRgba=0;
  if (!onCpu()) {
    if (!frame.overrideSky || (frame.backgroundRgba >> 24))
      return gpu.draw(layer,view,metrics,error,pixels,&frame,capture);
    if (!gpu.draw(layer,view,metrics,error,pixels)) return false;
  } else {
    if (frame.rayTracing) { error = "Path tracing requires the GPU backend"; return false; }
    if (source.memoryLimitMB && uint64_t(frame.width)*frame.height*4 > uint64_t(source.memoryLimitMB)*1024*1024) {
      error = "Full CPU image exceeds --max-ram. Reduce the resolution or increase the budget.";
      return false;
    }
    vkc::CpuSnapshotStats timing;
    if (!vkc::drawCpuFrame(cpu->assets,cpu->world,lightmap,layer,view,*cache,timing,error,rgba)) return false;
    cpuMs += timing.totalCpuRenderMs;
    cpuThreads = timing.threadCount;
    *pixels = rgba.data();
  }
  if (frame.accumulateOnly || !*pixels) return true;
  const auto bytes=size_t(frame.width)*frame.height*4;
  if (capture && capture->empty()) {
    try { capture->assign(*pixels,*pixels+bytes); }
    catch (const std::bad_alloc&) {} // Optional thumbnail must never block display.
  }
  if (!frame.overrideSky || (frame.backgroundRgba>>24)) {
    rgba.resize(bytes);
    vkc::composeBackground(frame,view,*pixels,rgba.data());
    *pixels=rgba.data();
  }
  return true;
}

bool Renderer::exportPng(vkc::HeadlessSnapshotConfig frame, const vkc::SnapshotView& view, int pathSamples,
                         const std::filesystem::path& output, ExportProgress& progress) {
  using namespace tuff::vkc;
  if (!frame.width || !frame.height || frame.width>65536 || frame.height>65536)
    throw std::runtime_error("宽高必须在 1 到 65536 之间");
  if (_wcsicmp(output.extension().c_str(),L".png"))
    throw std::runtime_error("请使用 .png 扩展名");
  StageClock timer;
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
  const uint32_t w = frame.width, h = frame.height;
  if (!writer.begin(temp,w,h)) throw std::runtime_error("无法初始化 PNG 编码器");
  frame.smallerSubmissions = cfg.smallerSubmissions;
  frame.shaderDir = cfg.shaderDir;
  const uint32_t samples = frame.rayTracing ? std::clamp(pathSamples,1,4096) : 1;
  if (frame.rayTracing) frame.ssaa = samples%4==0 ? 2u : 1u;
  const uint32_t step = frame.rayTracing ? frame.ssaa*frame.ssaa : 1;
  frame.canvasWidth = w;
  frame.canvasHeight = h;
  HeadlessSnapshotStats measure;
  frame.cancel = &progress.cancel;
  const float filter = frame.denoiseStrength;
  const uint8_t* rgba = nullptr;
  std::string error;
  auto& timing=info.stages;
  if (source.timings) timing.pngInitMs+=timer.lap();
  for (uint32_t pass = 0; pass < samples; pass += step) {
    if (progress.cancel) return false;
    frame.historySamples = pass;
    frame.accumulateOnly = pass + step < samples;
    frame.denoiseStrength = frame.accumulateOnly ? 0.f : filter;
    if (!drawFrame(frame, view, measure, error, &rgba)) {
      if (progress.cancel && error.empty()) return false;
      renderFailure(error);
    }
    if (source.timings && !onCpu()) {
      timing.gpuComputeMs+=measure.ddaMs;
      timing.gpuGraphicsMs+=measure.graphicsMs;
      timing.gpuReadbackMs+=measure.readbackMs;
    }
    progress.fraction = .9f * float(pass + step) / samples;
  }
  if (progress.cancel) return false;
  if (source.timings) timing.drawMs+=timer.lap();
  const auto start = std::chrono::steady_clock::now();
  if (!writer.writeBandRgba(rgba, h))
    throw std::runtime_error("PNG 写入失败，请检查磁盘空间");
  if (source.timings) timing.pngWriteMs+=timer.lap();
  if (!writer.finish()) throw std::runtime_error("PNG 编码失败");
  if (progress.cancel) return false;
  if (!MoveFileExW(temp.c_str(),output.c_str(),MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    throw std::runtime_error("无法保存 PNG，请检查文件是否被占用");
  if (source.timings) timing.pngFinishMs+=timer.lap();
  cleanup.path.clear();
  stats.totalGpuRenderMs += measure.totalGpuRenderMs;
  stats.totalSaveMs += std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
  progress.fraction = 1.f;
  return true;
}

} // namespace tuff::render
