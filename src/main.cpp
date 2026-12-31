#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "tuff_render/api.hpp"
#include "orbit_bench.hpp"
#include "render_serve.hpp"

namespace {

std::string utf8FromWide(const std::wstring& w) {
  if (w.empty()) return {};
  const int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
  return out;
}

void printUsage() {
  std::cout << "tuff_dda_render - Tuff Render (GPU DDA / path tracing + CPU DDA)\n\n"
            << "Usage:\n"
            << "  tuff_dda_render <file.litematic|.schem|.nbt> -o <out.png> [options]\n"
            << "  tuff_dda_render <file.litematic|.schem|.nbt> --4corners <prefix> [options]\n\n"
            << "  tuff_dda_render --serve [options]   UTF-8 JSON Lines on stdin/stdout\n"
            << "    Request: {\"id\":\"1\",\"input\":\"a.litematic\",\"output\":\"a.png\"}  (EOF to quit)\n"
            << "  --bench-orbit <new.json>      GPU orbit benchmark, fixed 1920x1080, 1 spp, 201 frames\n"
            << "  --bench-next <file> <json>    Switch projections in the same process (repeatable)\n"
            << "Options:\n"
            << "  -o, --out <out.png>           Single PNG output path\n"
            << "  --4corners <prefix>           Render 4 bird's-eye corners (_NE/_NW/_SW/_SE.png)\n"
            << "  --jar <client.jar>            Override Viewer material selection with a client JAR\n"
            << "  --backend <gpu|cpu>           Render engine: gpu (default, Vulkan Compute) or cpu (0 MB VRAM)\n"
            << "  --path-samples <1..4096>      GPU path tracing instead of DDA\n"
            << "  --no-denoise                  Disable path tracing denoising\n"
            << "  --no-entities | --no-signs    Hide entities or signs and their text\n"
            << "  --raster-entities             Rasterize GPU entities instead of using BVH\n"
            << "  --transparent                 Transparent PNG background\n"
            << "  --timings                     Print wall stages and nested GPU timestamps (ms)\n"
            << "  --size <WxH>                  Output resolution (e.g. 3840x2160, 15360x8640; default: 3840x2160)\n"
            << "  --ssaa <1|2|4>                Super-sampling per axis (default: 2 = 2x2 RGSS)\n"
            << "  --fov <deg>                   Vertical FOV in degrees 1..140 (default: 28.0)\n"
            << "  --pitch <deg>                 Camera pitch in degrees -85..85 (default: -27.5)\n"
            << "  --yaw <deg>                   Single-view azimuth in degrees (default: 45.0 = NE)\n"
            << "  --ortho                       Orthographic parallel projection (zero perspective distortion)\n"
            << "  --slice <minY:maxY|Y>         Y-layer slice clipping\n"
            << "  --shadow                      Enable ray-traced sun shadows (default: OFF)\n"
            << "  --volumetric                  Beer-Lambert homogeneous translucent medium (default: vanilla surface)\n"
            << "  --camera <x,y,z,yaw,pitch>    Manual camera override (yaw/pitch in radians)\n"
            << "  --time <0..1>                 Time of day (default: 0.25 = noon)\n"
            << "  --max-ram <MB>                Memory budget in MB (default: 4096 = 4 GB, 0 = unlimited)\n"
            << "  -h, --help                    Show this help\n";
}

bool parseSize(const std::string& s, uint32_t& outW, uint32_t& outH) {
  const size_t xPos = s.find_first_of("xX");
  if (xPos == std::string::npos) return false;
  try {
    const int w = std::stoi(s.substr(0, xPos));
    const int h = std::stoi(s.substr(xPos + 1));
    if (w < 64 || h < 64 || w > 65536 || h > 65536) return false;
    outW = static_cast<uint32_t>(w);
    outH = static_cast<uint32_t>(h);
    return true;
  } catch (...) {
    return false;
  }
}

bool parseSlice(const std::string& s, int32_t& outMin, int32_t& outMax) {
  const size_t sep = s.find(':');
  try {
    if (sep == std::string::npos) {
      const int v = std::stoi(s);
      outMin = v;
      outMax = v;
      return true;
    }
    const int a = std::stoi(s.substr(0, sep));
    const int b = std::stoi(s.substr(sep + 1));
    outMin = std::min(a, b);
    outMax = std::max(a, b);
    return true;
  } catch (...) {
    return false;
  }
}

bool parseArgs(tuff::render::RenderOptions& opts, std::filesystem::path& orbit,
               viewer::OrbitQueue& switches, bool& showHelp, bool& serve, std::string& err) {
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv) {
    err = "Failed to parse Windows command line.";
    return false;
  }
  auto freeArgs = [&]() { LocalFree(wargv); };

