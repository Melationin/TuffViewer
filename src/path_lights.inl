// Adapted from TuffMC dda_renderer/src/headless_snapshot.cpp (emissive RIS and occupancy).
struct EmissiveLightGpu {
  float posScale[4]; // xyz = grid-space voxel center, w = unbiased subsample weightScale
  float radCdf[4];   // rgb = linear emissive radiance, w = light index sorted by voxel within the cell
};
static_assert(sizeof(EmissiveLightGpu) == 32, "EmissiveLightGpu must be 32 bytes");

struct EmissiveCellGpu {
  uint32_t offset;
  uint32_t count;
};
static_assert(sizeof(EmissiveCellGpu) == 8, "EmissiveCellGpu must be 8 bytes");

struct EmissiveAliasGpu {
  float prob;
  uint32_t alias;
};
static_assert(sizeof(EmissiveAliasGpu) == 8, "EmissiveAliasGpu must be 8 bytes");

struct CoarseMaskGpu {
  uint32_t lo;
  uint32_t hi;
};
static_assert(sizeof(CoarseMaskGpu) == 8, "CoarseMaskGpu must be 8 bytes");

struct BuiltEmissiveGrid {
  std::vector<EmissiveLightGpu> lights;
  std::vector<EmissiveCellGpu> cells;
  std::vector<EmissiveAliasGpu> aliasTable;
  std::vector<uint32_t> macroNeighborPrefix; // 27 cumulative counts per macro-cell (element 26 == localTotal!)
  uint32_t macroDimX = 1;
  uint32_t macroDimY = 1;
  uint32_t macroDimZ = 1;
  uint32_t macroShift = 1; // 1 => 32x32x32 voxels/cell, 2 => 64x64x64 voxels/cell
  float totalGlobalPower = 0.0f;
  uint32_t rawFoundCount = 0;
  double buildMs = 0.0;
};

struct BuiltCoarseGrid {
  std::vector<CoarseMaskGpu> masks;
  uint32_t dimX = 1;
  uint32_t dimY = 1;
  uint32_t dimZ = 1;
};

BuiltCoarseGrid buildCoarseSectionMasks(const RaymarchWorldData& rmWorld) {
  BuiltCoarseGrid out{};
  out.dimX = std::max(1u, (rmWorld.dimSecX + 3u) >> 2u);
  out.dimY = std::max(1u, (rmWorld.dimSecY + 3u) >> 2u);
  out.dimZ = std::max(1u, (rmWorld.dimSecZ + 3u) >> 2u);
  out.masks.assign(size_t(out.dimX) * out.dimY * out.dimZ, {0u, 0u});
  const uint32_t strideZ = rmWorld.dimSecX;
  const uint32_t strideY = rmWorld.dimSecX * rmWorld.dimSecZ;
  const size_t cStrideZ = out.dimX;
  const size_t cStrideY = size_t(out.dimX) * out.dimZ;
  for (uint32_t sy = 0; sy < rmWorld.dimSecY; ++sy) {
    const uint32_t cy = sy >> 2u;
    const uint32_t ly = sy & 3u;
    for (uint32_t sz = 0; sz < rmWorld.dimSecZ; ++sz) {
      const uint32_t cz = sz >> 2u;
      const uint32_t lz = sz & 3u;
      const size_t rowBase = size_t(sy) * strideY + size_t(sz) * strideZ;
      for (uint32_t sx = 0; sx < rmWorld.dimSecX; ++sx) {
        if (rmWorld.sectionGrid[rowBase + sx] == 0) continue;
        const uint32_t cx = sx >> 2u;
        const uint32_t lx = sx & 3u;
        const uint32_t bit = lx + (lz << 2u) + (ly << 4u);
        auto& m = out.masks[size_t(cy) * cStrideY + size_t(cz) * cStrideZ + cx];
        if (bit < 32u) m.lo |= (1u << bit);
        else m.hi |= (1u << (bit - 32u));
      }
    }
  }
  return out;
}

