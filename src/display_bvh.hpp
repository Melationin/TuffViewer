#pragma once

#include "entity_types.hpp"
#include <algorithm>
#include <bit>
#include <stdexcept>

namespace tuff::vkc {

// Word offsets relative to the header. Nodes are lo.xyz, right, hi.xyz, axis.
// Internal nodes use bit 2 of the axis word to mark a crossing split.
// The left child immediately follows the node. Leaves use right=0, axis=state
// and append centre.xyz and three rows of the inverse linear transform.
inline std::vector<uint32_t> buildDisplayBvh(std::vector<TranslucentDisplay>& boxes) {
  if (boxes.empty()) return {};
  // Splits stay within one of the median, so the largest child has at
  // most ceil(n/2)+1 entries. Below 4 use the median. Even at the buffer
  // limit this fits the 32-entry traversal stack.
  if (boxes.size()>UINT32_MAX/28u) throw std::length_error("Display buffer too large");
  std::vector<uint32_t> data;
  data.reserve(28*boxes.size());
  data.push_back(0); // reserve offset zero for the null child
  auto append=[&](const auto& values) {
    for (float v:values) data.push_back(std::bit_cast<uint32_t>(v));
  };
  auto build=[&](auto&& self, auto first, auto last)->uint32_t {
    auto lo=first->lo, hi=first->hi, a=first->center, b=a;
    for (auto it=first+1;it!=last;++it) {
      for (int d=0;d<3;++d) {
        lo[d]=std::min(lo[d],it->lo[d]);
        hi[d]=std::max(hi[d],it->hi[d]);
        a[d]=std::min(a[d],it->center[d]);
        b[d]=std::max(b[d],it->center[d]);
      }
    }
    const auto node=uint32_t(data.size());
    append(lo); data.push_back(0);
    append(hi); data.push_back(first->state);
    if (last-first==1) {
      append(first->center); append(first->inverse);
      return node;
    }
    // Prefer separation relative to object size, e.g. across a stack
    // of very wide but thin panes rather than along their width.
    int axis=0;
    float best=-1;
    for (int d=0;d<3;++d) {
      const float score=(b[d]-a[d])/std::max(1e-20f,hi[d]-lo[d]);
      if (score>best) { best=score; axis=d; }
    }
    auto mid=first+(last-first)/2;
    std::nth_element(first,mid,last,[axis](const auto& x,const auto& y) {
      return x.center[axis]<y.center[axis];
    });
    // A pair straddling the median would otherwise force nearest-hit
    // searches over both halves, even if all other panes are separated.
    auto byHi=[axis](const auto& x,const auto& y) { return x.hi[axis]<y.hi[axis]; };
    auto byLo=[axis](const auto& x,const auto& y) { return x.lo[axis]<y.lo[axis]; };
    auto leftMax=std::max_element(first,mid,byHi);
    auto rightMin=std::min_element(mid,last,byLo);
    bool crossing=leftMax->hi[axis]>rightMin->lo[axis];
    if (crossing && last-first>=4) {
      auto fits=[&](auto begin,auto end,auto skip,auto predicate) {
        for (auto it=begin;it!=end;++it)
          if (it!=skip && !predicate(*it)) return false;
        return true;
      };
      const float upper=std::max(leftMax->hi[axis],rightMin->hi[axis]);
      const float lower=std::min(leftMax->lo[axis],rightMin->lo[axis]);
      if (fits(mid,last,rightMin,[&](const auto& box){return box.lo[axis]>=upper;})) {
        std::iter_swap(mid,rightMin);
        ++mid;
        crossing=false;
      } else if (fits(first,mid,leftMax,[&](const auto& box){return box.hi[axis]<=lower;})) {
        --mid;
        std::iter_swap(mid,leftMax);
        crossing=false;
      }
    }
    self(self,first,mid);
    const auto right=self(self,mid,last);
    data[node+3]=right;
    data[node+7]=uint32_t(axis) | (crossing ? 4u : 0u);
    return node;
  };
  build(build,boxes.begin(),boxes.end());
  return data;
}

} // namespace tuff::vkc