  for (int i = 1; i < wargc; ++i) {
    const std::wstring warg(wargv[i]);
    const std::string arg = utf8FromWide(warg);
    auto nextWide = [&](std::wstring& out) -> bool {
      if (i + 1 >= wargc) {
        err = "Missing value for option: " + arg;
        return false;
      }
      out = std::wstring(wargv[++i]);
      return true;
    };

    if (arg == "-h" || arg == "--help") {
      showHelp = true;
      freeArgs();
      return true;
    } else if (arg == "--serve") {
      serve = true;
    } else if (arg == "--bench-orbit") {
      std::wstring v;
      if (!nextWide(v) || v.empty()) { freeArgs(); return false; }
      orbit=v;
    } else if (arg == "--bench-next") {
      std::wstring file, result;
      if (!nextWide(file) || !nextWide(result)) { freeArgs(); return false; }
      if (orbit.empty() || file.empty() || result.empty()) {
        err = "--bench-next requires --bench-orbit, an input and a new JSON output";
        freeArgs(); return false;
      }
      switches.emplace_back(file,result);
    } else if (arg == "-o" || arg == "--out" || arg == "--snapshot") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.outputPath = std::filesystem::path(v);
    } else if (arg == "--4corners" || arg == "--snapshot-4corners") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.fourCornersPrefix = std::filesystem::path(v);
    } else if (arg == "--jar" || arg == "--client-jar") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.clientJarPath = std::filesystem::path(v);
    } else if (arg == "--backend") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      std::string s = utf8FromWide(v);
      for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (s == "gpu" || s == "vulkan") opts.backend = tuff::render::Backend::Gpu;
      else if (s == "cpu") opts.backend = tuff::render::Backend::Cpu;
      else { err = "Invalid --backend (expected gpu|cpu): " + s; freeArgs(); return false; }
    } else if (arg == "--cpu") {
      opts.backend = tuff::render::Backend::Cpu;
    } else if (arg == "--path-samples") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      if (v.empty() || v.size()>4 || v.find_first_not_of(L"0123456789")!=v.npos ||
          std::stoi(v)<1 || std::stoi(v)>4096) {
        err = "Expected --path-samples 1..4096"; freeArgs(); return false;
      }
      opts.pathSamples = std::stoi(v);
    } else if (arg == "--no-entities") {
      opts.showEntities = false;
    } else if (arg == "--no-signs") {
      opts.showSigns = false;
    } else if (arg == "--transparent") {
      opts.transparent = true;
    } else if (arg == "--raster-entities") {
      opts.rasterDisplays = true;
    } else if (arg == "--no-denoise") {
      opts.denoise = false;
    } else if (arg == "--timings") {
      opts.timings = true;
    } else if (arg == "--size") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      if (!parseSize(utf8FromWide(v), opts.width, opts.height)) {
        err = "Invalid --size (expected WxH, e.g. 3840x2160): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
    } else if (arg == "--width") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.width = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 64, 65536));
    } else if (arg == "--height") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.height = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 64, 65536));
    } else if (arg == "--ssaa") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const int s = std::stoi(utf8FromWide(v));
      if (s != 1 && s != 2 && s != 4) {
        err = "Invalid --ssaa (expected 1, 2, or 4): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.ssaa = static_cast<uint32_t>(s);
    } else if (arg == "--fov") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const float f = std::stof(utf8FromWide(v));
      if (!(f >= 1.0f && f <= 140.0f)) {
        err = "Invalid --fov (expected 1..140): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.fovDeg = f;
    } else if (arg == "--pitch") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const float p = std::stof(utf8FromWide(v));
      if (!(p >= -85.0f && p <= 85.0f)) {
        err = "Invalid --pitch (expected -85..85): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.pitchDeg = p;
    } else if (arg == "--yaw") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.yawDeg = std::stof(utf8FromWide(v));
    } else if (arg == "--ortho") {
      opts.orthographic = true;
    } else if (arg == "--shadow") {
      opts.sunShadow = true;
    } else if (arg == "--volumetric") {
      opts.volumetricTranslucent = true;
    } else if (arg == "--slice") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      if (!parseSlice(utf8FromWide(v), opts.sliceMinY, opts.sliceMaxY)) {
        err = "Invalid --slice (expected minY:maxY or single Y): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.sliceEnabled = true;
    } else if (arg == "--time") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.timeOfDay = std::fmod(std::max(0.0f, std::stof(utf8FromWide(v))), 1.0f);
    } else if (arg == "--max-ram" || arg == "--memory-limit") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const long long mb = std::stoll(utf8FromWide(v));
      if (mb < 0) {
        err = "Invalid --max-ram (expected >= 0 MB): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.memoryLimitMB = static_cast<size_t>(mb);
    } else if (arg == "--camera") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const std::string s = utf8FromWide(v);
      std::vector<double> nums;
      size_t start = 0;
      while (start <= s.size()) {
        const size_t comma = s.find(',', start);
        const std::string tok = (comma == std::string::npos) ? s.substr(start) : s.substr(start, comma - start);
        try {
          nums.push_back(std::stod(tok));
        } catch (...) {
          err = "Invalid --camera (expected x,y,z,yaw,pitch): " + s;
          freeArgs();
          return false;
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
      if (nums.size() != 5) {
        err = "Invalid --camera (expected 5 numbers x,y,z,yaw,pitch): " + s;
        freeArgs();
        return false;
      }
      opts.cameraOverride = tuff::render::CameraOverride{
          nums[0], nums[1], nums[2], static_cast<float>(nums[3]), static_cast<float>(nums[4])};
    } else if (!arg.empty() && arg[0] != '-' && opts.schematicPath.empty()) {
      opts.schematicPath = std::filesystem::path(warg);
    } else {
      err = "Unknown argument: " + arg;
      freeArgs();
      return false;
    }
  }
  freeArgs();

  if (serve) {
    if (!opts.schematicPath.empty() || !opts.outputPath.empty() || !opts.fourCornersPrefix.empty() || !orbit.empty()) {
      err = "--serve takes input and output from JSON requests and cannot run benchmarks";
      return false;
    }
    return true;
  }
  if (opts.schematicPath.empty()) {
    showHelp = true;
    return true;
  }
  if (orbit.empty() && opts.outputPath.empty() && opts.fourCornersPrefix.empty()) {
    opts.outputPath = opts.schematicPath;
    opts.outputPath.replace_extension(L".png");
  }
  return true;
}

} // namespace

