#pragma once

#include "vk_types.hpp"
#include <algorithm>
#include <cmath>

namespace tuff::vkc {

inline float planeArea(const BakedQuadGpu& face, unsigned n) {
  const auto& p = face.pos;
  const unsigned u = (n+1)%3, v = (n+2)%3;
  return (p[1][u]-p[0][u])*(p[3][v]-p[0][v]) -
         (p[1][v]-p[0][v])*(p[3][u]-p[0][u]);
}

// Both compute shaders reconstruct the parallelogram from corners 0, 1, 3.
// Repurpose corner 2 only in the upload copy. CPU meshes still use all four.
inline void packAxisPlane(BakedQuadGpu& face) {
  const unsigned n = (face.meta >> 12) & 3u;
  const float area = planeArea(face,n);
  face.pos[2][0] = face.pos[2][1] = face.pos[2][2] = 0.f;
  face.pos[2][n] = area;
}

// Only tag complete models. The geometric normal can differ from the shade
// or neighbour-cull direction, especially on unshaded faces and rotated UVs.
inline bool bakeAxisPlanes(BakedQuadGpu* faces, uint32_t count) {
  if (!count) return false;
  uint32_t facing[2][3][2]{};
  const auto planeAxis = [](const auto& p) {
    for (unsigned n=0; n<3; ++n)
      if (p[0][n] == p[1][n] && p[0][n] == p[2][n] && p[0][n] == p[3][n]) return n;
    return 3u;
  };
  for (uint32_t i=0; i<count; ++i) {
    const auto& p = faces[i].pos;
    const unsigned n = planeAxis(p);
    if (n == 3 || !std::isfinite(p[0][n])) return false;
    const float area = planeArea(faces[i], n);
    if (!std::isfinite(area) || area*area < 1e-10f) return false;
    if (count <= 64) facing[i/32][n][area<0.f] |= 1u << (i%32);
  }
  // Use the actual constant coordinate, independent of shading and neighbour
  // culling. Only tag faces after the entire model passed the geometry check.
  for (uint32_t i=0; i<count; ++i) {
    const uint32_t axis = planeAxis(faces[i].pos);
    faces[i].meta = (faces[i].meta & ~(3u << 12)) | (axis << 12);
  }
  // The first pair remains the model AABB. Each following triple of
  // pairs maps the six signed normals to 32 original face indices.
  if (count >= 4 && count <= 64) {
    for (unsigned word=0; word<(count+31)/32; ++word) {
      for (unsigned n=0;n<3;++n) {
        auto& dst = faces[1+word*3+n];
        dst.boundsMin = facing[word][n][0];
        dst.boundsMax = facing[word][n][1];
      }
    }
  }
  return true;
}

// Store one conservative local AABB in the first quad's two spare words.
// Each endpoint packs XYZ in 10-bit fields, biased by 512 at 1/128 block.
// Use the same parallelogram as the DDA, including its implied fourth corner.
inline void bakeModelBounds(BakedQuadGpu* faces, uint32_t count) {
  if (!count) return;
  uint32_t packedLo = 0, packedHi = 0;
  faces[0].boundsMin = faces[0].boundsMax = 0;
  for (unsigned axis = 0; axis < 3; ++axis) {
    float lo = 4.f, hi = -4.f;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& p = faces[i].pos;
      const float x = p[0][axis], a = p[1][axis] - x, b = p[3][axis] - x;
      if (!std::isfinite(x) || !std::isfinite(a) || !std::isfinite(b)) return;
      const float lower = x + std::min(a, 0.f) + std::min(b, 0.f);
      const float upper = x + std::max(a, 0.f) + std::max(b, 0.f);
      // Fall back to exact face tests for unrepresentable resource packs.
      if (!(lower >= -4.f && upper <= 511.f / 128.f)) return;
      lo = std::min(lo, lower);
      hi = std::max(hi, upper);
    }
    packedLo |= uint32_t(std::floor(lo * 128.f) + 512) << (axis * 10);
    packedHi |= uint32_t(std::ceil(hi * 128.f) + 512) << (axis * 10);
  }
  faces[0].boundsMin = packedLo;
  faces[0].boundsMax = packedHi;
}

} // namespace tuff::vkc
