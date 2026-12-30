#pragma once

#include "vk_types.hpp"

#include <algorithm>
#include <bit>
#include <thread>

namespace tuff::vkc {

// Acceleration only. Keep the occupancy grid intact for shadows, picking and PT.
// The two bitsets follow the same x + 4*z + 16*y indexing as the occupancy mask.
struct MediumMasks {
  uint64_t glass = 0;
  uint64_t water = 0;
};
static_assert(sizeof(MediumMasks) == 16);

inline std::vector<MediumMasks> buildMediumMasks(const RaymarchWorldData& world,
                                                const std::vector<BlockRenderInfo>& blocks,
                                                unsigned maxThreads = 0) {
  const size_t count = world.sectionGrid.size();
  // Don't expand a very large sparse grid for an optional acceleration structure.
  if (!count || count > (1u << 21)) return {};
  enum : uint8_t { Other, Glass, Water };
  std::vector<uint8_t> kind(blocks.size(), Other);
  for (size_t i = 1; i < blocks.size(); ++i) {
    const auto& b = blocks[i];
    if (b.bakedQuadCount || (b.meta & kBlockFlagWaterlogged)) continue;
    if ((b.meta & 15u) == RL_TranslucentCube && (b.meta & 32u) && (b.meta & kBlockFlagStainedGlass))
      kind[i] = Glass;
    // Flowing water is full too when covered. Exclude lava and waterlogged geometry.
    if ((b.meta & 15u) == RL_Water && (b.fluidData & 0xf000u) && !(b.fluidData & 0x10000u))
      kind[i] = Water;
  }
  std::vector<MediumMasks> result(count);
  std::vector<uint64_t> wet(count);
  auto classify = [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) {
      const int entry = world.sectionGrid[i];
      if (!entry) continue;
      if (entry < 0) {
        // Uniform glass is already processed as one full section by the marcher.
        if (kind[-1-entry] == Water) wet[i] = ~uint64_t(0);
        continue;
      }
      const uint32_t brick = entry - 1;
      const auto& meta = world.brickMeta[brick];
      uint64_t mask = meta.maskLo | (uint64_t(meta.maskHi) << 32);
      while (mask) {
        const unsigned bit = std::countr_zero(mask);
        mask &= mask-1;
        const unsigned base = (bit & 3)*4 + (bit & 12)*16 + (bit & 48)*64;
        const auto first = world.readBrickVoxel(brick, base);
        const auto type = kind[first];
        if (!type) continue;
        bool full = true;
        for (unsigned v = 1; v < 64; ++v) {
          const unsigned offset = (v & 3) + (v & 12)*4 + (v & 48)*16;
          const auto sid = world.readBrickVoxel(brick, base + offset);
          if (type == Glass ? sid != first : kind[sid] != Water) {
            full = false;
            break;
          }
        }
        if (full) (type == Glass ? result[i].glass : wet[i]) |= uint64_t(1) << bit;
      }
    }
  };
  const unsigned workers = std::clamp(maxThreads ? maxThreads : std::thread::hardware_concurrency(),
                                      1u, std::min(8u, 1u + unsigned(count / 512)));
  {
    std::vector<std::jthread> threads;
    for (unsigned t = 1; t < workers; ++t)
      threads.emplace_back(classify, count*t/workers, count*(t+1)/workers);
    classify(0, count/workers);
  }

  // Erode by one sub-brick on each face. The whole halo must also be water,
  // including across section boundaries. No surface, slope or overlay can occur.
  const size_t sx = world.dimSecX, sy = sx * world.dimSecZ;
  bool any = false;
  for (size_t i = 0; i < count; ++i) {
    const uint64_t w = wet[i];
    if (w) {
      uint64_t core = w;
      auto axis = [&](unsigned shift, uint64_t low, size_t stride, size_t coord, size_t dim) {
        const uint64_t high = low << (3*shift);
        const uint64_t prev = coord ? wet[i-stride] : 0;
        const uint64_t next = coord+1 < dim ? wet[i+stride] : 0;
        core &= ((w << shift) & ~low) | ((prev & high) >> (3*shift));
        core &= ((w >> shift) & ~high) | ((next & low) << (3*shift));
      };
      axis(1, 0x1111111111111111ull, 1, i%sx, sx);
      axis(4, 0x000f000f000f000full, sx, i/sx%world.dimSecZ, world.dimSecZ);
      axis(16, 0xffffull, sy, i/sy, world.dimSecY);
      result[i].water = core;
    }
    any |= (result[i].water | result[i].glass) != 0;
  }
  if (!any) return {};
  return result;
}

} // namespace tuff::vkc