glm::vec3 evalBlockEmissiveRadianceCpu(const AssetPack& assets, uint32_t stateId) {
  if (stateId == 0u || stateId >= assets.blockInfos.size()) return glm::vec3(0.0f);
  const BlockRenderInfo& bi = assets.blockInfos[stateId];
  const uint32_t pbr = bi.pad[2];
  const uint32_t emByte = pbr & 0xFFu;
  if (emByte == 0u) return glm::vec3(0.0f);

  const float emission = (static_cast<float>(emByte) / 255.0f) * 14.0f;
  const uint32_t emissTint = (pbr >> 28u) & 0xFu;

  // Estimate average linear albedo from face 0 texture mip (top mip = average color!)
  glm::vec3 linAlb(0.75f);
  const uint32_t texLayer = bi.faceTex[0] & 0xFFFu;
  const auto& atlas = assets.blockTextures;
  if (!atlas.mips.empty() && texLayer < atlas.layerCount) {
    const auto& smallestMip = atlas.mips.back();
    const uint32_t mW = std::max(1u, atlas.width >> (atlas.mips.size() - 1u));
    const uint32_t mH = std::max(1u, atlas.height >> (atlas.mips.size() - 1u));
    const size_t stride = size_t(mW) * mH * 4u;
    if ((size_t(texLayer) + 1u) * stride <= smallestMip.size()) {
      double r = 0.0, g = 0.0, b = 0.0, w = 0.0;
      const uint8_t* ptr = smallestMip.data() + size_t(texLayer) * stride;
      for (size_t i = 0; i < size_t(mW) * mH; ++i) {
        const float a = static_cast<float>(ptr[i * 4u + 3u]) / 255.0f;
        if (a > 0.05f) {
          r += std::pow(static_cast<float>(ptr[i * 4u + 0u]) / 255.0f, 2.2f) * a;
          g += std::pow(static_cast<float>(ptr[i * 4u + 1u]) / 255.0f, 2.2f) * a;
          b += std::pow(static_cast<float>(ptr[i * 4u + 2u]) / 255.0f, 2.2f) * a;
          w += a;
        }
      }
      if (w > 1e-4) {
        linAlb = glm::vec3(static_cast<float>(r / w), static_cast<float>(g / w), static_cast<float>(b / w));
      }
    }
  }

  glm::vec3 eCol;
  if (emissTint == 1u)      eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.62f, 0.24f), 0.55f);
  else if (emissTint == 2u) eCol = glm::mix(linAlb, glm::vec3(0.45f, 0.92f, 1.0f), 0.45f);
  else if (emissTint == 3u) eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.14f, 0.04f), 0.60f);
  else if (emissTint == 4u) eCol = glm::mix(linAlb, glm::vec3(0.72f, 0.30f, 1.0f), 0.50f);
  else if (emissTint == 5u) eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.36f, 0.05f), 0.50f);
  else                      eCol = glm::max(linAlb, glm::vec3(0.35f));

  return eCol * emission;
}

// The texture atlas is transient. Keep only this small per-state table
// until the first PT request, never the original AssetPack.
struct EmissivePalette {
  std::vector<uint8_t> isEmissive, isOccluder;
  std::vector<glm::vec3> blockRad;
  std::vector<float> blockArea;
  bool anyEmissiveBlock;
};

