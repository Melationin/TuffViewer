#pragma once

#include "entity_bvh.hpp"

namespace tuff::vkc {

// Fixed block models (including text) have bounded extent and often number
// in the millions. Bin by transformed bounds, not the owning block: boards
// and glyphs can cross voxel, cell and section boundaries.
struct CpuDetailGrid {
  static constexpr float cell = 4.f;
  struct Ref { uint32_t placement, transform; };
  std::vector<uint32_t> starts;
  std::vector<Ref> refs;
  glm::vec3 lower{},upper{};
  glm::ivec3 dims{};

  // The grid is capped at 2^24 cells. Three more bits encode whether the
  // placement also reaches the next cell on X, Z or Y (in traversal order).
  static constexpr uint32_t maxCells=1u<<24;
  struct Range {
    Ref ref;
    uint32_t packed;
    template<class Emit>
    void forEach(uint32_t row,uint32_t plane,Emit emit) const {
      const uint32_t first=packed&(maxCells-1);
      const uint32_t axes=packed>>24;
      auto pair=[&](uint32_t i) {
        emit(i);
        if (axes&1) emit(i+1);
      };
      pair(first);
      if (axes&2) pair(first+row);
      if (axes&4) {
        pair(first+plane);
        if (axes&2) pair(first+plane+row);
      }
    }
  };
  static_assert(sizeof(Range)==12);

  template<class Visit>
  bool build(size_t count,const Visit& visit) {
    if (count<4096) return false;
    // Preserve the scene-dependent padding. Only the extrema survive this pass.
    EntityBvh::Bounds bounds;
    visit([&](const auto& obj) {
      bounds.lo=glm::min(bounds.lo,obj.bounds.lo);
      bounds.hi=glm::max(bounds.hi,obj.bounds.hi);
      return true;
    });
    // Match the conservative padding used by the BVH. Allow additional
    // room for float cancellation in long rays crossing grid boundaries.
    const auto extent=glm::max(glm::abs(bounds.lo),glm::abs(bounds.hi));
    if (glm::any(glm::greaterThan(extent,glm::vec3(1e6f)))) return false;
    const auto pad=glm::max(glm::vec3(.001f),extent*4e-6f);
    lower=glm::floor((bounds.lo-pad)/cell)*cell;
    upper=(glm::floor((bounds.hi+pad)/cell)+1.f)*cell;
    dims=glm::ivec3((upper-lower)/cell);
    size_t cells=size_t(dims.x)*dims.y*dims.z;
    // Keep the BVH for sparse worlds, degenerate distributions or large
    // coordinates where grid resolution would consume excessive memory.
    if (!cells || cells>std::min<size_t>(count*8,maxCells)) return false;
    std::vector<uint32_t> offsets(cells+1);
    const uint32_t row=dims.x,plane=row*dims.z;
    std::vector<Range> ranges;
    ranges.reserve(count);
    if (!visit([&](const auto& obj) {
      auto lo=glm::ivec3((obj.bounds.lo-pad-lower)/cell);
      auto hi=glm::ivec3((obj.bounds.hi+pad-lower)/cell);
      // lower is rounded down from the minimum padded bound, so both
      // coordinates are nonnegative. Subtraction can round up at the far end.
      lo=glm::min(lo,dims-1);
      hi=glm::min(hi,dims-1);
      const auto span=hi-lo;
      if (glm::any(glm::greaterThan(span,glm::ivec3(1)))) return false;
      const uint32_t first=lo.x+row*lo.z+plane*lo.y;
      const uint32_t axes=span.x+2*span.z+4*span.y;
      const Range range{{obj.id,obj.ref},first|(axes<<24)};
      bool ok=true;
      range.forEach(row,plane,[&](uint32_t i){ok &= ++offsets[i+1]<=512;});
      if (ok) ranges.push_back(range);
      return ok;
    })) return false;
    // Long unobstructed rays through tightly packed boards can otherwise
    // test dozens of transforms per step. Ignore empty cells in this mean.
    size_t occupied=0;
    for (size_t i=1;i<=cells;++i) {
      occupied+=offsets[i]!=0;
      offsets[i]+=offsets[i-1];
    }
    if (offsets.back()>16*occupied) return false;
    refs.resize(offsets.back());
    // Decrement end cursors in place. Equal-depth ties use instance ID.
    for (const auto& range:ranges)
      range.forEach(row,plane,[&](uint32_t i){ refs[--offsets[i+1]]=range.ref; });
    std::move(offsets.begin()+1,offsets.end(),offsets.begin());
    offsets.back()=uint32_t(refs.size());
    starts=std::move(offsets);
    return true;
  }

  template<class Test>
  void trace(glm::vec3 origin,glm::vec3 dir,float& limit,Test&& test) const {
    if (starts.empty()) return;
    // Double precision for cell stepping only. Actual surface tests retain
    // the same float ray, inverse matrix and tie breakers as the BVH.
    const glm::dvec3 o(origin), d(dir);
    double enter=0,exit=limit;
    glm::dvec3 inv;
    glm::ivec3 step;
    for (int k=0;k<3;++k) {
      if (d[k]==0) {
        if (o[k]<lower[k] || o[k]>upper[k]) return;
        inv[k]=1e100;
        step[k]=0;
        continue;
      }
      inv[k]=1./d[k];
      step[k]=d[k]>0 ? 1 : -1;
      double a=(lower[k]-o[k])*inv[k], b=(upper[k]-o[k])*inv[k];
      enter=std::max(enter,std::min(a,b));
      exit=std::min(exit,std::max(a,b));
    }
    if (enter>exit) return;
    auto local=o-glm::dvec3(lower);
    auto pos=glm::clamp(glm::ivec3((local+d*enter)/double(cell)),glm::ivec3(0),dims-1);
    glm::dvec3 next;
    for (int k=0;k<3;++k)
      next[k]=step[k] ? ((pos[k]+(step[k]>0))*cell-local[k])*inv[k] : 1e100;
    const auto delta=glm::abs(inv)*double(cell);
    for (;;) {
      int i=pos.x+dims.x*(pos.z+dims.z*pos.y);
      for (uint32_t j=starts[i];j<starts[i+1];++j) test(refs[j].placement,refs[j].transform,false);
      const int xy=next.x<=next.y ? 0 : 1;
      const int k=next[xy]<=next.z ? xy : 2;
      if (next[k]>std::min(exit,double(limit))) return;
      pos[k]+=step[k];
      if (unsigned(pos[k])>=unsigned(dims[k])) return;
      next[k]+=delta[k];
    }
  }
};

struct CpuDetailIndex {
  CpuDetailGrid blocks,signs;
  template<class Visit>
  bool build(size_t count,bool sign,const Visit& visit) {
    return (sign ? signs : blocks).build(count,visit);
  }
};

} // namespace tuff::vkc
