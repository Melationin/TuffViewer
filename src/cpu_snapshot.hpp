#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "assets.hpp"
#include "headless_snapshot.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

struct CpuSnapshotStats {
  uint32_t threadCount = 0;
  double totalCpuRenderMs = 0.0;
};

// World-dependent acceleration survives changes of camera and resolution.
struct CpuSceneCache {
  struct Impl;
  std::unique_ptr<Impl> data;
  CpuSceneCache(const RaymarchWorldData&,const AssetPack&,const EntityRenderScene*, unsigned threads=0);
  ~CpuSceneCache();
};

void composeBackground(const HeadlessSnapshotConfig&, const SnapshotView&,
                       const uint8_t* foreground, uint8_t* output);

bool drawCpuFrame(const AssetPack&, const RaymarchWorldData&,
    const std::array<uint8_t,16*16*4>& lightmap, const HeadlessSnapshotConfig&,
    const SnapshotView&, const CpuSceneCache&, CpuSnapshotStats&, std::string& error,
    std::vector<uint8_t>& rgba, uint32_t maxThreads=0);

} // namespace tuff::vkc