EmissivePalette prepareEmissivePalette(const AssetPack& assets) {
  const size_t nBlocks = assets.blockInfos.size();
  std::vector<uint8_t> isEmissive(nBlocks, 0u);
  std::vector<uint8_t> isOccluder(nBlocks, 0u);
  std::vector<glm::vec3> blockRad(nBlocks, glm::vec3(0.0f));
  std::vector<float> blockArea(nBlocks, 1.0f);
  bool anyEmissiveBlock = false;
  for (size_t sid = 1; sid < nBlocks; ++sid) {
    const BlockRenderInfo& bi = assets.blockInfos[sid];
    if (((bi.meta >> 4u) & 1u) != 0u) {
      isOccluder[sid] = 1u;
    }
    const uint32_t emByte = bi.pad[2] & 0xFFu;
    if (emByte >= 20u) {
      isEmissive[sid] = 1u;
      blockRad[sid] = evalBlockEmissiveRadianceCpu(assets, static_cast<uint32_t>(sid));
      float area = 1.0f;
      if (bi.bakedQuadCount > 0u && bi.bakedQuadOffset + bi.bakedQuadCount <= assets.bakedQuads.size()) {
        float quadArea = 0.0f;
        for (uint32_t qi = 0u; qi < bi.bakedQuadCount; ++qi) {
          const BakedQuadGpu& q = assets.bakedQuads[bi.bakedQuadOffset + qi];
          const glm::vec3 p0(q.pos[0][0], q.pos[0][1], q.pos[0][2]);
          const glm::vec3 p1(q.pos[1][0], q.pos[1][1], q.pos[1][2]);
          const glm::vec3 p3(q.pos[3][0], q.pos[3][1], q.pos[3][2]);
          quadArea += glm::length(glm::cross(p1 - p0, p3 - p0));
        }
        area = std::clamp(quadArea * 0.25f, 0.14f, 1.0f);
      }
      blockArea[sid] = area;
      anyEmissiveBlock = true;
    }
  }
  return {std::move(isEmissive), std::move(isOccluder), std::move(blockRad),
          std::move(blockArea), anyEmissiveBlock};
}