int main() {
  SetConsoleOutputCP(CP_UTF8);
  tuff::render::RenderOptions opts{};
  opts.rasterDisplays = false;
  std::filesystem::path orbit;
  viewer::OrbitQueue switches;
  bool showHelp = false, serve = false;
  std::string err;
  if (!parseArgs(opts, orbit, switches, showHelp, serve, err)) {
    std::cerr << "[dda_render] Error: " << err << "\n";
    printUsage();
    return 1;
  }
  if (showHelp) {
    printUsage();
    return 0;
  }

  if (serve) return tuff::cli::serve(opts);
  if (!orbit.empty()) {
    try {
      std::unique_ptr<tuff::render::Renderer> current;
      viewer::benchOrbit(opts,orbit,current);
      for (const auto& [file,result] : switches) {
        opts.schematicPath = file;
        viewer::benchOrbit(opts,result,current);
      }
      return 0;
    }
    catch (const std::exception& e) { std::cerr<<e.what()<<std::endl; return 1; }
  }
  tuff::render::RenderResult res{};
  if (!tuff::render::renderSchematic(opts, res, err)) {
    std::cerr << "[dda_render] Failed: " << err << "\n";
    return 1;
  }

  std::cout << "\n=== Tuff Render Report ===\n"
            << std::fixed << std::setprecision(2)
            << "Schematic   : " << res.schematicName << " (" << res.sizeX << "x" << res.sizeY << "x" << res.sizeZ
            << ", " << res.regionCount << " regions, " << res.nonAirBlocks << " non-air blocks)\n"
            << "Backend     : " << res.deviceName << "\n"
            << "Output      : " << res.width << "x" << res.height << " ("
            << (opts.pathSamples ? std::to_string(opts.pathSamples) + " spp PT" :
                std::to_string(opts.ssaa) + "x" + std::to_string(opts.ssaa) + " SSAA") << ", " << res.viewCount << " views)\n"
            << "Projection  : "
            << (opts.orthographic ? "Orthographic" : "Perspective")
            << " (FOV=" << std::setprecision(1) << opts.fovDeg << " deg, Pitch=" << opts.pitchDeg << " deg)\n"
            << std::setprecision(2)
            << "Load / Pack : " << res.loadMs << " ms load, " << res.packMs << " ms pack ("
            << res.gridMB << " MB, " << res.brickCount << " bricks)\n";
  if (opts.backend == tuff::render::Backend::Gpu) {
    std::cout << "GPU Setup*  : " << res.uploadMs << " ms (resources and pipelines, excluding device init)\n"
              << "GPU Render  : " << res.renderMs << " ms\n"
              << "VRAM Used   : " << res.vramMB << " MB\n";
  } else {
    std::cout << "CPU Render  : " << res.renderMs << " ms\n"
              << "VRAM Used   : 0.00 MB\n";
  }
  std::cout << "PNG Save    : " << res.saveMs << " ms\n"
            << "Process RAM : " << res.ramRenderMB << " MB (Peak: " << res.peakRamMB
            << " MB, After free: " << res.ramAfterFreeMB << " MB, Limit: "
            << (opts.memoryLimitMB > 0 ? std::to_string(opts.memoryLimitMB) + " MB" : "unlimited") << ")\n"
            << "Total Wall  : " << res.totalMs << " ms\n"
            << "===========================================\n";
  if (opts.timings) {
    const auto& t=res.stages;
    std::cout << std::setprecision(3);
    double accounted=0;
    auto phase=[&](const char* name,double ms) {
      std::cout << "wall_ms " << name << " " << ms << "\n";
      accounted+=ms;
    };
    phase("materials",t.materialsMs);
    phase("decode",res.loadMs);
    phase("merge",res.packMs);
    phase("atlas",t.atlasMs);
    phase("details",t.detailsMs);
    phase("bounds",t.boundsMs);
    phase("cpu_setup",t.cpuSetupMs);
    phase("vk_device",t.deviceMs);
    phase("vk_textures",t.texturesMs);
    phase("vk_world",t.voxelsMs);
    phase("vk_entities",t.graphicsMs);
    phase("vk_pipelines",t.pipelinesMs);
    phase("png_init",t.pngInitMs);
    phase("draw",t.drawMs);
    phase("png_write",t.pngWriteMs);
    phase("png_finish",t.pngFinishMs);
    phase("release",t.releaseMs);
    phase("other",res.totalMs-accounted);
    std::cout << "wall_ms total " << res.totalMs << "\n";
    if (opts.backend == tuff::render::Backend::Gpu)
      std::cout << "gpu_ms compute " << t.gpuComputeMs << "\n"
                << "gpu_ms graphics " << t.gpuGraphicsMs << "\n"
                << "gpu_ms readback " << t.gpuReadbackMs << "\n";
  }
  return 0;
}
