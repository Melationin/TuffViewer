#pragma once
#include "vk_types.hpp"
#include <algorithm>

namespace tuff::vkc {

// A mostly occupied 64-block grid adds a dependent load without skipping
// much work. Keep the old pipeline for those scenes unless a parent is empty.
inline bool useSectionSkips(const std::vector<int32_t>& masks) {
  size_t empty=0;
  for (auto m : masks) {
    if (m==15) return true;
    empty += m!=0;
  }
  return empty && empty*2 >= masks.size();
}

// One entry per 64^3 cell. Fold the parent decision into the same lookup.
// Masks are in 16-block sections. Partial edge cells end at the world clip.
inline std::vector<int32_t> buildSectionSkips(const RaymarchWorldData& w) {
  const uint32_t nx=(w.dimSecX+3)/4, ny=(w.dimSecY+3)/4, nz=(w.dimSecZ+3)/4;
  const uint32_t px=(nx+3)/4, pz=(nz+3)/4;
  const auto parent=[=](uint32_t x,uint32_t y,uint32_t z) {
    return x/4 + size_t(px)*(z/4 + size_t(pz)*(y/4));
  };
  std::vector<int32_t> mask(size_t(nx)*ny*nz,3);
  std::vector<uint8_t> used(size_t(px)*pz*((ny+3)/4));
  for (uint32_t y=0;y<w.dimSecY;++y)
    for (uint32_t z=0;z<w.dimSecZ;++z) {
      const size_t row=size_t(w.dimSecX)*(z+size_t(w.dimSecZ)*y);
      const size_t dst=size_t(nx)*(z/4+size_t(nz)*(y/4));
      for (uint32_t x=0;x<w.dimSecX;++x) {
        if (!w.sectionGrid[row+x]) continue;
        mask[dst+x/4]=0;
        used[parent(x/4,y/4,z/4)]=1;
      }
    }
  for (uint32_t y=0;y<ny;++y)
    for (uint32_t z=0;z<nz;++z)
      for (uint32_t x=0;x<nx;++x)
        if (!used[parent(x,y,z)]) mask[x+size_t(nx)*(z+size_t(nz)*y)]=15;
  return mask;
}
} // namespace tuff::vkc