BuiltEmissiveGrid buildEmissiveLightGrid(const EmissivePalette& palette, const RaymarchWorldData& rmWorld) {
  const auto t0 = std::chrono::steady_clock::now();
  BuiltEmissiveGrid out{};

  const auto& [isEmissive, isOccluder, blockRad, blockArea, anyEmissiveBlock] = palette;
  const size_t nBlocks = isEmissive.size();
  if (!anyEmissiveBlock) {
    out.cells.resize(1, {0u, 0u});
    out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out;
  }

  // Choose macro-cell size (32^3 or 64^3 voxels) so macro-cell table stays <= ~2 MB VRAM
  uint32_t shift = 1u;
  while (shift < 3u) {
    const uint32_t mx = (rmWorld.dimSecX + (1u << shift) - 1u) >> shift;
    const uint32_t my = (rmWorld.dimSecY + (1u << shift) - 1u) >> shift;
    const uint32_t mz = (rmWorld.dimSecZ + (1u << shift) - 1u) >> shift;
    if (uint64_t(mx) * my * mz <= 262144ull) break;
    ++shift;
  }
  out.macroShift = shift;
  out.macroDimX = std::max(1u, (rmWorld.dimSecX + (1u << shift) - 1u) >> shift);
  out.macroDimY = std::max(1u, (rmWorld.dimSecY + (1u << shift) - 1u) >> shift);
  out.macroDimZ = std::max(1u, (rmWorld.dimSecZ + (1u << shift) - 1u) >> shift);
  const size_t totalCells = size_t(out.macroDimX) * out.macroDimY * out.macroDimZ;

  struct RawLight {
    uint32_t cellIdx;
    float x, y, z;
    float weightScale;
    glm::vec3 rad;
  };
  std::vector<RawLight> raw;
  raw.reserve(16384u);

  const uint32_t strideZ = rmWorld.dimSecX;
  const uint32_t strideY = rmWorld.dimSecX * rmWorld.dimSecZ;
  auto calcCellIdx = [&](uint32_t sx, uint32_t sy, uint32_t sz) -> uint32_t {
    const uint32_t cx = sx >> shift;
    const uint32_t cy = sy >> shift;
    const uint32_t cz = sz >> shift;
    return cx + cz * out.macroDimX + cy * out.macroDimX * out.macroDimZ;
  };

  auto sampleVoxelFast = [&](int32_t gx, int32_t gy, int32_t gz) -> uint16_t {
    if (gx < 0 || gy < 0 || gz < 0) return 0u;
    const uint32_t sx = static_cast<uint32_t>(gx >> 4);
    const uint32_t sy = static_cast<uint32_t>(gy >> 4);
    const uint32_t sz = static_cast<uint32_t>(gz >> 4);
    if (sx >= rmWorld.dimSecX || sy >= rmWorld.dimSecY || sz >= rmWorld.dimSecZ) return 0u;
    const int32_t e = rmWorld.sectionGrid[size_t(sy) * strideY + size_t(sz) * strideZ + sx];
    if (e == 0) return 0u;
    if (e < 0) return static_cast<uint16_t>(-(e + 1));
    const uint32_t lv = static_cast<uint32_t>((gx & 15) + ((gz & 15) << 4) + ((gy & 15) << 8));
    return rmWorld.readBrickVoxel(static_cast<uint32_t>(e - 1), lv);
  };
  auto isOccludedAt = [&](int32_t gx, int32_t gy, int32_t gz) -> bool {
    const uint16_t nb = sampleVoxelFast(gx, gy, gz);
    return (nb < nBlocks) && (isOccluder[nb] != 0u);
  };

  for (uint32_t sy = 0; sy < rmWorld.dimSecY; ++sy) {
    for (uint32_t sz = 0; sz < rmWorld.dimSecZ; ++sz) {
      const size_t rowBase = size_t(sy) * strideY + size_t(sz) * strideZ;
      for (uint32_t sx = 0; sx < rmWorld.dimSecX; ++sx) {
        const int32_t entry = rmWorld.sectionGrid[rowBase + sx];
        if (entry == 0) continue;
        const uint32_t cIdx = calcCellIdx(sx, sy, sz);
        if (entry < 0) {
          const uint32_t sid = static_cast<uint32_t>(-(entry + 1));
          if (sid < nBlocks && isEmissive[sid]) {
            // Skip completely buried uniform emissive sections
            bool anyExposed = false;
            const int32_t ds[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
            for (int d = 0; d < 6; ++d) {
              const int32_t nsx = int32_t(sx) + ds[d][0];
              const int32_t nsy = int32_t(sy) + ds[d][1];
              const int32_t nsz = int32_t(sz) + ds[d][2];
              if (nsx < 0 || nsy < 0 || nsz < 0 ||
                  nsx >= int32_t(rmWorld.dimSecX) || nsy >= int32_t(rmWorld.dimSecY) || nsz >= int32_t(rmWorld.dimSecZ)) {
                anyExposed = true; break;
              }
              const int32_t ne = rmWorld.sectionGrid[size_t(nsy) * strideY + size_t(nsz) * strideZ + size_t(nsx)];
              if (ne >= 0) { anyExposed = true; break; }
              const uint32_t nsid = static_cast<uint32_t>(-(ne + 1));
              if (nsid >= nBlocks || isOccluder[nsid] == 0u) { anyExposed = true; break; }
            }
            if (anyExposed) {
              // Uniform emissive section: sample 2x2x2 strided representatives with 512x area weight
              for (int ly = 4; ly < 16; ly += 8) {
                for (int lz = 4; lz < 16; lz += 8) {
                  for (int lx = 4; lx < 16; lx += 8) {
                    raw.push_back({cIdx, float(sx * 16u + lx) + 0.5f, float(sy * 16u + ly) + 0.5f,
                                   float(sz * 16u + lz) + 0.5f, 512.0f, blockRad[sid]});
                  }
                }
              }
            }
          }
          continue;
        }

        const uint32_t brickIdx = static_cast<uint32_t>(entry - 1);
        const RaymarchBrickMeta& m = rmWorld.brickMeta[brickIdx];
        const uint32_t bpeLog2 = m.packInfo & 7u;
        const uint32_t palWords = m.packInfo >> 3u;
        // Fast local-palette pre-filter: skip 98% of non-emissive bricks in nanoseconds!
        if (bpeLog2 < 4u) {
          bool brickHasEmissive = false;
          for (uint32_t pw = 0; pw < palWords; ++pw) {
            const uint32_t w = rmWorld.brickVoxels[m.dataOffset + pw];
            const uint16_t s0 = static_cast<uint16_t>(w & 0xFFFFu);
            const uint16_t s1 = static_cast<uint16_t>(w >> 16u);
            if ((s0 < nBlocks && isEmissive[s0]) || (s1 < nBlocks && isEmissive[s1])) {
              brickHasEmissive = true;
              break;
            }
          }
          if (!brickHasEmissive) continue;
        }

        const int32_t baseX = static_cast<int32_t>(sx * 16u);
        const int32_t baseY = static_cast<int32_t>(sy * 16u);
        const int32_t baseZ = static_cast<int32_t>(sz * 16u);
        for (uint32_t vIdx = 0; vIdx < 4096u; ++vIdx) {
          const uint16_t sid = rmWorld.readBrickVoxel(brickIdx, vIdx);
          if (sid < nBlocks && isEmissive[sid]) {
            const int32_t lx = static_cast<int32_t>(vIdx & 15u);
            const int32_t lz = static_cast<int32_t>((vIdx >> 4u) & 15u);
            const int32_t ly = static_cast<int32_t>(vIdx >> 8u);
            const int32_t gx = baseX + lx;
            const int32_t gy = baseY + ly;
            const int32_t gz = baseZ + lz;
            // Cull completely buried emissive blocks (all 6 neighbors opaque occluders -> zero emitted light!)
            if (isOccludedAt(gx + 1, gy, gz) && isOccludedAt(gx - 1, gy, gz) &&
                isOccludedAt(gx, gy + 1, gz) && isOccludedAt(gx, gy - 1, gz) &&
                isOccludedAt(gx, gy, gz + 1) && isOccludedAt(gx, gy, gz - 1)) {
              continue;
            }
            raw.push_back({cIdx, float(gx) + 0.5f, float(gy) + 0.5f,
                           float(gz) + 0.5f, blockArea[sid], blockRad[sid]});
          }
        }
      }
    }
  }

  out.rawFoundCount = static_cast<uint32_t>(raw.size());
  out.cells.assign(totalCells, {0u, 0u});
  if (raw.empty()) {
    out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out;
  }

  // Sort by macro-cell index so each cell owns a contiguous range in EmissiveLightGpu[]
  std::sort(raw.begin(), raw.end(), [](const RawLight& a, const RawLight& b) {
    return a.cellIdx < b.cellIdx;
  });

  // Cap total GPU lights at 65,536 via per-cell proportional subsampling (unbiased energy scaling!)
  constexpr size_t kMaxGpuLights = 65536u;
  std::vector<RawLight> kept;
  if (raw.size() <= kMaxGpuLights) {
    kept = std::move(raw);
  } else {
    kept.reserve(kMaxGpuLights);
    const double keepRatio = static_cast<double>(kMaxGpuLights) / static_cast<double>(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
      const uint32_t cIdx = raw[i].cellIdx;
      size_t j = i + 1u;
      while (j < raw.size() && raw[j].cellIdx == cIdx) ++j;
      const size_t cellCnt = j - i;
      const size_t target = std::max<size_t>(1u, static_cast<size_t>(std::round(cellCnt * keepRatio)));
      const size_t take = std::min(cellCnt, target);
      const float scaleUp = static_cast<float>(cellCnt) / static_cast<float>(take);
      for (size_t k = 0; k < take; ++k) {
        const size_t pick = i + (k * cellCnt) / take;
        RawLight rl = raw[pick];
        rl.weightScale *= scaleUp;
        kept.push_back(rl);
      }
      i = j;
    }
  }

  out.lights.resize(kept.size());
  double totalPower = 0.0;
  for (size_t i = 0; i < kept.size(); ++i) {
    const float lum = 0.299f * kept[i].rad.r + 0.587f * kept[i].rad.g + 0.114f * kept[i].rad.b;
    totalPower += static_cast<double>(lum) * static_cast<double>(kept[i].weightScale);
  }
  const double invPower = (totalPower > 1e-6) ? (1.0 / totalPower) : 1.0;


  for (size_t i = 0; i < kept.size(); ++i) {
    const auto& rl = kept[i];

    EmissiveLightGpu g{};
    g.posScale[0] = rl.x;
    g.posScale[1] = rl.y;
    g.posScale[2] = rl.z;
    g.posScale[3] = rl.weightScale;
    g.radCdf[0] = rl.rad.r;
    g.radCdf[1] = rl.rad.g;
    g.radCdf[2] = rl.rad.b;

    out.lights[i] = g;

    if (out.cells[rl.cellIdx].count == 0u) {
      out.cells[rl.cellIdx].offset = static_cast<uint32_t>(i);
    }
    ++out.cells[rl.cellIdx].count;
  }
  if (!out.lights.empty()) {
    // Preserve the alias and RIS order. The unused CDF lane stores a reverse
    // index for BSDF hits, including cells with subsampled or omitted lights.
    std::vector<uint32_t> order;
    for (const auto& cell : out.cells) {
      if (!cell.count) continue;
      order.resize(cell.count);
      for (uint32_t j=0;j<cell.count;++j) order[j]=cell.offset+j;
      std::sort(order.begin(),order.end(),[&](uint32_t i,uint32_t j) {
        const auto& a=kept[i];
        const auto& b=kept[j];
        return a.y!=b.y ? a.y<b.y : a.z!=b.z ? a.z<b.z : a.x<b.x;
      });
      for (uint32_t j=0;j<cell.count;++j)
        out.lights[cell.offset+j].radCdf[3]=float(order[j]);
    }

    // 1. Build O(1) Walker-Vose Alias Table for global power-weighted emissive sampling!
    const size_t N = out.lights.size();
    out.aliasTable.resize(N);
    std::vector<double> scaled(N);
    std::vector<uint32_t> smallIdx;
    std::vector<uint32_t> largeIdx;
    smallIdx.reserve(N);
    largeIdx.reserve(N);
    const double scaleN = static_cast<double>(N) * invPower;
    for (size_t i = 0; i < N; ++i) {
      const float lum = 0.299f * out.lights[i].radCdf[0] + 0.587f * out.lights[i].radCdf[1] + 0.114f * out.lights[i].radCdf[2];
      const double p = static_cast<double>(lum) * static_cast<double>(out.lights[i].posScale[3]) * scaleN;
      scaled[i] = p;
      if (p < 1.0) smallIdx.push_back(static_cast<uint32_t>(i));
      else largeIdx.push_back(static_cast<uint32_t>(i));
    }
    while (!smallIdx.empty() && !largeIdx.empty()) {
      const uint32_t s = smallIdx.back(); smallIdx.pop_back();
      const uint32_t l = largeIdx.back(); largeIdx.pop_back();
      out.aliasTable[s] = {static_cast<float>(std::clamp(scaled[s], 0.0, 1.0)), l};
      scaled[l] = (scaled[l] + scaled[s]) - 1.0;
      if (scaled[l] < 1.0) smallIdx.push_back(l);
      else largeIdx.push_back(l);
    }
    for (uint32_t l : largeIdx) out.aliasTable[l] = {1.0f, l};
    for (uint32_t s : smallIdx) out.aliasTable[s] = {1.0f, s};
  }

  // 2. Precompute 27-neighbor cumulative prefix sums per macro-cell (k = (dy+1)*9 + (dz+1)*3 + (dx+1))
  out.macroNeighborPrefix.assign(totalCells * 27u, 0u);
  for (uint32_t cy = 0; cy < out.macroDimY; ++cy) {
    for (uint32_t cz = 0; cz < out.macroDimZ; ++cz) {
      for (uint32_t cx = 0; cx < out.macroDimX; ++cx) {
        const size_t mcIdx = size_t(cx) + size_t(cz) * out.macroDimX + size_t(cy) * out.macroDimX * out.macroDimZ;
        uint32_t* dst = out.macroNeighborPrefix.data() + mcIdx * 27u;
        uint32_t acc = 0u;
        uint32_t k = 0u;
        for (int dy = -1; dy <= 1; ++dy) {
          const int ny = int(cy) + dy;
          for (int dz = -1; dz <= 1; ++dz) {
            const int nz = int(cz) + dz;
            for (int dx = -1; dx <= 1; ++dx) {
              const int nx = int(cx) + dx;
              if (nx >= 0 && ny >= 0 && nz >= 0 &&
                  nx < int(out.macroDimX) && ny < int(out.macroDimY) && nz < int(out.macroDimZ)) {
                const size_t nIdx = size_t(nx) + size_t(nz) * out.macroDimX + size_t(ny) * out.macroDimX * out.macroDimZ;
                acc += out.cells[nIdx].count;
              }
              dst[k++] = acc;
            }
          }
        }
      }
    }
  }
  out.totalGlobalPower = static_cast<float>(totalPower);
  out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return out;
}

