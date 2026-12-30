#pragma once
#include "viewer_camera.hpp"
#include "tuff_render.hpp"
#include <chrono>
#include <fstream>
#include <iomanip>
#include <numeric>

namespace viewer {
using OrbitQueue = std::vector<std::pair<std::filesystem::path,std::filesystem::path>>;
// Use the preview's motion path, including readback but without window presentation.
inline void benchOrbit(const tuff::render::RenderOptions& opts, const std::filesystem::path& output,
                       std::unique_ptr<tuff::render::Renderer>& current) {
  using Clock = std::chrono::steady_clock;
  auto ms=[](auto delta){ return std::chrono::duration<double,std::milli>(delta).count(); };
  if (output.extension()!=L".json" || std::filesystem::exists(output))
    throw std::runtime_error("Use a new .json file for --bench-orbit");
  if (opts.backend!=dda::Backend::Gpu || opts.pathSamples || opts.orthographic ||
      opts.cameraOverride || opts.sliceEnabled || !opts.fourCornersPrefix.empty() || !opts.outputPath.empty())
    throw std::runtime_error("Orbit benchmark requires GPU perspective DDA without PNG output or camera overrides");
  constexpr int width=1920,height=1080,count=201;
  struct Sample { double interval,draw,gpu; float yaw; };
  std::vector<Sample> samples;
  samples.reserve(count);
  const auto start=Clock::now();
  // Match ProjectionSession: keep the old scene alive until the new upload
  // succeeds. Include disposal of the previous scene in the switch time.
  const bool switching=bool(current);
  current=std::make_unique<tuff::render::Renderer>(opts);
  auto& scene=*current;
  const double setup=ms(Clock::now()-start);
  Camera camera;
  // RaXhine orbit convention: eye at +45 degrees, looking back at the centre.
  const auto& b=scene.bounds;
  const double x=double(b.maxX)+1-b.minX, y=double(b.maxY)+1-b.minY, z=double(b.maxZ)+1-b.minZ;
  const double radius=1.1*std::hypot(x,y,z);
  camera.fov=60;
  tuff::render::Quality quality;
  quality.entities=opts.showEntities;
  quality.signs=opts.showSigns;
  quality.shadows=opts.sunShadow;
  quality.volumetricTranslucent=opts.volumetricTranslucent;
  quality.timeOfDay=opts.timeOfDay;
  quality.apply(scene.cfg);
  scene.cfg.width=width;
  scene.cfg.height=height;
  scene.cfg.ssaa=1;
  scene.cfg.historySamples=0;
  auto previous=Clock::now();
  double first=0;
  uint64_t checksum=14695981039346656037ull;
  constexpr int warmup=24;
  for (int i=-warmup;i<count;++i) {
    const float t=float(i)/(i<0 ? 120 : count);
    camera.pose={b.minX+x/2,b.minY+y/2,b.minZ+z/2,
                 (-135.f+360.f*t)*Camera::pi/180.f,-Camera::pi/6};
    camera.translateView(0,0,-radius);
    auto begin=Clock::now();
    const uint8_t* pixels=nullptr;
    std::string error;
    double gpuBefore=scene.stats.totalGpuRenderMs;
    if (!scene.drawFrame(scene.cfg,camera.view(scene.bounds),scene.stats,error,&pixels) || !pixels)
      throw std::runtime_error("Orbit frame failed: "+error);
    auto end=Clock::now();
    if (i==-warmup) {
      first=ms(end-start);
      // Outside both measured windows. Detect stale descriptors across switches.
      for (size_t j=0;j<size_t(width)*height*4;++j)
        checksum=(checksum^pixels[j])*1099511628211ull;
    }
    if (i<0) continue;
    samples.push_back({i ? ms(end-previous) : 0.,ms(end-begin),scene.stats.totalGpuRenderMs-gpuBefore,camera.pose.yaw});
    previous=end;
  }
  std::vector<double> times;
  for(size_t i=1;i<samples.size();i++) times.push_back(samples[i].interval);
  std::sort(times.rbegin(),times.rend());
  double avg=std::accumulate(times.begin(),times.end(),0.)/times.size();
  double low=2000./(times[0]+times[1]);
  const auto& info=scene.info;
  std::ofstream out;
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out.open(output);
  out<<std::setprecision(12)<<"{\"backend\":\"Vulkan\",\"dda\":true,\"device\":"
     <<std::quoted(scene.stats.gpuName)<<",\"setup_ms\":"<<setup<<",\"first_render_ms\":"<<first
     <<",\"switching\":"<<(switching?"true":"false")<<",\"first_rgba_fnv64\":\""<<checksum<<"\""
     <<",\"load_ms\":"<<info.loadMs+info.packMs+scene.stats.uploadMs
     <<",\"frame_ms\":"<<avg<<",\"fps\":"<<1000./avg<<",\"low_1pct_fps\":"<<low
     <<",\"warmup\":24,\"radius\":"<<radius<<",\"motion_spp\":1,\"frames\":[";
  for (size_t i=0;i<samples.size();++i) {
    auto& s=samples[i];
    out<<(i?",\n":"")<<"{\"interval_ms\":"<<s.interval<<",\"draw_ms\":"<<s.draw
       <<",\"last_gpu_ms\":"<<s.gpu<<",\"yaw_rad\":"<<s.yaw
       <<",\"trace_width\":1920,\"trace_height\":1080}";
  }
  out<<"]}\n";
  out.close();
  std::cout<<"Orbit 200 intervals: "<<avg<<" ms, "<<1000./avg<<" FPS, 1% low "<<low<<" FPS\n";
}
} // namespace viewer
