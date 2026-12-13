#include "viewer_scene.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace fs = std::filesystem;
using namespace viewer;
using tuff::vkc::DdaGroup;

struct Totals {
#define FIELD(name) uint64_t name = 0;
#include "../shaders/dda_fields.inc"
#undef FIELD
  void add(const DdaGroup& g) {
#define FIELD(name) name += g.name;
#include "../shaders/dda_fields.inc"
#undef FIELD
  }
};

void require(bool pass, const char* message) {
  if (!pass) throw std::runtime_error(message);
}

// Alternate the order of each pair. Measure identical single-sample rays
// without raster geometry obscuring errors in the voxel layer.
static void compare(Projection& scene, Camera camera, const fs::path& dir, int w, int h, int pairs) {
  auto& s = scene.stats;
  std::ofstream pairsFile(dir/"pairs.csv");
  pairsFile.exceptions(std::ios::badbit | std::ios::failbit);
  pairsFile << "view,round,variant,order,a1_ms,a2_ms,b1_ms,b2_ms,differentPixels,maxDelta\n";
  Quality quality;
  quality.entities = quality.signs = false;
  constexpr const char* labels[] = {"control","bounce"};
  std::vector<uint8_t> reference(size_t(w)*h*4);
  bool mismatch = false;
  auto run = [&](const char* view, float fov, bool shadows) {
    camera.fov = fov;
    quality.shadows = shadows;
    // Warm both pipeline code and data. Keep paired primary rays identical.
    for (int i=0;i<24;++i) {
      quality.rayTracing = (i%2)!=0;
      scene.draw(camera,w,h,false,quality,false);
    }
    size_t errors=0;
    for (int i=0; i<pairs; ++i) {
      Camera pose = camera;
      if (i>0) pose.turn(float(i%9-4)*0.25f,float(i%13-6)*0.25f);
      quality.rayTracing = false;
      auto expected=scene.draw(pose,w,h,false,quality,false);
      std::copy_n(expected,reference.size(),reference.data());
      // Rotate the two experiments and reverse the order every round.
      for (int n=0;n<2;++n) {
        int variant=(n+i/2)%2;
        double ms[2][2]{};
        size_t different=0;
        int delta=0;
        for (int k=0;k<4;++k) {
          int b=(k+i)%2;
          quality.rayTracing = b && variant;
          auto rgba=scene.draw(pose,w,h,false,quality,false);
          ms[b][k/2]=s.ddaMs;
          if (std::memcmp(reference.data(),rgba,reference.size())!=0) {
            for (size_t p=0;p<reference.size();p+=4) {
              int diff=0;
              for (int c=0;c<4;++c) diff=std::max(diff,std::abs(int(rgba[p+c])-reference[p+c]));
              different+=diff!=0;
              delta=std::max(delta,diff);
            }
          }
        }
        if (!variant) errors+=different;
        pairsFile << view << ',' << i << ',' << labels[variant] << ',' << (i%2 ? "BABA" : "ABAB")
                  << std::fixed << std::setprecision(6)
                  << ',' << ms[0][0] << ',' << ms[0][1] << ',' << ms[1][0] << ',' << ms[1][1]
                  << ',' << different << ',' << delta << '\n';
      }
    }
    pairsFile.flush();
    mismatch |= errors!=0;
    std::cout << view << " rounds=" << pairs << " control differences=" << errors << std::endl;
  };
  run("fit",45,false);
  run("zoom",22.5f,false);
  run("shadow",45,true);
  require(!mismatch, "Pixel differences detected. Inspect pairs.csv before using this variant.");
}

