#pragma once

#include "vk_types.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace tuff::vkc {

// Half-open texel coordinates. Include translucent pixels and keep holes intact.
struct TextureBounds {
  int left, top, right, bottom;
  bool empty() const { return left >= right || top >= bottom; }
};

inline TextureBounds visibleBounds(const std::vector<uint8_t>& rgba, int side) {
  TextureBounds b{side, side, 0, 0};
  for (int y = 0; y < side; ++y) {
    for (int x = 0; x < side; ++x) {
      if (!rgba[(y * side + x) * 4 + 3]) continue;
      b.left = std::min(b.left, x);
      b.top = std::min(b.top, y);
      b.right = std::max(b.right, x + 1);
      b.bottom = std::max(b.bottom, y + 1);
    }
  }
  return b;
}

// Texture arrays have a fixed layer extent. Repack a tight source rectangle
// with edge padding before generating mipmaps. Translate without scaling so
// textureGrad still sees the original derivatives and chooses the same LOD.
// If any user samples a transparent margin, it defines part of the silhouette
// (e.g. flowers) and must stay transparent along that axis.
inline void trimBlockTextures(std::vector<std::vector<uint8_t>>& pixels,
                              std::vector<BakedQuadGpu>& quads,
                              const std::vector<BlockRenderInfo>& blocks,
                              uint32_t fluidStart) {
  struct Axis {
    int first = 0, last = 0, shift = 0;
    bool trim = false;
    void init(int lo, int hi, int side) {
      first = lo;
      last = hi;
      trim = hi > lo && hi - lo < side;
    }
    void fit(int side) {
      if (!trim) return;
      // Balance the guard texels on both sides since the sampler wraps.
      shift = (side - (last - first)) / 2 - first;
    }
    int source(int x) const {
      return trim ? std::clamp(x - shift, first, last - 1) : x;
    }
    float remap(float uv, int side) const {
      return trim ? uv + float(shift) / side : uv;
    }
  };
  struct Layer {
    int side = 0;
    Axis u, v;
    bool used = false;
  };
  std::vector<Layer> layers(pixels.size());
  for (size_t i = 0; i < pixels.size(); ++i) {
    auto& l = layers[i];
    const auto bytes = pixels[i].size();
    l.side = bytes == 16*16*4 ? 16 : bytes == 32*32*4 ? 32 : 0;
    if (!l.side) continue;
    const auto b = visibleBounds(pixels[i], l.side);
    if (b.empty()) continue;
    l.u.init(b.left, b.right, l.side);
    l.v.init(b.top, b.bottom, l.side);
  }

  // Procedural UVs cannot be rewritten at bake time. A layer may be shared
  // between a custom model and a standard cube, overlay or fluid.
  auto reserve = [&](uint32_t i) {
    if (i < layers.size()) layers[i].u.trim = layers[i].v.trim = false;
  };
  for (uint32_t i = 0; i < 5; ++i) reserve(fluidStart + i);
  for (const auto& block : blocks) {
    if (block.bakedQuadCount) continue;
    for (auto pair : block.faceTex) {
      reserve(pair & 4095u);
      reserve((pair >> 16u) & 4095u);
    }
    if (((block.meta >> 6u) & 7u) == TM_GrassTopAndOverlay) {
      const auto overlay = (block.meta >> 9u) & 4095u;
      reserve(overlay ? overlay : (block.faceTex[0] & 4095u) + 1u);
    }
  }
  for (const auto& q : quads) {
    if (q.texLayer >= layers.size()) continue;
    auto& l = layers[q.texLayer];
    l.used = true;
    for (const auto& uv : q.uv) {
      const float x = uv[0] * l.side, y = uv[1] * l.side;
      l.u.trim &= x >= l.u.first && x <= l.u.last;
      l.v.trim &= y >= l.v.first && y <= l.v.last;
    }
  }
  for (size_t i = 0; i < layers.size(); ++i) {
    auto& l = layers[i];
    if (!l.used || (!l.u.trim && !l.v.trim)) continue;
    l.u.fit(l.side);
    l.v.fit(l.side);
    auto& dst = pixels[i];
    const auto src = dst;
    for (int y = 0; y < l.side; ++y) {
      for (int x = 0; x < l.side; ++x) {
        const int index = l.v.source(y) * l.side + l.u.source(x);
        std::copy_n(src.data() + index * 4, 4, dst.data() + (y * l.side + x) * 4);
      }
    }
  }
  for (auto& q : quads) {
    if (q.texLayer >= layers.size()) continue;
    const auto& l = layers[q.texLayer];
    for (auto& uv : q.uv) {
      uv[0] = l.u.remap(uv[0], l.side);
      uv[1] = l.v.remap(uv[1], l.side);
    }
  }
}

} // namespace tuff::vkc
