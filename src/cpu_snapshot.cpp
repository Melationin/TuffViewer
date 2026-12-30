#include "cpu_snapshot.hpp"
#include "medium_masks.hpp"
#include "model_bounds.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <thread>
#include <vector>

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include "cpu_entities.hpp"

namespace tuff::vkc {
namespace {

constexpr float kDirShade[6] = {0.60f, 0.60f, 1.00f, 0.50f, 0.80f, 0.80f};
constexpr float kAoTable[4] = {0.42f, 0.62f, 0.80f, 1.00f};
constexpr int32_t kNormals[6][3] = {
    { 1,  0,  0},
    {-1,  0,  0},
    { 0,  1,  0},
    { 0, -1,  0},
    { 0,  0,  1},
    { 0,  0, -1},
};
constexpr glm::vec3 kCubeU[6] = {
    { 0.0f,  0.0f, -1.0f}, // 0: +X
    { 0.0f,  0.0f,  1.0f}, // 1: -X
    { 1.0f,  0.0f,  0.0f}, // 2: +Y
    { 1.0f,  0.0f,  0.0f}, // 3: -Y
    { 1.0f,  0.0f,  0.0f}, // 4: +Z
    {-1.0f,  0.0f,  0.0f}, // 5: -Z
};
constexpr glm::vec3 kCubeV[6] = {
    { 0.0f, -1.0f,  0.0f}, // 0: +X
    { 0.0f, -1.0f,  0.0f}, // 1: -X
    { 0.0f,  0.0f,  1.0f}, // 2: +Y
    { 0.0f,  0.0f, -1.0f}, // 3: -Y
    { 0.0f, -1.0f,  0.0f}, // 4: +Z
    { 0.0f, -1.0f,  0.0f}, // 5: -Z
};

constexpr float kCrossMin = 0.1464466f;
constexpr float kCrossMax = 0.8535534f;

inline float smoothstepf(float e0, float e1, float x) {
  const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

inline glm::vec3 unpackRgb565(uint32_t c) {
  return glm::vec3(
      static_cast<float>((c >> 11u) & 0x1Fu) / 31.0f,
      static_cast<float>((c >> 5u) & 0x3Fu) / 63.0f,
      static_cast<float>(c & 0x1Fu) / 31.0f);
}

inline glm::vec3 resolveTint(uint32_t tintMode, uint32_t dir, uint32_t fixedTint565) {
  switch (tintMode) {
    case 1u: return glm::vec3(0.486f, 0.741f, 0.420f);
    case 2u: return glm::vec3(0.388f, 0.659f, 0.255f);
    case 3u: return glm::vec3(0.247f, 0.463f, 0.894f);
    case 4u: return (dir == 2u) ? glm::vec3(0.486f, 0.741f, 0.420f) : glm::vec3(1.0f);
    case 5u: return unpackRgb565(fixedTint565);
    default: return glm::vec3(1.0f);
  }
}

inline glm::vec2 computeFaceUv(uint32_t dir, const glm::vec3& pLocal) {
  switch (dir) {
    case 0u: return {1.0f - pLocal.z, 1.0f - pLocal.y};
    case 1u: return {pLocal.z,        1.0f - pLocal.y};
    case 2u: return {pLocal.x,        pLocal.z};
    case 3u: return {pLocal.x,        1.0f - pLocal.z};
    case 4u: return {pLocal.x,        1.0f - pLocal.y};
    default: return {1.0f - pLocal.x, 1.0f - pLocal.y};
  }
}

void computeSkyAndFogColors(float timeOfDay,
                            glm::vec3& outSunDir,
                            glm::vec3& outHorizonFog,
                            glm::vec3& outZenith) {
  constexpr float kTwoPi = 6.2831853071795864769f;
  const float angle = timeOfDay * kTwoPi;
  outSunDir = glm::normalize(glm::vec3(std::cos(angle), std::sin(angle), -0.25f));

  const float sunY = outSunDir.y;
  const float dayFactor = std::clamp((sunY + 0.10f) / 0.32f, 0.0f, 1.0f);
  const float twilight = std::clamp(1.0f - std::abs(sunY) / 0.22f, 0.0f, 1.0f);

  const glm::vec3 dayZenith(0.47f, 0.66f, 1.00f);
  const glm::vec3 nightZenith(0.015f, 0.022f, 0.060f);
  const glm::vec3 dayHorizon(0.75f, 0.85f, 1.00f);
  const glm::vec3 nightHorizon(0.030f, 0.042f, 0.090f);
  const glm::vec3 sunsetHorizon(0.96f, 0.48f, 0.24f);

  outZenith = glm::mix(nightZenith, dayZenith, dayFactor);
  outHorizonFog = glm::mix(nightHorizon, dayHorizon, dayFactor);
  outHorizonFog = glm::mix(outHorizonFog, sunsetHorizon, twilight * twilight * 0.55f);
}

struct HitInfo {
  bool hit = false;
  bool isCustomOrCross = false;
  bool disableAo = false;
  bool isWater = false;
  float t = 0.0f;
  uint32_t dir = 0u;
  uint32_t stateId = 0u;
  glm::ivec3 vox{0};
  glm::vec3 localPos{0.0f};
  glm::vec4 albedo{0.0f};
};

struct TransState {
  // Defer detail traversal until the block ray establishes a depth limit.
  // At a translucent surface the limit is still unknown, so gather all hits.
  const CpuEntities* pending;
  const glm::vec3& origin;
  const glm::vec3& dir;
  const HeadlessSnapshotConfig& frame;
  const glm::vec3& sun;
  std::vector<CpuEntities::Hit>& scratch;
  std::span<const CpuEntities::Hit> details{};
  void gather(float limit=1e30f) {
    if (!pending) return;
    scratch.clear();
    pending->trace(origin,dir,frame,sun,scratch,limit);
    details=scratch;
    pending=nullptr;
  }
  void blendUntil(float limit) {
    if (pending) gather();
    while (!details.empty() && details.front().t<=limit && remain>0.f) {
      const auto& hit=details.front();
      if (firstT<0) firstT=hit.t;
      accum+=remain*hit.color.a*glm::vec3(hit.color);
      remain*=1.f-hit.color.a;
      details=details.subspan(1);
    }
  }
  uint32_t prevSid = 0u;
  uint32_t prevLayer = 0u;
  glm::vec3 accum{0.0f};
  float remain = 1.0f;
  float firstT = -1.0f;
  glm::vec3 medRgb{0.0f};
  float medSigma = 0.0f;
};

// Same packed bounds and facing masks as raymarch_snapshot.comp. Cache the
// decoded bounds once per state. Unrepresentable packs keep exact face tests.
struct CpuModel {
  glm::vec3 lo{},hi{};
  bool bounded=false;
  bool intersects(glm::vec3 o,glm::vec3 d,glm::vec3 inv) const {
    if (!bounded || glm::any(glm::lessThan(glm::abs(d),glm::vec3(1e-7f)))) return true;
    const auto pad=glm::abs(o)*2e-6f;
    const auto a=(lo-pad-o)*inv,b=(hi+pad-o)*inv;
    const auto nearT=glm::min(a,b),farT=glm::max(a,b);
    return std::max({0.f,nearT.x,nearT.y,nearT.z})<=std::min({farT.x,farT.y,farT.z});
  }
  void decode(const BakedQuadGpu& q) {
    bounded=(q.boundsMin|q.boundsMax)!=0;
    for (unsigned k=0;k<3;k++) {
      lo[k]=float((q.boundsMin>>(k*10))&1023u)/128.f-4.f;
      hi[k]=float((q.boundsMax>>(k*10))&1023u)/128.f-4.f;
    }
    const auto margin=(hi-lo)*.0001f+.0001f;
    lo-=margin;
    hi+=margin;
  }
};

// Signed area is the only nonzero component of an axial face normal.
// Store it separately so CPU preparation never mutates the source mesh.
struct CpuPlane {
  float area,invN2;
};

struct CpuRaymarchCtx {
  const CpuPlane* planes=nullptr;
  const CpuModel* models=nullptr;
  // Each worker owns its scratch storage until it has completed its rows.
  mutable std::vector<CpuEntities::Hit> hits;
  const CpuEntities* entities=nullptr;
  const HeadlessSnapshotConfig* frame=nullptr;
  // Raw world pointers (zero bounds-check overhead in inner loops)
  const int32_t* sectionGrid = nullptr;
  const RaymarchBrickMeta* brickMeta = nullptr;
  const MediumMasks* media = nullptr;
  const uint32_t* brickVoxels = nullptr;
  const uint32_t* brickLights = nullptr;
  const BlockRenderInfo* blocks = nullptr;
  uint32_t blockCount = 0;
  const BakedQuadGpu* bakedQuads = nullptr;
  uint32_t bakedQuadCount = 0;

  int32_t minSecX = 0, minSecY = 0, minSecZ = 0;
  uint32_t dimSecX = 0, dimSecY = 0, dimSecZ = 0;
  uint32_t strideY = 0;

  // Texture atlas mip pointers
  uint32_t texLayerCount = 0;
  uint32_t mipLevels = 1;
  std::array<const uint8_t*, 8> mipData{};
  std::array<uint32_t, 8> mipDim{};
  std::array<size_t, 8> mipLayerStride{};

  // Pre-decoded float RGB lightmap (16x16)
  std::array<glm::vec3, 256> lightmapRgb{};

  // Options
  bool enableSunShadow = false;
  bool hasBrickLights = false;
  bool volumetricTrans = false;
  float mediumSigma = 0.f;
  float mediumAbsorption() const { return mediumSigma; }
  bool sliceEnabled = false;
  float sliceMinY = -64.0f;
  float sliceMaxY = 384.0f;

  // Per-view camera / sky state
  bool orthographic = false;
  glm::vec3 baseRo{0.0f};
  glm::vec3 camFwd{0.0f};
  glm::vec3 camRight{0.0f};
  glm::vec3 camUp{0.0f};
  float orthoHalfH = 256.0f;
  float aspect = 1.0f;
  glm::mat4 invViewProj{1.0f};
  float renderDist = 2048.0f;
  float fogStart = 1500.0f;
  float fogEnd = 2000.0f;
  glm::vec3 horizonFog{0.75f, 0.85f, 1.0f};
  glm::vec3 zenith{0.47f, 0.66f, 1.0f};
  glm::vec3 sunDir{0.0f, 1.0f, 0.0f};
  glm::vec3 sunRight{1.0f, 0.0f, 0.0f};
  glm::vec3 sunUp{0.0f, 0.0f, 1.0f};
  uint32_t imgW = 3840;
  uint32_t imgH = 2160;
  uint32_t ssaa = 2;
  bool transparent = false;

  inline int32_t getSectionEntry(int32_t sx, int32_t sy, int32_t sz) const {
    return sectionGrid[static_cast<size_t>(sx) +
                       static_cast<size_t>(sz) * dimSecX +
                       static_cast<size_t>(sy) * strideY];
  }

  inline uint32_t readBrickVoxelFast(const RaymarchBrickMeta& m, int32_t lx, int32_t ly, int32_t lz) const {
    const uint32_t vIdx = static_cast<uint32_t>(lx) +
                          (static_cast<uint32_t>(lz) << 4u) +
                          (static_cast<uint32_t>(ly) << 8u);
    const uint32_t base = m.dataOffset;
    const uint32_t bpeLog2 = m.packInfo & 7u;
    if (bpeLog2 == 4u) {
      const uint32_t w = brickVoxels[static_cast<size_t>(base) + (vIdx >> 1u)];
      return (w >> ((vIdx & 1u) * 16u)) & 0xFFFFu;
    }
    const uint32_t palWords = m.packInfo >> 3u;
    const uint32_t perWordLog2 = 5u - bpeLog2;
    const uint32_t wordIdx = vIdx >> perWordLog2;
    const uint32_t lane = vIdx & ((1u << perWordLog2) - 1u);
    const uint32_t bitMask = (1u << (1u << bpeLog2)) - 1u;
    const uint32_t palIdx =
        (brickVoxels[static_cast<size_t>(base) + palWords + wordIdx] >> (lane << bpeLog2)) & bitMask;
    const uint32_t pw = brickVoxels[static_cast<size_t>(base) + (palIdx >> 1u)];
    return (pw >> ((palIdx & 1u) * 16u)) & 0xFFFFu;
  }

  inline uint32_t sampleWorldVoxelState(int32_t gx, int32_t gy, int32_t gz) const {
    if (gx < 0 || gy < 0 || gz < 0) return 0u;
    const int32_t sx = gx >> 4;
    const int32_t sy = gy >> 4;
    const int32_t sz = gz >> 4;
    if (sx >= static_cast<int32_t>(dimSecX) ||
        sy >= static_cast<int32_t>(dimSecY) ||
        sz >= static_cast<int32_t>(dimSecZ)) {
      return 0u;
    }
    const int32_t entry = getSectionEntry(sx, sy, sz);
    if (entry == 0) return 0u;
    if (entry < 0) return static_cast<uint32_t>(-(entry + 1));
    return readBrickVoxelFast(brickMeta[static_cast<uint32_t>(entry - 1)], gx & 15, gy & 15, gz & 15);
  }

  inline uint32_t sampleWorldLight(int32_t gx, int32_t gy, int32_t gz) const {
    if (!hasBrickLights) return 0xF0u;
    if (gx < 0 || gy < 0 || gz < 0) return 0xF0u;
    const int32_t sx = gx >> 4;
    const int32_t sy = gy >> 4;
    const int32_t sz = gz >> 4;
    if (sx >= static_cast<int32_t>(dimSecX) ||
        sy >= static_cast<int32_t>(dimSecY) ||
        sz >= static_cast<int32_t>(dimSecZ)) {
      return 0xF0u;
    }
    const int32_t entry = getSectionEntry(sx, sy, sz);
    if (entry <= 0) return 0xF0u;
    const uint32_t brickIdx = static_cast<uint32_t>(entry - 1);
    const uint32_t vIdx = static_cast<uint32_t>(gx & 15) +
                          (static_cast<uint32_t>(gz & 15) << 4u) +
                          (static_cast<uint32_t>(gy & 15) << 8u);
    const uint32_t word = brickLights[static_cast<size_t>(brickIdx) * 1024u + (vIdx >> 2u)];
    return (word >> ((vIdx & 3u) * 8u)) & 0xFFu;
  }

  inline bool isVoxelOccluding(int32_t gx, int32_t gy, int32_t gz) const {
    const uint32_t sid = sampleWorldVoxelState(gx, gy, gz);
    if (sid == 0u || sid >= blockCount) return false;
    return ((blocks[sid].meta >> 4u) & 1u) != 0u;
  }

  inline uint32_t getBlockFaceTex(uint32_t stateId, uint32_t dir) const {
    const uint32_t word = blocks[stateId].faceTex[dir >> 1u];
    return (word >> ((dir & 1u) * 16u)) & 0xFFFu;
  }

  inline glm::vec4 sampleTexGradExplicit(uint32_t texLayer, const glm::vec2& uv,
                                         const glm::vec2& dUdx, const glm::vec2& dUdy) const {
    if (texLayer >= texLayerCount || mipLevels == 0u) {
      return glm::vec4(1.0f);
    }
    const float rho2 = std::max(glm::dot(dUdx, dUdx), glm::dot(dUdy, dUdy));
    const float texSize = static_cast<float>(mipDim[0]);
    const float footprint = std::sqrt(rho2) * texSize;
    if (footprint <= 1.0f || mipLevels <= 1u) {
      return sampleMipNearest(texLayer, 0u, uv.x, uv.y);
    }
    const float maxLod = static_cast<float>(mipLevels - 1u);
    const float lod = std::clamp(std::log2(footprint), 0.0f, maxLod);
    const uint32_t m0 = static_cast<uint32_t>(lod);
    const uint32_t m1 = std::min(mipLevels - 1u, m0 + 1u);
    const float frac = lod - static_cast<float>(m0);
    const glm::vec4 c0 = (m0 == 0u) ? sampleMipNearest(texLayer, 0u, uv.x, uv.y)
                                    : sampleMipBilinear(texLayer, m0, uv.x, uv.y);
    if (frac <= 0.001f || m0 == m1) {
      return c0;
    }
    const glm::vec4 c1 = sampleMipBilinear(texLayer, m1, uv.x, uv.y);
    return glm::mix(c0, c1, frac);
  }

  inline glm::vec3 sampleLightmap(float blk01, float sky01) const {
    const float fx = std::clamp(blk01 * 16.0f - 0.5f, 0.0f, 15.0f);
    const float fy = std::clamp(sky01 * 16.0f - 0.5f, 0.0f, 15.0f);
    const uint32_t x0 = static_cast<uint32_t>(fx);
    const uint32_t y0 = static_cast<uint32_t>(fy);
    const uint32_t x1 = std::min(15u, x0 + 1u);
    const uint32_t y1 = std::min(15u, y0 + 1u);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const glm::vec3 c00 = lightmapRgb[y0 * 16u + x0];
    const glm::vec3 c10 = lightmapRgb[y0 * 16u + x1];
    const glm::vec3 c01 = lightmapRgb[y1 * 16u + x0];
    const glm::vec3 c11 = lightmapRgb[y1 * 16u + x1];
    return glm::mix(glm::mix(c00, c10, tx), glm::mix(c01, c11, tx), ty);
  }

  inline glm::vec4 sampleMipNearest(uint32_t texLayer, uint32_t mip, float u, float v) const {
    const uint32_t dim = mipDim[mip];
    const uint32_t mask = dim - 1u;
    const float fu = u - std::floor(u);
    const float fv = v - std::floor(v);
    const uint32_t tx = static_cast<uint32_t>(fu * static_cast<float>(dim)) & mask;
    const uint32_t ty = static_cast<uint32_t>(fv * static_cast<float>(dim)) & mask;
    const uint8_t* p = mipData[mip] + static_cast<size_t>(texLayer) * mipLayerStride[mip] +
                       (static_cast<size_t>(ty) * dim + tx) * 4u;
    constexpr float kInv255 = 1.0f / 255.0f;
    return glm::vec4(p[0] * kInv255, p[1] * kInv255, p[2] * kInv255, p[3] * kInv255);
  }

  inline glm::vec4 sampleMipBilinear(uint32_t texLayer, uint32_t mip, float u, float v) const {
    const uint32_t dim = mipDim[mip];
    if (dim <= 1u) {
      return sampleMipNearest(texLayer, mip, 0.0f, 0.0f);
    }
    const uint32_t mask = dim - 1u;
    const float fu = (u - std::floor(u)) * static_cast<float>(dim) - 0.5f;
    const float fv = (v - std::floor(v)) * static_cast<float>(dim) - 0.5f;
    const int32_t ix0 = static_cast<int32_t>(std::floor(fu));
    const int32_t iy0 = static_cast<int32_t>(std::floor(fv));
    const float fx = fu - static_cast<float>(ix0);
    const float fy = fv - static_cast<float>(iy0);
    const uint32_t x0 = static_cast<uint32_t>(ix0) & mask;
    const uint32_t y0 = static_cast<uint32_t>(iy0) & mask;
    const uint32_t x1 = (x0 + 1u) & mask;
    const uint32_t y1 = (y0 + 1u) & mask;

    const uint8_t* base = mipData[mip] + static_cast<size_t>(texLayer) * mipLayerStride[mip];
    const uint8_t* p00 = base + (static_cast<size_t>(y0) * dim + x0) * 4u;
    const uint8_t* p10 = base + (static_cast<size_t>(y0) * dim + x1) * 4u;
    const uint8_t* p01 = base + (static_cast<size_t>(y1) * dim + x0) * 4u;
    const uint8_t* p11 = base + (static_cast<size_t>(y1) * dim + x1) * 4u;

    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;
    constexpr float kInv255 = 1.0f / 255.0f;
    return glm::vec4(
        (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * kInv255,
        (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * kInv255,
        (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * kInv255,
        (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) * kInv255);
  }

  inline glm::vec4 samplePlaneTexGrad(uint32_t texLayer, const glm::vec2& uv,
                                      const glm::vec3& N, const glm::vec3& U, const glm::vec3& V,
                                      float tHit, const glm::vec3& rd,
                                      const glm::vec3& rdDx, const glm::vec3& rdDy,
                                      const glm::vec2& uvScale) const {
    if (texLayer >= texLayerCount || mipLevels == 0u) {
      return glm::vec4(1.0f);
    }
    const float rdn = glm::dot(rd, N);
    const float denom = (std::abs(rdn) < 1e-4f) ? ((rdn >= 0.0f) ? 1e-4f : -1e-4f) : rdn;
    const float distScale = orthographic ? 1.0f : tHit;
    const glm::vec3 dpDx = distScale * (rdDx - rd * (glm::dot(rdDx, N) / denom));
    const glm::vec3 dpDy = distScale * (rdDy - rd * (glm::dot(rdDy, N) / denom));
    const glm::vec2 dUdx = glm::clamp(glm::vec2(glm::dot(dpDx, U), glm::dot(dpDx, V)) * uvScale,
                                      glm::vec2(-8.0f), glm::vec2(8.0f));
    const glm::vec2 dUdy = glm::clamp(glm::vec2(glm::dot(dpDy, U), glm::dot(dpDy, V)) * uvScale,
                                      glm::vec2(-8.0f), glm::vec2(8.0f));

    // Match Vulkan nearest-mag / linear-mipmap-linear-min style:
    // Close-up (lod <= 0) stays pixel-crisp (Minecraft nearest), distant blends mips smoothly!
    const float rho2 = std::max(glm::dot(dUdx, dUdx), glm::dot(dUdy, dUdy));
    const float texSize = static_cast<float>(mipDim[0]);
    const float footprint = std::sqrt(rho2) * texSize;
    if (footprint <= 1.0f || mipLevels <= 1u) {
      return sampleMipNearest(texLayer, 0u, uv.x, uv.y);
    }
    const float maxLod = static_cast<float>(mipLevels - 1u);
    const float lod = std::clamp(std::log2(footprint), 0.0f, maxLod);
    const uint32_t m0 = static_cast<uint32_t>(lod);
    const uint32_t m1 = std::min(mipLevels - 1u, m0 + 1u);
    const float frac = lod - static_cast<float>(m0);
    const glm::vec4 c0 = (m0 == 0u) ? sampleMipNearest(texLayer, 0u, uv.x, uv.y)
                                    : sampleMipBilinear(texLayer, m0, uv.x, uv.y);
    if (frac <= 0.001f || m0 == m1) {
      return c0;
    }
    const glm::vec4 c1 = sampleMipBilinear(texLayer, m1, uv.x, uv.y);
    return glm::mix(c0, c1, frac);
  }

  inline glm::vec4 sampleBlockTexGrad(uint32_t texLayer, const glm::vec2& uv, uint32_t dir,
                                      float tHit, const glm::vec3& rd,
                                      const glm::vec3& rdDx, const glm::vec3& rdDy,
                                      const glm::vec2& uvScale) const {
    const glm::vec3 N(static_cast<float>(kNormals[dir][0]),
                      static_cast<float>(kNormals[dir][1]),
                      static_cast<float>(kNormals[dir][2]));
    return samplePlaneTexGrad(texLayer, uv, N, kCubeU[dir], kCubeV[dir],
                              tHit, rd, rdDx, rdDy, uvScale);
  }

  inline glm::vec3 evaluateSky(const glm::vec3& dir) const {
    if (frame->overrideSky) return glm::vec3(glm::unpackUnorm4x8(frame->backgroundRgba));
    const float up = std::clamp(dir.y, 0.0f, 1.0f);
    glm::vec3 skyCol = glm::mix(horizonFog, zenith, std::pow(up, 0.55f));
    if (dir.y < 0.0f) {
      skyCol = glm::mix(horizonFog, horizonFog * 0.72f, std::clamp(-dir.y * 4.0f, 0.0f, 1.0f));
    }

    const float sunDot = glm::dot(dir, sunDir);
    if (sunDot > 0.0f) {
      const float ux = std::abs(glm::dot(dir, sunRight));
      const float uy = std::abs(glm::dot(dir, sunUp));
      const float dSq = std::max(ux, uy);
      const float sunVis = smoothstepf(-0.08f, 0.12f, sunDir.y);
      if (dSq < 0.072f) {
        skyCol = glm::mix(skyCol, glm::vec3(1.0f, 0.97f, 0.84f), sunVis);
      } else if (dSq < 0.145f) {
        const float halo = 1.0f - (dSq - 0.072f) / 0.073f;
        skyCol += glm::vec3(0.32f, 0.25f, 0.14f) * (halo * halo) * sunVis;
      }
    } else {
      const float ux = std::abs(glm::dot(dir, sunRight));
      const float uy = std::abs(glm::dot(dir, sunUp));
      const float dSq = std::max(ux, uy);
      const float moonVis = smoothstepf(-0.08f, 0.12f, -sunDir.y);
      if (dSq < 0.055f) {
        skyCol = glm::mix(skyCol, glm::vec3(0.86f, 0.90f, 0.98f), moonVis * 0.9f);
      }
    }

    const float horizonBlend = 1.0f - smoothstepf(0.0f, 0.18f, std::abs(dir.y));
    return glm::mix(skyCol, horizonFog, horizonBlend * 0.65f);
  }

  static inline void resetTransMedia(TransState& ts) {
    ts.prevSid = 0u;
    ts.prevLayer = 0u;
    ts.medSigma = 0.0f;
  }

  static inline bool integrateMediumStep(float start, float dt, const glm::ivec3& exactVox, uint32_t hDir,
                                         uint32_t stateId, uint32_t layer,
                                         TransState& ts, HitInfo& outHit) {
    if (dt <= 0.0f || ts.medSigma <= 0.0f) {
      return false;
    }
    const float end=start+dt;
    auto integrate=[&](float to) {
      const float absorb=1.f-std::exp(-ts.medSigma*(to-start));
      ts.accum+=ts.remain*(ts.medRgb*absorb);
      ts.remain*=1.f-absorb;
      start=to;
    };
    if (ts.pending) ts.gather();
    while (!ts.details.empty() && ts.details.front().t<end && ts.remain>0.f) {
      integrate(std::max(start,ts.details.front().t));
      ts.blendUntil(start);
    }
    integrate(end);
    if (ts.remain < 0.03f) {
      outHit.hit = true;
      outHit.isCustomOrCross = false;
      outHit.isWater = false;
      outHit.t = ts.firstT;
      outHit.dir = hDir;
      outHit.stateId = stateId;
      outHit.vox = exactVox;
      outHit.localPos = glm::vec3(0.5f);
      outHit.albedo = glm::vec4(ts.medRgb, 1.0f);
      return true;
    }
    return false;
  }

  bool testCrossPlant(const glm::vec3& ro, const glm::vec3& rd,
                      const glm::vec3& rdDx, const glm::vec3& rdDy,
                      const glm::ivec3& gv, uint32_t stateId,
                      float tStart, float tEnd, HitInfo& best) const {
    const uint32_t texLayer = getBlockFaceTex(stateId, 0u);
    const uint32_t tintMode = (blocks[stateId].meta >> 6u) & 7u;
    const glm::vec3 tint = resolveTint(tintMode, 2u, 0xFFFFu);
    const glm::vec3 roL = ro - glm::vec3(gv);

    bool found = false;
    float bestLocalT = tEnd;
    constexpr float kInvCrossSpan = 1.0f / (kCrossMax - kCrossMin);
    const float tMinClamp = std::max(tStart - 1e-4f, 0.0f);

    const float denA = rd.x - rd.z;
    if (std::abs(denA) > 1e-6f) {
      const float t = (roL.z - roL.x) / denA;
      if (t >= tMinClamp && t <= bestLocalT) {
        const glm::vec3 p = roL + rd * t;
        if (p.x >= kCrossMin && p.x <= kCrossMax && p.y >= 0.0f && p.y <= 1.0f &&
            p.z >= kCrossMin && p.z <= kCrossMax) {
          const float u = std::clamp((p.x - kCrossMin) * kInvCrossSpan, 0.0f, 1.0f);
          const float v = std::clamp(1.0f - p.y, 0.0f, 1.0f);
          const glm::vec3 nA(0.70710678f, 0.0f, -0.70710678f);
          const glm::vec3 uA(0.5f * kInvCrossSpan, 0.0f, 0.5f * kInvCrossSpan);
          const glm::vec3 vA(0.0f, -1.0f, 0.0f);
          const glm::vec4 tex = samplePlaneTexGrad(texLayer, {u, v}, nA, uA, vA, t, rd, rdDx, rdDy, {1.0f, 1.0f});
          if (tex.a >= 0.5f) {
            bestLocalT = t;
            best.hit = true;
            best.isCustomOrCross = true;
            best.isWater = false;
            best.t = t;
            best.dir = 2u;
            best.stateId = stateId;
            best.vox = gv;
            best.localPos = glm::clamp(p, 0.0f, 1.0f);
            best.albedo = glm::vec4(glm::vec3(tex) * tint, tex.a);
            found = true;
          }
        }
      }
    }

    const float denB = rd.x + rd.z;
    if (std::abs(denB) > 1e-6f) {
      const float t = (1.0f - roL.x - roL.z) / denB;
      if (t >= tMinClamp && t <= bestLocalT) {
        const glm::vec3 p = roL + rd * t;
        if (p.x >= kCrossMin && p.x <= kCrossMax && p.y >= 0.0f && p.y <= 1.0f &&
            p.z >= kCrossMin && p.z <= kCrossMax) {
          const float u = std::clamp((p.x - kCrossMin) * kInvCrossSpan, 0.0f, 1.0f);
          const float v = std::clamp(1.0f - p.y, 0.0f, 1.0f);
          const glm::vec3 nB(0.70710678f, 0.0f, 0.70710678f);
          const glm::vec3 uB(0.5f * kInvCrossSpan, 0.0f, -0.5f * kInvCrossSpan);
          const glm::vec3 vB(0.0f, -1.0f, 0.0f);
          const glm::vec4 tex = samplePlaneTexGrad(texLayer, {u, v}, nB, uB, vB, t, rd, rdDx, rdDy, {1.0f, 1.0f});
          if (tex.a >= 0.5f) {
            bestLocalT = t;
            best.hit = true;
            best.isCustomOrCross = true;
            best.isWater = false;
            best.t = t;
            best.dir = 2u;
            best.stateId = stateId;
            best.vox = gv;
            best.localPos = glm::clamp(p, 0.0f, 1.0f);
            best.albedo = glm::vec4(glm::vec3(tex) * tint, tex.a);
            found = true;
          }
        }
      }
    }
    return found;
  }

#include "../shaders/fluid.glsl"

  bool testSimpleVoxel(const glm::vec3& ro, const glm::vec3& rd, const glm::vec3& invRd,
                    const glm::vec3& rdDx, const glm::vec3& rdDy,
                    const glm::ivec3& gv, uint32_t stateId,
                    float tVox, uint32_t entryDir, float tEnd,
                    TransState& ts, HitInfo& outHit) const {
    const auto& blk = blocks[stateId];
    const uint32_t meta = blk.meta;
    const uint32_t layer = meta & 0xFu;
    if (layer == 5u) {
      const bool cullSame = ((meta >> 5u) & 1u) != 0u;
      const bool sameMedium = (cullSame && stateId == ts.prevSid);
      if (sameMedium) {
        if (volumetricTrans) {
          const glm::ivec3 exactVox(glm::floor(ro + rd * (tVox + 1e-4f)));
          return integrateMediumStep(tVox, std::max(tEnd - tVox, 0.0f), exactVox, entryDir, stateId, layer, ts, outHit);
        }
        return false;
      }

      float tHit = tVox;
      uint32_t hDir = entryDir;
      ts.prevSid = stateId;
      ts.prevLayer = layer;

      const glm::vec3 hitWorld = ro + rd * tHit;
      const glm::vec3 pHit = hitWorld - glm::floor(hitWorld);
      const glm::vec2 uv = computeFaceUv(hDir, pHit);
      const uint32_t texLayer = getBlockFaceTex(stateId, hDir);
      const glm::vec4 tex = sampleBlockTexGrad(texLayer, uv, hDir, tHit, rd, rdDx, rdDy, {1.0f, 1.0f});
      const uint32_t tintMode = (meta >> 6u) & 7u;
      const glm::vec3 tint = resolveTint(tintMode, hDir, 0xFFFFu);
      const glm::vec3 rgb = glm::vec3(tex) * tint;

      const glm::ivec3 exactVox(glm::floor(hitWorld - glm::vec3(kNormals[hDir][0], kNormals[hDir][1], kNormals[hDir][2]) * 1e-3f));
      glm::vec3 lm;
      if (hasBrickLights) {
        uint32_t lightByte = sampleWorldLight(exactVox.x + kNormals[hDir][0],
                                              exactVox.y + kNormals[hDir][1],
                                              exactVox.z + kNormals[hDir][2]);
        lm = sampleLightmap((static_cast<float>(lightByte & 0xFu) + 0.5f) / 16.0f,
                            (static_cast<float>(lightByte >> 4u) + 0.5f) / 16.0f);
      } else {
        lm = lightmapRgb[15u * 16u + 0u];
      }

      const float a = std::clamp(tex.a, 0.12f, 0.88f);
      ts.blendUntil(tHit);
      if (ts.firstT < 0.0f) ts.firstT = tHit;
      const float shade = kDirShade[hDir];

      if (!volumetricTrans) {
        ts.accum += ts.remain * (rgb * lm * shade * a);
        ts.remain *= (1.0f - a);
        if (ts.remain >= 0.05f) return false;
        outHit.hit = true;
        outHit.isCustomOrCross = false;
        outHit.isWater = false;
        outHit.t = ts.firstT;
        outHit.dir = hDir;
        outHit.stateId = stateId;
        outHit.vox = exactVox;
        outHit.localPos = pHit;
        outHit.albedo = glm::vec4(rgb, a);
        return true;
      }

      if (tHit > 1e-4f) {
        const float aSurf = (a * 0.35f);
        ts.accum += ts.remain * (rgb * lm * shade * aSurf);
        ts.remain *= (1.0f - aSurf);
      }
      ts.medRgb = rgb * lm;
      ts.medSigma = (meta & kBlockFlagStainedGlass) ? mediumAbsorption()
                                                   : std::clamp(a * 0.38f, 0.08f, 0.45f);
      return integrateMediumStep(tHit, std::max(tEnd - tHit, 0.0f), exactVox, hDir, stateId, layer, ts, outHit);
    }

    if (layer == 2u) {
      const bool cullSame = ((meta >> 5u) & 1u) != 0u;
      if (cullSame &&
          sampleWorldVoxelState(gv.x + kNormals[entryDir][0],
                                gv.y + kNormals[entryDir][1],
                                gv.z + kNormals[entryDir][2]) == stateId) {
        return false;
      }
    }

    const glm::vec3 hitWorld = ro + rd * tVox;
    const glm::vec3 pHit = hitWorld - glm::floor(hitWorld);
    const glm::vec2 uv = computeFaceUv(entryDir, pHit);
    const uint32_t texLayer = getBlockFaceTex(stateId, entryDir);
    const glm::vec4 tex = sampleBlockTexGrad(texLayer, uv, entryDir, tVox, rd, rdDx, rdDy, {1.0f, 1.0f});

    if (layer == 2u && tex.a < 0.5f) {
      resetTransMedia(ts);
      return false;
    }

    const uint32_t tintMode = (meta >> 6u) & 7u;
    const glm::vec3 tint = resolveTint(tintMode, entryDir, 0xFFFFu);
    glm::vec3 rgb;
    if (tintMode == 4u && entryDir != 2u && entryDir != 3u) {
      uint32_t ovTex = (meta >> 9u) & 0xFFFu;
      if (ovTex == 0u) ovTex = texLayer + 1u;
      const glm::vec4 ov = sampleBlockTexGrad(ovTex, uv, entryDir, tVox, rd, rdDx, rdDy, {1.0f, 1.0f});
      rgb = glm::mix(glm::vec3(tex), glm::vec3(ov) * glm::vec3(0.486f, 0.741f, 0.420f), ov.a);
    } else {
      rgb = glm::vec3(tex) * tint;
    }

    const glm::ivec3 exactVox(glm::floor(hitWorld - glm::vec3(kNormals[entryDir][0], kNormals[entryDir][1], kNormals[entryDir][2]) * 1e-3f));
    resetTransMedia(ts);

    outHit.hit = true;
    outHit.isCustomOrCross = false;
    outHit.isWater = false;
    outHit.t = tVox;
    outHit.dir = entryDir;
    outHit.stateId = stateId;
    outHit.vox = exactVox;
    outHit.localPos = pHit;
    outHit.albedo = glm::vec4(rgb, tex.a);
    return true;
  }

  bool testVoxelHit(const glm::vec3& ro, const glm::vec3& rd, const glm::vec3& invRd,
                    const glm::vec3& rdDx, const glm::vec3& rdDy,
                    const glm::ivec3& gv, uint32_t stateId,
                    float tVox, uint32_t entryDir, float tEnd,
                    TransState& ts, HitInfo& outHit) const {
    if (stateId >= blockCount) {
      resetTransMedia(ts);
      return false;
    }
    const BlockRenderInfo& blk = blocks[stateId];
    const uint32_t meta = blk.meta;
    const uint32_t layer = meta & 0xFu;
    if (layer == 0u) {
      resetTransMedia(ts);
      return false;
    }

    const uint32_t qCount = blk.bakedQuadCount;
    if (qCount > 0u || layer == 4u) {
      const uint32_t qOff = blk.bakedQuadOffset;
      const glm::vec3 roL = ro - glm::vec3(gv);
      const bool cullSame = ((meta >> 5u) & 1u) != 0u;
      float bestT = 1e30f;
      bool gotHit = false;
      bool bestIsTrans = false;
      HitInfo candHit{};

      // Reject the model only, never a waterlogged voxel's fluid.
      const auto count = qCount && models[stateId].intersects(roL,rd,invRd) ? qCount : 0u;
      const bool axial = (meta & kBlockFlagAxisModel) != 0;
      const bool masked = axial && count >= 4 && count <= 64;
      uint64_t remaining = 0;
      if (masked) {
        auto word = [&](uint32_t start) -> uint64_t {
          const auto* f=bakedQuads+qOff+start;
          return (rd.x<0 ? f[0].boundsMin : f[0].boundsMax) |
                 (rd.y<0 ? f[1].boundsMin : f[1].boundsMax) |
                 (rd.z<0 ? f[2].boundsMin : f[2].boundsMax);
        };
        remaining=word(1);
        if (count>32) remaining|=word(4)<<32;
      }
      for (uint32_t index=0; index<count; ++index) {
        uint32_t qi=index;
        if (masked) {
          if (!remaining) break;
          qi=std::countr_zero(remaining); // Keep original order for coplanar faces.
          remaining&=remaining-1;
        }
        const BakedQuadGpu& q = bakedQuads[qOff + qi];
        const uint32_t qMeta = q.meta;
        const glm::vec3 p0(q.pos[0][0], q.pos[0][1], q.pos[0][2]);
        const glm::vec3 p1(q.pos[1][0], q.pos[1][1], q.pos[1][2]);
        const glm::vec3 p3(q.pos[3][0], q.pos[3][1], q.pos[3][2]);
        const glm::vec3 e1 = p1 - p0;
        const glm::vec3 e2 = p3 - p0;
        glm::vec3 nRaw(0.f),pHit;
        float invN2,denom,tHit,a,b;
        if (axial) {
          // Preserve the original area factors, face order and tolerances.
          // Dividing by rd[n] directly changes rounding at shared edges.
          const unsigned n=(qMeta>>12)&3u, u=(n+1)%3, v=(n+2)%3;
          const auto plane=planes[qOff+qi];
          denom=rd[n]*plane.area;
          if (denom >= -1e-7f) continue;
          tHit=((p0[n]-roL[n])*plane.area)/denom;
          if (tHit < 0.f || tHit >= bestT) continue;
          pHit=roL+rd*tHit;
          const auto h=pHit-p0;
          nRaw[n]=plane.area;
          invN2=plane.invN2;
          a=((h[u]*e2[v]-h[v]*e2[u])*plane.area)*invN2;
          b=((e1[u]*h[v]-e1[v]*h[u])*plane.area)*invN2;
        } else {
          nRaw=glm::cross(e1,e2);
          const float n2=glm::dot(nRaw,nRaw);
          if (n2 < 1e-10f) continue;
          denom=glm::dot(rd,nRaw);
          if (denom >= -1e-7f) continue;
          tHit=glm::dot(p0-roL,nRaw)/denom;
          if (tHit < 0.f || tHit >= bestT) continue;
          pHit=roL+rd*tHit;
          const auto h=pHit-p0;
          invN2=1.f/n2;
          a=glm::dot(glm::cross(h,e2),nRaw)*invN2;
          b=glm::dot(glm::cross(e1,h),nRaw)*invN2;
        }
        if (a < -1e-4f || a > 1.0001f || b < -1e-4f || b > 1.0001f) continue;
        const uint32_t cullFace = qMeta & 7u;
        if (cullFace < 6u) {
          const uint32_t nbSid = sampleWorldVoxelState(
              gv.x + kNormals[cullFace][0],
              gv.y + kNormals[cullFace][1],
              gv.z + kNormals[cullFace][2]);
          if (nbSid != 0u && nbSid < blockCount &&
              ((((blocks[nbSid].meta >> 4u) & 1u) != 0u) || (cullSame && nbSid == stateId))) {
            continue;
          }
        }

        a = std::clamp(a, 0.0f, 1.0f);
        b = std::clamp(b, 0.0f, 1.0f);

        const glm::vec2 uv0(q.uv[0][0], q.uv[0][1]);
        const glm::vec2 uv1(q.uv[1][0], q.uv[1][1]);
        const glm::vec2 uv2(q.uv[2][0], q.uv[2][1]);
        const glm::vec2 uv3(q.uv[3][0], q.uv[3][1]);
        const glm::vec2 uv = glm::mix(glm::mix(uv0, uv1, a), glm::mix(uv3, uv2, a), b);

        const float distScale = orthographic ? 1.0f : tHit;
        const glm::vec3 dpDx = distScale * (rdDx - rd * (glm::dot(rdDx, nRaw) / denom));
        const glm::vec3 dpDy = distScale * (rdDy - rd * (glm::dot(rdDy, nRaw) / denom));
        const glm::vec3 gradA = glm::cross(e2, nRaw) * invN2;
        const glm::vec3 gradB = glm::cross(nRaw, e1) * invN2;
        const glm::vec2 dUvDa = uv1 - uv0;
        const glm::vec2 dUvDb = uv3 - uv0;
        const glm::vec2 dUdx = glm::clamp(dUvDa * glm::dot(dpDx, gradA) + dUvDb * glm::dot(dpDx, gradB),
                                          glm::vec2(-8.0f), glm::vec2(8.0f));
        const glm::vec2 dUdy = glm::clamp(dUvDa * glm::dot(dpDy, gradA) + dUvDb * glm::dot(dpDy, gradB),
                                          glm::vec2(-8.0f), glm::vec2(8.0f));
        const glm::vec4 tex = sampleTexGradExplicit(q.texLayer, uv, dUdx, dUdy);

        const uint32_t rPass = (qMeta >> 6u) & 3u;
        const bool isCutout = (rPass == 1u);
        const bool isTransQuad = (rPass == 2u);
        if (isCutout && tex.a < 0.5f) continue;
        if (isTransQuad && tex.a < 0.02f) continue;

        const uint32_t shadeDir = (qMeta >> 3u) & 7u;
        const uint32_t tMode = (qMeta >> 8u) & 7u;
        const uint32_t fixTint = qMeta >> 16u;
        const glm::vec3 tint = resolveTint(tMode, std::min(shadeDir, 5u), fixTint);

        bestT = tHit;
        gotHit = true;
        bestIsTrans = isTransQuad;
        candHit.hit = true;
        candHit.isCustomOrCross = true;
        candHit.disableAo = (qMeta & (1u << 11u)) == 0u;
        candHit.isWater = false;
        candHit.t = tHit;
        candHit.dir = shadeDir;
        candHit.stateId = stateId;
        candHit.vox = gv;
        candHit.localPos = glm::clamp(pHit, 0.0f, 1.0f);
        candHit.albedo = glm::vec4(glm::vec3(tex) * tint, tex.a);
      }
      if ((blocks[stateId].fluidData & 0xf000u) != 0u &&
          traceFluid(gv, stateId, ro, rd, rdDx, rdDy, tVox, tEnd, entryDir, bestT,
                     volumetricTrans, ts, outHit)) return true;
      if (!gotHit) return false;
      if (bestIsTrans) {
        if (cullSame && stateId == ts.prevSid && candHit.t <= tVox + 1e-4f) {
          return false;
        }
        if (candHit.albedo.a < 0.98f) {
          ts.prevSid = stateId;
          ts.prevLayer = layer;
          const uint32_t normDir = std::min(candHit.dir, 5u);
          glm::vec3 lm;
          if (hasBrickLights) {
            const uint32_t selfL = sampleWorldLight(gv.x, gv.y, gv.z);
            const uint32_t frontL = sampleWorldLight(
                gv.x + kNormals[normDir][0],
                gv.y + kNormals[normDir][1],
                gv.z + kNormals[normDir][2]);
            const uint32_t lb = (std::max(selfL >> 4u, frontL >> 4u) << 4u) |
                                std::max(selfL & 0xFu, frontL & 0xFu);
            lm = sampleLightmap((static_cast<float>(lb & 0xFu) + 0.5f) / 16.0f,
                                (static_cast<float>(lb >> 4u) + 0.5f) / 16.0f);
          } else {
            lm = lightmapRgb[15u * 16u + 0u];
          }
          const float a = std::clamp(candHit.albedo.a, 0.02f, 0.98f);
          ts.blendUntil(candHit.t);
          if (ts.firstT < 0.0f) ts.firstT = candHit.t;
          const float shade = (candHit.dir < 6u) ? kDirShade[candHit.dir] : 1.0f;
          ts.accum += ts.remain * (glm::vec3(candHit.albedo) * lm * shade * a);
          ts.remain *= (1.0f - a);
          if (ts.remain >= 0.05f) return false;
          outHit = candHit;
          outHit.t = ts.firstT;
          return true;
        }
      }
      resetTransMedia(ts);
      outHit = candHit;
      return true;
    }

    if (layer == 3u) {
      if (testCrossPlant(ro, rd, rdDx, rdDy, gv, stateId, tVox, tEnd, outHit)) {
        resetTransMedia(ts);
        return true;
      }
      resetTransMedia(ts);
      return false;
    }

    return testSimpleVoxel(ro, rd, invRd, rdDx, rdDy, gv, stateId, tVox, entryDir, tEnd, ts, outHit);
  }

  bool marchBrickSub(const glm::vec3& ro, const glm::vec3& rd, const glm::vec3& invRd,
                     const glm::vec3& rdDx, const glm::vec3& rdDy,
                     const glm::ivec3& stepSign, const glm::ivec3& posStep,
                     const glm::vec3& tDeltaVox,
                     const glm::ivec3& sec, const glm::ivec3& sub,
                     bool isUniformCustom, uint32_t uniformSid, const RaymarchBrickMeta* metaPtr,
                     float tSubStart, float tSubEnd, uint32_t subEntryDir,
                     TransState& ts, HitInfo& outHit) const {
    const glm::ivec3 minV = sub * 4;
    const glm::ivec3 maxV = minV + 4;
    const glm::ivec3 secOrigin = sec * 16;
    const glm::vec3 pLocal = (ro + rd * (tSubStart + 1e-4f)) - glm::vec3(secOrigin);
    glm::ivec3 vox = glm::clamp(glm::ivec3(glm::floor(pLocal)), minV, maxV - 1);
    glm::vec3 tMaxVox = (glm::vec3(secOrigin + vox + posStep) - ro) * invRd;
    float tCur = tSubStart;
    uint32_t dir = subEntryDir;

    for (int i = 0; i < 12; ++i) {
      const float tNext = std::min(std::min(tMaxVox.x, std::min(tMaxVox.y, tMaxVox.z)), tSubEnd);
      const uint32_t sid = isUniformCustom ? uniformSid : readBrickVoxelFast(*metaPtr, vox.x, vox.y, vox.z);
      if (sid != 0u) {
        if (testVoxelHit(ro, rd, invRd, rdDx, rdDy, secOrigin + vox, sid, tCur, dir, tNext, ts, outHit)) {
          return true;
        }
      } else {
        resetTransMedia(ts);
      }
      if (tMaxVox.x <= tMaxVox.y && tMaxVox.x <= tMaxVox.z) {
        tCur = tMaxVox.x;
        tMaxVox.x += tDeltaVox.x;
        vox.x += stepSign.x;
        dir = (stepSign.x > 0) ? 1u : 0u;
      } else if (tMaxVox.y <= tMaxVox.z) {
        tCur = tMaxVox.y;
        tMaxVox.y += tDeltaVox.y;
        vox.y += stepSign.y;
        dir = (stepSign.y > 0) ? 3u : 2u;
      } else {
        tCur = tMaxVox.z;
        tMaxVox.z += tDeltaVox.z;
        vox.z += stepSign.z;
        dir = (stepSign.z > 0) ? 5u : 4u;
      }
      if (vox.x < minV.x || vox.y < minV.y || vox.z < minV.z ||
          vox.x >= maxV.x || vox.y >= maxV.y || vox.z >= maxV.z) {
        break;
      }
    }
    return false;
  }

  bool marchBrick(const glm::vec3& ro, const glm::vec3& rd, const glm::vec3& invRd,
                  const glm::vec3& rdDx, const glm::vec3& rdDy,
                  const glm::ivec3& stepSign, const glm::ivec3& posStep,
                  const glm::vec3& tDeltaSub, const glm::vec3& tDeltaVox,
                  const glm::ivec3& sec, int32_t entry,
                  float tSecStart, float tSecEnd, uint32_t secEntryDir,
                  TransState& ts, HitInfo& outHit) const {
    const bool isUniformCustom = (entry < 0);
    const uint32_t uniformSid = isUniformCustom ? static_cast<uint32_t>(-(entry + 1)) : 0u;
    const RaymarchBrickMeta* metaPtr = isUniformCustom ? nullptr : &brickMeta[static_cast<uint32_t>(entry - 1)];
    const uint64_t mask = isUniformCustom
                              ? ~0ULL
                              : (static_cast<uint64_t>(metaPtr->maskLo) |
                                 (static_cast<uint64_t>(metaPtr->maskHi) << 32u));
    if (mask == 0ULL) {
      resetTransMedia(ts);
      return false;
    }

    const auto spans = media ? media[sec.x + sec.z*dimSecX + sec.y*strideY] : MediumMasks{};
    const glm::ivec3 secOrigin = sec * 16;
    const glm::vec3 pLocal = (ro + rd * (tSecStart + 1e-4f)) - glm::vec3(secOrigin);
    glm::ivec3 sub = glm::clamp(glm::ivec3(glm::floor(pLocal * 0.25f)), glm::ivec3(0), glm::ivec3(3));
    glm::vec3 tMaxSub = (glm::vec3(secOrigin + (sub + posStep) * 4) - ro) * invRd;
    float tCur = tSecStart;
    uint32_t dir = secEntryDir;

    for (int i = 0; i < 12; ++i) {
      const float tNext = std::min(std::min(tMaxSub.x, std::min(tMaxSub.y, tMaxSub.z)), tSecEnd);
      const uint32_t bit = static_cast<uint32_t>(sub.x) + static_cast<uint32_t>(sub.z) * 4u +
                           static_cast<uint32_t>(sub.y) * 16u;
      const uint64_t flag = uint64_t(1) << bit;
      if (!(mask & flag)) {
        resetTransMedia(ts);
      } else if (tNext > tCur && (spans.water & flag) &&
          (!volumetricTrans || !hasBrickLights || mediumSigma == 0.f)) {
        resetTransMedia(ts);
        if (volumetricTrans) absorbWater(secOrigin + sub*4, tCur, tNext-tCur, ts);
      } else {
        const bool glass = tNext > tCur && (spans.glass & flag) && ts.prevSid &&
                           readBrickVoxelFast(*metaPtr, sub.x*4, sub.y*4, sub.z*4) == ts.prevSid;
        if ((!glass || !skipGlassSpan(tNext-tCur, volumetricTrans, ts)) &&
            marchBrickSub(ro, rd, invRd, rdDx, rdDy, stepSign, posStep, tDeltaVox,
                          sec, sub, isUniformCustom, uniformSid, metaPtr,
                          tCur, tNext, dir, ts, outHit)) {
          return true;
        }
      }
      if (tMaxSub.x <= tMaxSub.y && tMaxSub.x <= tMaxSub.z) {
        tCur = tMaxSub.x;
        tMaxSub.x += tDeltaSub.x;
        sub.x += stepSign.x;
        dir = (stepSign.x > 0) ? 1u : 0u;
      } else if (tMaxSub.y <= tMaxSub.z) {
        tCur = tMaxSub.y;
        tMaxSub.y += tDeltaSub.y;
        sub.y += stepSign.y;
        dir = (stepSign.y > 0) ? 3u : 2u;
      } else {
        tCur = tMaxSub.z;
        tMaxSub.z += tDeltaSub.z;
        sub.z += stepSign.z;
        dir = (stepSign.z > 0) ? 5u : 4u;
      }
      if (sub.x < 0 || sub.y < 0 || sub.z < 0 || sub.x >= 4 || sub.y >= 4 || sub.z >= 4) {
        break;
      }
    }
    return false;
  }

  float traceShadowRay(const glm::vec3& ro, const glm::ivec3& ignoreVox) const {
    const glm::vec3 safeRd(
        std::abs(sunDir.x) < 1e-6f ? (sunDir.x >= 0.0f ? 1e-6f : -1e-6f) : sunDir.x,
        std::abs(sunDir.y) < 1e-6f ? (sunDir.y >= 0.0f ? 1e-6f : -1e-6f) : sunDir.y,
        std::abs(sunDir.z) < 1e-6f ? (sunDir.z >= 0.0f ? 1e-6f : -1e-6f) : sunDir.z);
    const glm::vec3 invRd = 1.0f / safeRd;
    const glm::vec3 worldMax(dimSecX * 16.0f, dimSecY * 16.0f, dimSecZ * 16.0f);
    if (ro.x < 0.0f || ro.y < 0.0f || ro.z < 0.0f ||
        ro.x >= worldMax.x || ro.y >= worldMax.y || ro.z >= worldMax.z) {
      return 1.0f;
    }

    const glm::ivec3 stepSign(sunDir.x >= 0.0f ? 1 : -1,
                              sunDir.y >= 0.0f ? 1 : -1,
                              sunDir.z >= 0.0f ? 1 : -1);
    const glm::ivec3 posStep(stepSign.x > 0 ? 1 : 0, stepSign.y > 0 ? 1 : 0, stepSign.z > 0 ? 1 : 0);
    const glm::vec3 tDeltaSec = glm::abs(invRd) * 16.0f;
    const glm::vec3 tDeltaSub = glm::abs(invRd) * 4.0f;
    const glm::vec3 tDeltaVox = glm::abs(invRd);

    glm::ivec3 sec = glm::clamp(glm::ivec3(glm::floor(ro / 16.0f)),
                                glm::ivec3(0),
                                glm::ivec3(static_cast<int32_t>(dimSecX) - 1,
                                           static_cast<int32_t>(dimSecY) - 1,
                                           static_cast<int32_t>(dimSecZ) - 1));
    glm::vec3 tMaxSec = (glm::vec3((sec + posStep) * 16) - ro) * invRd;
    float tCur = 0.0f;

    for (int s = 0; s < 64; ++s) {
      int32_t entry = getSectionEntry(sec.x, sec.y, sec.z);
      if (entry < 0) {
        const uint32_t uSid = static_cast<uint32_t>(-(entry + 1));
        if (uSid < blockCount) {
          const uint32_t uLay = blocks[uSid].meta & 0xFu;
          if (blocks[uSid].bakedQuadCount == 0u) {
            if (uLay == 1u || uLay == 2u) return 0.0f;
            entry = 0;
          }
        }
      }
      if (entry != 0) {
        const RaymarchBrickMeta* metaPtr = (entry > 0) ? &brickMeta[static_cast<uint32_t>(entry - 1)] : nullptr;
        const uint64_t mask = (entry > 0)
                                  ? (static_cast<uint64_t>(metaPtr->maskLo) |
                                     (static_cast<uint64_t>(metaPtr->maskHi) << 32u))
                                  : ~0ULL;
        if (mask != 0ULL) {
          const glm::ivec3 secOrigin = sec * 16;
          const glm::vec3 pL = (ro + sunDir * (tCur + 1e-4f)) - glm::vec3(secOrigin);
          glm::ivec3 sub = glm::clamp(glm::ivec3(glm::floor(pL * 0.25f)), glm::ivec3(0), glm::ivec3(3));
          glm::vec3 tMaxSub = (glm::vec3(secOrigin + (sub + posStep) * 4) - ro) * invRd;
          float tSubCur = tCur;
          for (int si = 0; si < 12; ++si) {
            const uint32_t bit = static_cast<uint32_t>(sub.x) + static_cast<uint32_t>(sub.z) * 4u +
                                 static_cast<uint32_t>(sub.y) * 16u;
            if (((mask >> bit) & 1ULL) != 0ULL) {
              const glm::ivec3 minV = sub * 4;
              const glm::ivec3 maxV = minV + 4;
              const glm::vec3 pvL = (ro + sunDir * (tSubCur + 1e-4f)) - glm::vec3(secOrigin);
              glm::ivec3 vox = glm::clamp(glm::ivec3(glm::floor(pvL)), minV, maxV - 1);
              glm::vec3 tMaxVox = (glm::vec3(secOrigin + vox + posStep) - ro) * invRd;
              for (int vi = 0; vi < 12; ++vi) {
                const uint32_t sid = (entry > 0)
                                         ? readBrickVoxelFast(*metaPtr, vox.x, vox.y, vox.z)
                                         : static_cast<uint32_t>(-(entry + 1));
                if (sid != 0u && sid < blockCount) {
                  const glm::ivec3 gv = secOrigin + vox;
                  if (gv != ignoreVox) {
                    const uint32_t lay = blocks[sid].meta & 0xFu;
                    if (lay == 1u || lay == 2u) {
                      return 0.0f;
                    }
                  }
                }
                if (tMaxVox.x <= tMaxVox.y && tMaxVox.x <= tMaxVox.z) {
                  tMaxVox.x += tDeltaVox.x;
                  vox.x += stepSign.x;
                } else if (tMaxVox.y <= tMaxVox.z) {
                  tMaxVox.y += tDeltaVox.y;
                  vox.y += stepSign.y;
                } else {
                  tMaxVox.z += tDeltaVox.z;
                  vox.z += stepSign.z;
                }
                if (vox.x < minV.x || vox.y < minV.y || vox.z < minV.z ||
                    vox.x >= maxV.x || vox.y >= maxV.y || vox.z >= maxV.z) {
                  break;
                }
              }
            }
            if (tMaxSub.x <= tMaxSub.y && tMaxSub.x <= tMaxSub.z) {
              tSubCur = tMaxSub.x;
              tMaxSub.x += tDeltaSub.x;
              sub.x += stepSign.x;
            } else if (tMaxSub.y <= tMaxSub.z) {
              tSubCur = tMaxSub.y;
              tMaxSub.y += tDeltaSub.y;
              sub.y += stepSign.y;
            } else {
              tSubCur = tMaxSub.z;
              tMaxSub.z += tDeltaSub.z;
              sub.z += stepSign.z;
            }
            if (sub.x < 0 || sub.y < 0 || sub.z < 0 || sub.x >= 4 || sub.y >= 4 || sub.z >= 4) {
              break;
            }
          }
        }
      }
      if (tMaxSec.x <= tMaxSec.y && tMaxSec.x <= tMaxSec.z) {
        tCur = tMaxSec.x;
        tMaxSec.x += tDeltaSec.x;
        sec.x += stepSign.x;
      } else if (tMaxSec.y <= tMaxSec.z) {
        tCur = tMaxSec.y;
        tMaxSec.y += tDeltaSec.y;
        sec.y += stepSign.y;
      } else {
        tCur = tMaxSec.z;
        tMaxSec.z += tDeltaSec.z;
        sec.z += stepSign.z;
      }
      if (sec.x < 0 || sec.y < 0 || sec.z < 0 ||
          sec.x >= static_cast<int32_t>(dimSecX) ||
          sec.y >= static_cast<int32_t>(dimSecY) ||
          sec.z >= static_cast<int32_t>(dimSecZ)) {
        break;
      }
    }
    return 1.0f;
  }

  inline void evalCornerAoLight(const glm::ivec3& front, const glm::ivec3& t1, const glm::ivec3& t2,
                                uint32_t selfLight, float& outAo, float& outBlk, float& outSky) const {
    const bool o1 = isVoxelOccluding(front.x + t1.x, front.y + t1.y, front.z + t1.z);
    const bool o2 = isVoxelOccluding(front.x + t2.x, front.y + t2.y, front.z + t2.z);
    const bool oCr = (o1 && o2) ? true : isVoxelOccluding(front.x + t1.x + t2.x, front.y + t1.y + t2.y, front.z + t1.z + t2.z);
    const uint32_t aoIdx = (o1 && o2) ? 0u : (3u - (o1 ? 1u : 0u) - (o2 ? 1u : 0u) - (oCr ? 1u : 0u));
    outAo = kAoTable[aoIdx];
    if (!hasBrickLights) {
      outBlk = 0.0f;
      outSky = 15.0f;
      return;
    }
    const uint32_t l0 = sampleWorldLight(front.x, front.y, front.z);
    const uint32_t l1 = o1 ? l0 : sampleWorldLight(front.x + t1.x, front.y + t1.y, front.z + t1.z);
    const uint32_t l2 = o2 ? l0 : sampleWorldLight(front.x + t2.x, front.y + t2.y, front.z + t2.z);
    const uint32_t lCr = (o1 && o2) ? l0 : (oCr ? l0 : sampleWorldLight(front.x + t1.x + t2.x, front.y + t1.y + t2.y, front.z + t1.z + t2.z));
    const float skyAvg = static_cast<float>((l0 >> 4u) + (l1 >> 4u) + (l2 >> 4u) + (lCr >> 4u)) * 0.25f;
    const float blkAvg = static_cast<float>((l0 & 0xFu) + (l1 & 0xFu) + (l2 & 0xFu) + (lCr & 0xFu)) * 0.25f;
    outSky = std::max(skyAvg, static_cast<float>(selfLight >> 4u));
    outBlk = std::max(blkAvg, static_cast<float>(selfLight & 0xFu));
  }

  // The four corners are constant for a face during this frame. Cache them
  // per worker; interpolation is still performed at each sample position.
  struct FaceLight {
    glm::ivec3 voxel{};
    uint32_t dir=UINT32_MAX, floor=0;
    float ao[4]{},block[4]{},sky[4]{};
  };
  mutable std::array<FaceLight,16> faces{};

  inline void computeVanillaAoAndLight(const HitInfo& hit, float& outAo, glm::vec2& outLight) const {
    const uint32_t selfL = hasBrickLights ? sampleWorldLight(hit.vox.x, hit.vox.y, hit.vox.z) : 0xF0u;
    if (hit.dir >= 6u) {
      outAo = 1.0f;
      if (!hasBrickLights) {
        outLight = {0.5f / 16.0f, 15.5f / 16.0f};
      } else {
        outLight = {(static_cast<float>(selfL & 0xFu) + 0.5f) / 16.0f,
                    (static_cast<float>(selfL >> 4u) + 0.5f) / 16.0f};
      }
      return;
    }
    const glm::ivec3 n(kNormals[hit.dir][0], kNormals[hit.dir][1], kNormals[hit.dir][2]);
    const glm::ivec3 front = hit.vox + n;

    if (hit.disableAo) {
      outAo = 1.0f;
      const auto f = hasBrickLights ? sampleWorldLight(front.x, front.y, front.z) : selfL;
      outLight = {(std::max(selfL & 15u, f & 15u) + 0.5f) / 16.0f,
                  (std::max(selfL >> 4u, f >> 4u) + 0.5f) / 16.0f};
      return;
    }
    if (!hasBrickLights && hit.isWater) {
      outAo = 1.0f;
      outLight = {0.5f / 16.0f, 15.5f / 16.0f};
      return;
    }

    glm::ivec3 axisU, axisV;
    float fu, fv;
    if (hit.dir < 2u) {
      axisU = {0, 1, 0};
      axisV = {0, 0, 1};
      fu = hit.localPos.y;
      fv = hit.localPos.z;
    } else if (hit.dir < 4u) {
      axisU = {1, 0, 0};
      axisV = {0, 0, 1};
      fu = hit.localPos.x;
      fv = hit.localPos.z;
    } else {
      axisU = {1, 0, 0};
      axisV = {0, 1, 0};
      fu = hit.localPos.x;
      fv = hit.localPos.y;
    }

    const bool smoothLight = hasBrickLights && !hit.isCustomOrCross;
    const uint32_t selfFloor = hit.isCustomOrCross ? selfL : 0u;

    const auto v=glm::uvec3(hit.vox);
    auto& face=faces[(v.x+v.y*3u+v.z*7u+hit.dir*5u)&15u];
    if (face.dir!=hit.dir || face.voxel!=hit.vox || face.floor!=selfFloor) {
      face.dir=hit.dir;
      face.voxel=hit.vox;
      face.floor=selfFloor;
      for (unsigned i=0;i<4;++i)
        evalCornerAoLight(front, (i&1) ? axisU : -axisU, (i&2) ? axisV : -axisV,
                          selfFloor, face.ao[i], face.block[i], face.sky[i]);
    }
    auto interpolate=[&](const float* x) {
      return glm::mix(glm::mix(x[0],x[1],fu),glm::mix(x[2],x[3],fu),fv);
    };
    outAo=interpolate(face.ao);
    if (!hasBrickLights) {
      outLight = {0.5f / 16.0f, 15.5f / 16.0f};
    } else if (!smoothLight) {
      const uint32_t fl = sampleWorldLight(front.x, front.y, front.z);
      const float blk = static_cast<float>(std::max(selfL & 0xFu, fl & 0xFu));
      const float sky = static_cast<float>(std::max(selfL >> 4u, fl >> 4u));
      outLight = {(blk + 0.5f) / 16.0f, (sky + 0.5f) / 16.0f};
    } else {
      const float blk = interpolate(face.block);
      const float sky = interpolate(face.sky);
      outLight = {(blk + 0.5f) / 16.0f, (sky + 0.5f) / 16.0f};
    }
  }

  inline glm::vec3 rayDirForUv(float u, float v) const {
    const float nx = u * 2.0f - 1.0f;
    const float ny = v * 2.0f - 1.0f;
    const glm::vec4 pNear = invViewProj * glm::vec4(nx, ny, 1.0f, 1.0f);
    const glm::vec4 pFar = invViewProj * glm::vec4(nx, ny, 0.0f, 1.0f);
    return glm::normalize((glm::vec3(pFar) / pFar.w) - (glm::vec3(pNear) / pNear.w));
  }

  // Keep samples premultiplied until the pixel is resolved (including glass).
  glm::vec4 traceRay(const glm::vec3& ro, const glm::vec3& rd,
                     const glm::vec3& rdDx, const glm::vec3& rdDy) const {
    TransState ts{entities,ro,rd,*frame,sunDir,hits};
    auto miss=[&]() {
      ts.blendUntil(1e30f);
      return transparent ? glm::vec4(ts.accum,1.f-ts.remain)
                         : glm::vec4(ts.accum+ts.remain*evaluateSky(rd),1.f);
    };
    if (!dimSecX || !dimSecY || !dimSecZ) return miss();

    const glm::vec3 safeRd(
        std::abs(rd.x) < 1e-7f ? (rd.x >= 0.0f ? 1e-7f : -1e-7f) : rd.x,
        std::abs(rd.y) < 1e-7f ? (rd.y >= 0.0f ? 1e-7f : -1e-7f) : rd.y,
        std::abs(rd.z) < 1e-7f ? (rd.z >= 0.0f ? 1e-7f : -1e-7f) : rd.z);
    const glm::vec3 invRd = 1.0f / safeRd;

    glm::vec3 worldMin(0.0f);
    glm::vec3 worldMax(dimSecX * 16.0f, dimSecY * 16.0f, dimSecZ * 16.0f);
    if (sliceEnabled) {
      worldMin.y = std::max(worldMin.y, sliceMinY - static_cast<float>(minSecY) * 16.0f);
      worldMax.y = std::min(worldMax.y, sliceMaxY + 1.0f - static_cast<float>(minSecY) * 16.0f);
    }

    const glm::vec3 t0s = (worldMin - ro) * invRd;
    const glm::vec3 t1s = (worldMax - ro) * invRd;
    const glm::vec3 tSm = glm::min(t0s, t1s);
    const glm::vec3 tLg = glm::max(t0s, t1s);
    const float tEnter = std::max(std::max(tSm.x, std::max(tSm.y, tSm.z)), 0.0f);
    const float maxRange = std::max(renderDist * 2.5f, 8192.0f);
    const float tExit = std::min(std::min(tLg.x, std::min(tLg.y, tLg.z)), maxRange);

    if (tExit <= tEnter) {
      return miss();
    }

    const glm::ivec3 stepSign(rd.x >= 0.0f ? 1 : -1, rd.y >= 0.0f ? 1 : -1, rd.z >= 0.0f ? 1 : -1);
    const glm::ivec3 posStep(stepSign.x > 0 ? 1 : 0, stepSign.y > 0 ? 1 : 0, stepSign.z > 0 ? 1 : 0);
    const glm::vec3 tDeltaSec = glm::abs(invRd) * 16.0f;
    const glm::vec3 tDeltaSub = glm::abs(invRd) * 4.0f;
    const glm::vec3 tDeltaVox = glm::abs(invRd);

    const glm::vec3 pStart = ro + rd * (tEnter + 1e-4f);
    glm::ivec3 sec = glm::clamp(glm::ivec3(glm::floor(pStart / 16.0f)),
                                glm::ivec3(0),
                                glm::ivec3(static_cast<int32_t>(dimSecX) - 1,
                                           static_cast<int32_t>(dimSecY) - 1,
                                           static_cast<int32_t>(dimSecZ) - 1));
    glm::vec3 tMaxSec = (glm::vec3((sec + posStep) * 16) - ro) * invRd;

    float tCur = tEnter;
    uint32_t dir;
    if (tEnter > 0.0f) {
      if (tSm.x >= tSm.y && tSm.x >= tSm.z) dir = (rd.x >= 0.0f) ? 1u : 0u;
      else if (tSm.y >= tSm.z)              dir = (rd.y >= 0.0f) ? 3u : 2u;
      else                                  dir = (rd.z >= 0.0f) ? 5u : 4u;
    } else {
      const glm::vec3 ard = glm::abs(rd);
      if (ard.x >= ard.y && ard.x >= ard.z) dir = (rd.x >= 0.0f) ? 1u : 0u;
      else if (ard.y >= ard.z)              dir = (rd.y >= 0.0f) ? 3u : 2u;
      else                                  dir = (rd.z >= 0.0f) ? 5u : 4u;
    }

    HitInfo hit{};

    for (uint32_t s = 0u; s < 1024u; ++s) {
      const float tNext = std::min(std::min(tMaxSec.x, std::min(tMaxSec.y, tMaxSec.z)), tExit);
      const int32_t entry = getSectionEntry(sec.x, sec.y, sec.z);
      if (entry != 0) {
        if (entry < 0) {
          const uint32_t uniformSid = static_cast<uint32_t>(-(entry + 1));
          const uint32_t uLayer = (uniformSid < blockCount) ? (blocks[uniformSid].meta & 0xFu) : 0u;
          const uint32_t bCount = (uniformSid < blockCount) ? blocks[uniformSid].bakedQuadCount : 0u;
          if (bCount == 0u && uLayer == 1u) {
            if (testSimpleVoxel(ro, rd, invRd, rdDx, rdDy, sec * 16, uniformSid, tCur, dir, tNext, ts, hit)) {
              break;
            }
          } else if (bCount == 0u && uLayer == 5u) {
            const bool skipUniformTrans =
                uniformSid == ts.prevSid && (blocks[uniformSid].meta & 32u) != 0u;
            if (skipUniformTrans) {
              if (volumetricTrans) {
                const glm::ivec3 midGv = glm::clamp(glm::ivec3(glm::floor(ro + rd * ((tCur + tNext) * 0.5f))),
                                                    sec * 16, sec * 16 + 15);
                if (integrateMediumStep(tCur, std::max(tNext - tCur, 0.0f), midGv, dir, uniformSid, uLayer, ts, hit)) {
                  break;
                }
              }
            } else {
              const glm::ivec3 entryGv = glm::clamp(glm::ivec3(glm::floor(ro + rd * (tCur + 1e-4f))),
                                                    sec * 16, sec * 16 + 15);
              if (testSimpleVoxel(ro, rd, invRd, rdDx, rdDy, entryGv, uniformSid, tCur, dir, tNext, ts, hit)) {
                break;
              }
            }
          } else if (uLayer != 0u) {
            if (marchBrick(ro, rd, invRd, rdDx, rdDy, stepSign, posStep, tDeltaSub, tDeltaVox,
                           sec, entry, tCur, tNext, dir, ts, hit)) {
              break;
            }
          } else {
            resetTransMedia(ts);
          }
        } else {
          if (marchBrick(ro, rd, invRd, rdDx, rdDy, stepSign, posStep, tDeltaSub, tDeltaVox,
                         sec, entry, tCur, tNext, dir, ts, hit)) {
            break;
          }
        }
      } else {
        resetTransMedia(ts);
      }

      if (tMaxSec.x <= tMaxSec.y && tMaxSec.x <= tMaxSec.z) {
        tCur = tMaxSec.x;
        tMaxSec.x += tDeltaSec.x;
        sec.x += stepSign.x;
        dir = (stepSign.x > 0) ? 1u : 0u;
      } else if (tMaxSec.y <= tMaxSec.z) {
        tCur = tMaxSec.y;
        tMaxSec.y += tDeltaSec.y;
        sec.y += stepSign.y;
        dir = (stepSign.y > 0) ? 3u : 2u;
      } else {
        tCur = tMaxSec.z;
        tMaxSec.z += tDeltaSec.z;
        sec.z += stepSign.z;
        dir = (stepSign.z > 0) ? 5u : 4u;
      }
      if (tCur >= tExit || sec.x < 0 || sec.y < 0 || sec.z < 0 ||
          sec.x >= static_cast<int32_t>(dimSecX) ||
          sec.y >= static_cast<int32_t>(dimSecY) ||
          sec.z >= static_cast<int32_t>(dimSecZ)) {
        break;
      }
    }

    const float limit=hit.hit ? hit.t : 1e30f;
    // Leave slack for rounding between world-space DDA and transformed
    // model-space slabs. The final blend still uses the exact voxel depth.
    ts.gather(limit + .001f + limit*1e-5f);
    ts.blendUntil(limit);
    if (!hit.hit || ts.remain==0.f) {
      if (transparent && !hit.hit) return glm::vec4(ts.accum, 1.f - ts.remain);
      const glm::vec3 skyRgb = evaluateSky(rd);
      if (ts.firstT >= 0.0f) {
        const glm::vec3 relPos = (ro - baseRo) + rd * ts.firstT;
        const float cylDist = std::max(std::sqrt(relPos.x * relPos.x + relPos.z * relPos.z), std::abs(relPos.y));
        float fogFactor = std::clamp((cylDist - fogStart) / std::max(fogEnd - fogStart, 1.0f), 0.0f, 1.0f);
        fogFactor *= fogFactor;
        return glm::vec4(glm::mix(ts.accum + ts.remain * skyRgb, horizonFog, fogFactor), 1.f);
      }
      return glm::vec4(skyRgb, 1.f);
    }

    const float dirShade = (hit.dir < 6u) ? kDirShade[hit.dir] : 1.0f;
    float ao = 1.0f;
    glm::vec2 lightUv(0.5f / 16.0f, 15.5f / 16.0f);
    computeVanillaAoAndLight(hit, ao, lightUv);
    const glm::vec3 lm = hasBrickLights ? sampleLightmap(lightUv.x, lightUv.y) : lightmapRgb[15u * 16u + 0u];
    glm::vec3 lit = glm::vec3(hit.albedo) * lm * dirShade * ao;

    const bool lavaHit = (blocks[hit.stateId].fluidData & 0x10000u) != 0u;
    if (lavaHit) lit = glm::vec3(hit.albedo);
    if (!lavaHit && enableSunShadow) {
      const glm::vec3 hitNormal = (hit.dir < 6u)
                                      ? glm::vec3(static_cast<float>(kNormals[hit.dir][0]),
                                                  static_cast<float>(kNormals[hit.dir][1]),
                                                  static_cast<float>(kNormals[hit.dir][2]))
                                      : glm::vec3(0.0f, 1.0f, 0.0f);
      const float ndotl = glm::dot(hitNormal, sunDir);
      if (sunDir.y > 0.05f && ndotl > 0.0f && hit.t < 512.0f) {
        const glm::vec3 shadowRo = ro + rd * hit.t + hitNormal * 0.025f;
        const float shadow = traceShadowRay(shadowRo, hit.vox);
        const float shadowFade = 1.0f - smoothstepf(384.0f, 512.0f, hit.t);
        lit *= glm::mix(1.0f, glm::mix(0.65f, 1.0f, shadow), shadowFade);
      } else if (ndotl <= 0.0f) {
        lit *= 0.85f;
      }
    }

    const glm::vec3 composited = ts.accum + ts.remain * lit;
    const float finalT = (ts.firstT >= 0.0f && ts.firstT < hit.t) ? ts.firstT : hit.t;
    const glm::vec3 hitRelPos = (ro - baseRo) + rd * finalT;
    const float cylDist = std::max(std::sqrt(hitRelPos.x * hitRelPos.x + hitRelPos.z * hitRelPos.z), std::abs(hitRelPos.y));
    float fogFactor = std::clamp((cylDist - fogStart) / std::max(fogEnd - fogStart, 1.0f), 0.0f, 1.0f);
    fogFactor *= fogFactor;
    return glm::vec4(glm::mix(composited, horizonFog, fogFactor), 1.f);
  }

  inline glm::vec4 traceSample(float u, float v, float diffScale) const {
    if (orthographic) {
      const float nx = u * 2.0f - 1.0f;
      const float ny = v * 2.0f - 1.0f;
      const glm::vec3 ro = baseRo + camRight * (nx * orthoHalfH * aspect) - camUp * (ny * orthoHalfH);
      const glm::vec3 dPdx = camRight * ((2.0f * orthoHalfH * aspect / static_cast<float>(imgW)) * diffScale);
      const glm::vec3 dPdy = -camUp * ((2.0f * orthoHalfH / static_cast<float>(imgH)) * diffScale);
      return traceRay(ro, camFwd, dPdx, dPdy);
    }
    const glm::vec3 rd = rayDirForUv(u, v);
    const glm::vec3 rdDx = (rayDirForUv(u + 1.0f / static_cast<float>(imgW), v) - rd) * diffScale;
    const glm::vec3 rdDy = (rayDirForUv(u, v + 1.0f / static_cast<float>(imgH)) - rd) * diffScale;
    return traceRay(baseRo, rd, rdDx, rdDy);
  }

  inline uint32_t shadePixel(uint32_t px, uint32_t py) const {
    const float invW = 1.0f / static_cast<float>(imgW);
    const float invH = 1.0f / static_cast<float>(imgH);
    glm::vec4 rgbSum(0.0f);
    float sampleCount = 1.0f;

    if (ssaa <= 1u) {
      rgbSum = traceSample((static_cast<float>(px) + 0.5f) * invW,
                           (static_cast<float>(py) + 0.5f) * invH, 1.0f);
    } else if (ssaa == 2u) {
      constexpr float kRgss[4][2] = {
          {0.25f,  0.125f},
          {0.875f, 0.25f},
          {0.125f, 0.75f},
          {0.75f,  0.875f},
      };
      for (int i = 0; i < 4; ++i) {
        rgbSum += traceSample((static_cast<float>(px) + kRgss[i][0]) * invW,
                              (static_cast<float>(py) + kRgss[i][1]) * invH, 0.5f);
      }
      sampleCount = 4.0f;
    } else {
      for (int sy = 0; sy < 4; ++sy) {
        for (int sx = 0; sx < 4; ++sx) {
          const float ox = (static_cast<float>(sx) + 0.5f) * 0.25f;
          const float oy = (static_cast<float>(sy) + 0.5f) * 0.25f;
          rgbSum += traceSample((static_cast<float>(px) + ox) * invW,
                                (static_cast<float>(py) + oy) * invH, 0.25f);
        }
      }
      sampleCount = 16.0f;
    }

    const float invCnt = rgbSum.a > 0.f ? 1.0f / rgbSum.a : 0.f;
    const auto alpha = static_cast<uint32_t>(std::clamp(rgbSum.a / sampleCount, 0.f, 1.f) * 255.f + .5f);
    const uint32_t r = static_cast<uint32_t>(std::clamp(rgbSum.r * invCnt, 0.0f, 1.0f) * 255.0f + 0.5f);
    const uint32_t g = static_cast<uint32_t>(std::clamp(rgbSum.g * invCnt, 0.0f, 1.0f) * 255.0f + 0.5f);
    const uint32_t b = static_cast<uint32_t>(std::clamp(rgbSum.b * invCnt, 0.0f, 1.0f) * 255.0f + 0.5f);
    return r | (g << 8u) | (b << 16u) | (alpha << 24u);
  }
};

void setupView(CpuRaymarchCtx& ctx,const HeadlessSnapshotConfig& cfg,const SnapshotView& view) {
  ctx.frame = &cfg;
  ctx.aspect = static_cast<float>(cfg.width) / static_cast<float>(std::max(1u, cfg.height));
  const float clampedPitch = std::clamp(view.camera.pitch, -1.569f, 1.569f);
  const float cy = std::cos(view.camera.yaw);
  const float sy = std::sin(view.camera.yaw);
  const float cp = std::cos(clampedPitch);
  const float sp = std::sin(clampedPitch);
  ctx.camFwd = glm::normalize(glm::vec3(cy * cp, sp, sy * cp));
  ctx.camRight = glm::normalize(glm::cross(ctx.camFwd, glm::vec3(0.0f, 1.0f, 0.0f)));
  ctx.camUp = glm::cross(ctx.camRight, ctx.camFwd);
  const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), ctx.camFwd, glm::vec3(0.0f, 1.0f, 0.0f));

  const float nearPlane = 0.1f;
  const float farPlane = std::max(view.renderDistanceBlocks * 2.5f, 8192.0f);
  glm::mat4 proj(0.0f);
  if (view.orthographic) {
    const float halfH = std::max(1.0f, view.orthoHalfHeight);
    const float halfW = halfH * ctx.aspect;
    proj[0][0] = 1.0f / halfW;
    proj[1][1] = -1.0f / halfH;
    proj[2][2] = 1.0f / (farPlane - nearPlane);
    proj[3][2] = farPlane / (farPlane - nearPlane);
    proj[3][3] = 1.0f;
  } else {
    const float focalLen = 1.0f / std::tan(glm::radians(view.fovDeg) * 0.5f);
    proj[0][0] = focalLen / ctx.aspect;
    proj[1][1] = -focalLen;
    proj[2][2] = nearPlane / (farPlane - nearPlane);
    proj[2][3] = -1.0f;
    proj[3][2] = (farPlane * nearPlane) / (farPlane - nearPlane);
  }
  ctx.invViewProj = glm::inverse(proj * viewMat);
  ctx.orthographic = view.orthographic;
  ctx.orthoHalfH = std::max(1.0f, view.orthoHalfHeight);

  computeSkyAndFogColors(cfg.timeOfDay, ctx.sunDir, ctx.horizonFog, ctx.zenith);
  ctx.sunRight = (std::abs(ctx.sunDir.y) < 0.99f)
                     ? glm::normalize(glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), ctx.sunDir))
                     : glm::vec3(1.0f, 0.0f, 0.0f);
  ctx.sunUp = glm::cross(ctx.sunDir, ctx.sunRight);
}
} // namespace

// DDA returns straight RGBA. The CPU backend may composite in-place.
void composeBackground(const HeadlessSnapshotConfig& cfg,const SnapshotView& view,
                       const uint8_t* foreground,uint8_t* output) {
  CpuRaymarchCtx ctx{};
  setupView(ctx,cfg,view);
  const auto constant = ctx.evaluateSky(ctx.camFwd);
  const unsigned workers = std::min({12u,std::max(1u,std::thread::hardware_concurrency()),
                                    1u+unsigned(size_t(cfg.width)*cfg.height/131072)});
  auto rows = [&](unsigned part) {
    for (unsigned y=part*cfg.height/workers;y<(part+1)*cfg.height/workers;++y) {
      if (cfg.cancel && cfg.cancel->load(std::memory_order_relaxed)) return;
      for (unsigned x=0;x<cfg.width;++x) {
        auto i=4*(size_t(y)*cfg.width+x);
        auto p=foreground+i;
        auto q=output+i;
        if (p[3]==255) {
          if (p!=q) std::copy_n(p,4,q);
          continue;
        }
        const auto sky = cfg.overrideSky || view.orthographic ? constant :
            ctx.evaluateSky(ctx.rayDirForUv((x+.5f)/cfg.width,(y+.5f)/cfg.height));
        const float alpha=p[3]/255.f;
        for (int k=0;k<3;++k)
          q[k]=uint8_t(std::clamp(p[k]*alpha+sky[k]*(255-p[3])+.5f,0.f,255.f));
        q[3]=255;
      }
    }
  };
  std::vector<std::jthread> pool;
  for (unsigned j=1;j<workers;++j) pool.emplace_back(rows,j);
  rows(0);
}

struct CpuSceneCache::Impl {
  std::vector<CpuModel> models;
  std::vector<CpuPlane> planes;
  std::vector<MediumMasks> media;
  std::unique_ptr<CpuEntities> entities;
};

CpuSceneCache::CpuSceneCache(const RaymarchWorldData& world,const AssetPack& assets,
                             const EntityRenderScene* details,unsigned threads)
    : data(std::make_unique<Impl>()) {
  data->models.resize(assets.blockInfos.size());
  data->planes.resize(assets.bakedQuads.size());
  for (size_t i=0;i<data->models.size();++i) {
    const auto& blk=assets.blockInfos[i];
    if (!blk.bakedQuadCount) continue;
    data->models[i].decode(assets.bakedQuads[blk.bakedQuadOffset]);
    if (blk.meta & kBlockFlagAxisModel) {
      for (uint32_t j=0;j<blk.bakedQuadCount;++j) {
        const auto index=blk.bakedQuadOffset+j;
        const auto& q=assets.bakedQuads[index];
        const float area=planeArea(q,(q.meta>>12)&3u);
        data->planes[index]={area,1.f/(area*area)};
      }
    }
  }
  data->media=buildMediumMasks(world,assets.blockInfos,threads);
  if (details && !details->instances.empty())
    data->entities=std::make_unique<CpuEntities>(*details,world,assets);
}
CpuSceneCache::~CpuSceneCache() = default;

bool drawCpuFrame(const AssetPack& assets, const RaymarchWorldData& rmWorld,
    const std::array<uint8_t,16*16*4>& lightmapRgba, const HeadlessSnapshotConfig& cfg,
    const SnapshotView& view, const CpuSceneCache& cache, CpuSnapshotStats& outStats,
    std::string& outError, std::vector<uint8_t>& rgba, uint32_t maxThreads) {
  outStats = {};
  if (!cfg.width || !cfg.height || cfg.width>65536 || cfg.height>65536) {
    outError="Invalid CPU frame size";
    return false;
  }
  rgba.resize(size_t(cfg.width)*cfg.height*4);
  CpuRaymarchCtx ctx{};
  ctx.transparent = cfg.overrideSky && (cfg.backgroundRgba >> 24) == 0;
  ctx.sectionGrid = rmWorld.sectionGrid.data();
  const auto& mediumMasks = cache.data->media;
  ctx.entities = cache.data->entities.get();
  ctx.models = cache.data->models.data();
  ctx.planes = cache.data->planes.data();
  ctx.media = mediumMasks.empty() ? nullptr : mediumMasks.data();
  ctx.brickMeta = rmWorld.brickMeta.data();
  ctx.brickVoxels = rmWorld.brickVoxels.data();
  ctx.brickLights = rmWorld.brickLights.empty() ? nullptr : rmWorld.brickLights.data();
  ctx.blocks = assets.blockInfos.data();
  ctx.blockCount = static_cast<uint32_t>(assets.blockInfos.size());
  ctx.bakedQuads = assets.bakedQuads.data();
  ctx.bakedQuadCount = static_cast<uint32_t>(assets.bakedQuads.size());

  ctx.minSecX = rmWorld.minSecX;
  ctx.minSecY = rmWorld.minSecY;
  ctx.minSecZ = rmWorld.minSecZ;
  ctx.dimSecX = rmWorld.dimSecX;
  ctx.dimSecY = rmWorld.dimSecY;
  ctx.dimSecZ = rmWorld.dimSecZ;
  ctx.strideY = rmWorld.dimSecX * rmWorld.dimSecZ;

  ctx.texLayerCount = assets.blockTextures.layerCount;
  ctx.mipLevels = std::min<uint32_t>(8u, static_cast<uint32_t>(assets.blockTextures.mips.size()));
  uint32_t curDim = std::max(1u, assets.blockTextures.width);
  for (uint32_t m = 0; m < ctx.mipLevels; ++m) {
    ctx.mipData[m] = assets.blockTextures.mips[m].data();
    ctx.mipDim[m] = curDim;
    ctx.mipLayerStride[m] = static_cast<size_t>(curDim) * curDim * 4u;
    curDim = std::max(1u, curDim >> 1u);
  }

  for (size_t i = 0; i < 256u; ++i) {
    ctx.lightmapRgb[i] = glm::vec3(
        static_cast<float>(lightmapRgba[i * 4u + 0u]) / 255.0f,
        static_cast<float>(lightmapRgba[i * 4u + 1u]) / 255.0f,
        static_cast<float>(lightmapRgba[i * 4u + 2u]) / 255.0f);
  }

  ctx.enableSunShadow = cfg.enableSunShadow;
  ctx.hasBrickLights = !rmWorld.brickLights.empty();
  ctx.volumetricTrans = cfg.volumetricTranslucent;
  ctx.mediumSigma = cfg.mediumAbsorption();
  ctx.sliceEnabled = cfg.slice.enabled;
  ctx.sliceMinY = static_cast<float>(cfg.slice.minY);
  ctx.sliceMaxY = static_cast<float>(cfg.slice.maxY);
  ctx.imgW = cfg.width;
  ctx.imgH = cfg.height;
  ctx.ssaa = (cfg.ssaa >= 4u) ? 4u : ((cfg.ssaa == 2u) ? 2u : 1u);

  uint32_t numThreads = std::max(1u, std::thread::hardware_concurrency());
  if (maxThreads) numThreads = std::min(numThreads, maxThreads);
  outStats.threadCount = numThreads;

  setupView(ctx,cfg,view);
  const int32_t camSecX = static_cast<int32_t>(std::floor(view.camera.x / 16.0));
  const int32_t camSecY = static_cast<int32_t>(std::floor(view.camera.y / 16.0));
  const int32_t camSecZ = static_cast<int32_t>(std::floor(view.camera.z / 16.0));
  const glm::vec3 camFract(
      static_cast<float>(view.camera.x - static_cast<double>(camSecX) * 16.0),
      static_cast<float>(view.camera.y - static_cast<double>(camSecY) * 16.0),
      static_cast<float>(view.camera.z - static_cast<double>(camSecZ) * 16.0));
  ctx.baseRo = glm::vec3(
                   static_cast<float>(camSecX - ctx.minSecX) * 16.0f,
                   static_cast<float>(camSecY - ctx.minSecY) * 16.0f,
                   static_cast<float>(camSecZ - ctx.minSecZ) * 16.0f) +
               camFract;

  ctx.renderDist = view.renderDistanceBlocks;
  ctx.fogStart = std::max(16.0f, view.renderDistanceBlocks * 0.72f);
  ctx.fogEnd = std::max(ctx.fogStart + 16.0f, view.renderDistanceBlocks * 0.98f);

  // Workers write directly to the frame consumed by both preview and PNG.
  std::atomic<uint32_t> nextRow{0};
  const auto start=std::chrono::steady_clock::now();
  std::atomic<bool> failed{false};
  std::vector<std::jthread> workers;
  workers.reserve(numThreads-1);
  auto renderRows = [&]() {
    try {
      CpuRaymarchCtx worker=ctx;
      while (!failed && !(cfg.cancel && cfg.cancel->load(std::memory_order_relaxed))) {
        const uint32_t y=nextRow.fetch_add(1,std::memory_order_relaxed);
        if (y>=cfg.height) break;
        auto* row=rgba.data()+size_t(y)*cfg.width*4;
        for (uint32_t x=0;x<cfg.width;++x) {
          const auto pixel=worker.shadePixel(x,y);
          std::memcpy(row+x*4,&pixel,4);
        }
      }
    } catch (const std::bad_alloc&) { failed=true; }
  };
  for (uint32_t i=1;i<numThreads;++i) workers.emplace_back(renderRows);
  renderRows();
  for (auto& worker:workers) worker.join();
  if (failed) { outError="CPU ray allocation failed"; return false; }
  if (cfg.cancel && cfg.cancel->load()) return false;
  outStats.totalCpuRenderMs=std::chrono::duration<double,std::milli>(
      std::chrono::steady_clock::now()-start).count();
  return true;
}

} // namespace tuff::vkc