int wmain(int argc, wchar_t** argv) try {
  if (argc < 4 || argc > 8) {
    std::cerr << "dda_profile scene jar output-dir [width height [passes [repeats|--ab]]]\n";
    return 1;
  }
  const int w = argc > 4 ? std::stoi(argv[4]) : 1920;
  const int h = argc > 5 ? std::stoi(argv[5]) : 1080;
  const int passes = argc > 6 ? std::stoi(argv[6]) : 64;
  const bool ab = argc > 7 && std::wstring_view(argv[7])==L"--ab";
  const int repeats = argc > 7 && !ab ? std::stoi(argv[7]) : 3;
  require(w>0 && h>0 && w<=1920 && h<=1080 && passes>=2 && passes<=64 && repeats>0, "Invalid configuration");
  require(!ab || (passes>=4 && passes%2==0), "Use an even number of rounds (4 to 64) for --ab");
  dda::RenderOptions options;
  options.schematicPath = argv[1];
  options.clientJarPath = argv[2];
  const fs::path dir = argv[3];
  fs::create_directories(dir);
  Projection scene(options, false, true);
  require(!scene.fallback, "Missing JAR textures");
  auto& s = scene.stats;
  std::cout << s.gpuName << "  " << w << "x" << h << " clock=" << s.shaderClock << std::endl;
  Camera camera;
  camera.fit(scene.bounds,double(w)/h);
  if (ab) {
    compare(scene,camera,dir,w,h,passes);
    return 0;
  }
  std::ofstream frames(dir/"frames.csv"), counts(dir/"counters.csv");
  frames.exceptions(std::ios::badbit | std::ios::failbit);
  counts.exceptions(std::ios::badbit | std::ios::failbit);
  frames << "view,repeat,pass,dda_ms,graphics_ms,readback_ms,gpu_ms,wall_ms,peak_ms,stripes,batches,triangles,reused\n"
         << std::fixed << std::setprecision(6);
  counts << "view,probe,clock,differentPixels,maxDelta,probeDdaMs";
#define FIELD(name) counts << "," #name;
#include "../shaders/dda_fields.inc"
#undef FIELD
  counts << '\n';
  Quality quality;
  auto bench = [&](const char* name, float fov, bool shadow) {
    camera.fov = fov;
    quality.shadows = shadow;
    for (int i=0; i<6; ++i) scene.draw(camera,w,h,false,quality,i!=0);
    std::vector<uint8_t> reference;
    auto reset = [&] {
      // Force geometry to be redrawn on pass one without re-uploading the world.
      auto other = camera;
      other.turn(1,0);
      scene.draw(other,w,h,false,quality,false);
    };
    for (int i=0; i<repeats; ++i) {
      reset();
      for (int pass=1; pass<=passes; ++pass) {
        const auto t = std::chrono::steady_clock::now();
        auto rgba = scene.draw(camera,w,h,false,quality,pass>1);
        double wall = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();
        require(std::abs(scene.gpuMs-s.ddaMs-s.graphicsMs-s.readbackMs)<0.0001, "Invalid stage times");
        require(pass==1 || !s.entitySubmits, "Unexpected geometry during refinement");
        if (i==0 && pass==1) reference.assign(rgba,rgba+size_t(w)*h*4);
        frames << name << ',' << i << ',' << pass << ',' << s.ddaMs << ',' << s.graphicsMs << ','
               << s.readbackMs << ',' << scene.gpuMs << ',' << wall << ',' << s.peakSubmitMs << ','
               << s.computeSubmits << ',' << s.entitySubmits << ',' << s.entityTriangles << ',' << s.reusedEntities << '\n';
      }
    }
    frames.flush();
    // A separate, untimed probe of the same centered primary rays. Repeating
    // catches lost writes, missing edge groups, and counter reset errors.
    std::vector<DdaGroup> groups;
    Totals previous;
    for (int i=0; i<repeats; ++i) {
      reset();
      scene.cfg.profileGroups = &groups;
      auto rgba = scene.draw(camera,w,h,false,quality,false);
      scene.cfg.profileGroups = nullptr;
      Totals sum;
      for (auto& g:groups) sum.add(g);
      require(sum.rays==uint64_t(w)*h && sum.inside<=sum.rays && sum.shaded<=sum.inside &&
              sum.emptySections+sum.uniformSections<=sum.sections && sum.emptySubs<=sum.subs &&
              sum.air<=sum.voxels && sum.quadTexels<=sum.quads,"Invalid counters");
      require(!i || (sum.voxels==previous.voxels && sum.sections==previous.sections &&
              sum.quads==previous.quads && sum.fluids==previous.fluids),"Unstable ray counts");
      previous=sum;
      size_t different = 0;
      int delta = 0;
      for (size_t p=0;p<reference.size();p+=4) {
        int pixelDelta = 0;
        for (int c=0;c<4;++c) pixelDelta=std::max(pixelDelta,std::abs(rgba[p+c]-reference[p+c]));
        delta=std::max(delta,pixelDelta);
        different+=pixelDelta!=0;
      }
      counts << name << ',' << i << ',' << s.shaderClock << ',' << different << ',' << delta << ',' << s.ddaMs;
#define FIELD(field) counts << ',' << sum.field;
#include "../shaders/dda_fields.inc"
#undef FIELD
      counts << std::endl;
      if (!i) std::cout << name << " rays=" << sum.rays << " sections=" << sum.sections
                        << " voxels=" << sum.voxels << " quads=" << sum.quads << " fluid=" << sum.fluids
                        << " probe differences=" << different << " max=" << delta << std::endl;
    }
  };
  bench("fit",45,false);
  bench("zoom",22.5f,false);
  bench("shadow",45,true);
  return 0;
} catch (const std::exception& ex) {
  std::cerr << ex.what() << '\n';
  return 1;
}
