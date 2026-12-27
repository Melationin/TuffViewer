#pragma once
#include "live_worker.hpp"
#include "vk_types.hpp"
#include <unordered_map>
#include <array>
#include <algorithm>
#include <stdexcept>

namespace viewer {
// Keep the static preview's compressed representation untouched. Live pages
// use the shader's direct 16-bit format so a changed cell has a stable offset.
class LiveGrid {
  struct Page {
    std::array<uint32_t,4096> states{};
    std::array<uint8_t,64> occupancy{};
    unsigned used=0;
    bool touched=false;
  };
  std::vector<Page> pages;
  std::vector<unsigned> layerPages;
  std::vector<uint32_t> freeSlots, touched;
  uint32_t index(Cell p) const {
    return ((p.x-info.min.x)>>4)+data.dimSecX*(((p.z-info.min.z)>>4)+
           data.dimSecZ*((p.y-info.min.y)>>4));
  }
  static unsigned local(Cell p) {return (p.x&15)+16*(p.z&15)+256*(p.y&15);}
  uint32_t allocate() {
    if(!freeSlots.empty()) {
      auto slot=freeSlots.back();
      freeSlots.pop_back();
      return slot;
    }
    const auto slot=uint32_t(pages.size());
    if(slot==data.brickMeta.size()) {
      const size_t size=std::max<size_t>(8,slot+slot/4+1);
      data.brickMeta.resize(size);
      data.brickVoxels.resize(size*2048);
    }
    pages.emplace_back();
    data.brickMeta[slot]={0,0,slot*2048,4};
    return slot;
  }
public:
  LiveInfo info{};
  tuff::vkc::RaymarchWorldData data;
  std::unordered_map<uint32_t,std::string> names{{0,"air"}};
  std::vector<uint32_t> changedGrid, changedPages;
  uint64_t blocks=0;
  void initialize(LiveInfo initial) {
    info=initial;
    data.minSecX=info.min.x>>4; data.minSecY=info.min.y>>4; data.minSecZ=info.min.z>>4;
    data.dimSecX=(info.max.x-info.min.x+1)/16;
    data.dimSecY=(info.max.y-info.min.y+1)/16;
    data.dimSecZ=(info.max.z-info.min.z+1)/16;
    layerPages.resize(data.dimSecY);
    data.sectionGrid.resize(size_t(data.dimSecX)*data.dimSecY*data.dimSecZ);
  }
  // Inclusive section indices relative to minSecY. An empty interval is
  // valid: the voxel pass still supplies the sky and depth for entities.
  std::pair<int,int> occupiedLayers() const {
    int lo=0, hi=int(layerPages.size())-1;
    while(lo<=hi && !layerPages[lo]) ++lo;
    while(hi>=lo && !layerPages[hi]) --hi;
    return {lo,hi};
  }
  uint32_t at(Cell p) const {
    if(p.x<info.min.x || p.x>info.max.x || p.y<info.min.y || p.y>info.max.y ||
       p.z<info.min.z || p.z>info.max.z) return 0;
    int entry=data.sectionGrid[index(p)];
    return entry?pages[entry-1].states[local(p)]:0;
  }
  template<class Model> void apply(LiveFrame& frame,Model model) {
    info=frame.info;
    changedGrid.clear(); changedPages.clear(); touched.clear();
    for(auto& [id,name]:frame.names) names.try_emplace(id,std::move(name));
    for(auto [p,id]:frame.changes) {
      auto grid=index(p);
      int32_t& entry=data.sectionGrid.at(grid);
      if(!entry) {
        if(!id) continue;
        entry=int(allocate()+1);
        ++layerPages[(p.y-info.min.y)>>4];
        changedGrid.push_back(grid);
      }
      const auto slot=uint32_t(entry-1);
      auto& page=pages[slot];
      const unsigned i=local(p);
      if(page.states[i]==id) continue;
      const auto sid=model(p,page.states[i],id);
      if(!page.touched) {
        page.touched=true;
        touched.push_back(grid);
      }
      const auto bit=((p.x&15)>>2)+((p.z&12))+((p.y&12)<<2);
      auto& count=page.occupancy[bit];
      auto& meta=data.brickMeta[slot];
      auto& mask=bit<32?meta.maskLo:meta.maskHi;
      auto& word=data.brickVoxels[meta.dataOffset+(i>>1)];
      const auto shift=(i&1u)*16;
      const bool occupied=((word>>shift)&65535u)!=0;
      if(occupied && !sid) {
        --blocks;
        if(!--count) mask&=~(1u<<(bit&31));
      } else if(!occupied && sid) {
        ++blocks;
        if(!count++) mask|=1u<<(bit&31);
      }
      if(!page.states[i]) ++page.used;
      if(!id) --page.used;
      page.states[i]=id;
      word=(word&~(65535u<<shift))|(uint32_t(sid)<<shift);
    }
    for(auto grid:touched) {
      auto& entry=data.sectionGrid[grid];
      const auto slot=uint32_t(entry-1);
      auto& page=pages[slot];
      page.touched=false;
      if(page.used) changedPages.push_back(slot);
      else {
        entry=0;
        freeSlots.push_back(slot);
        --layerPages[grid/(data.dimSecX*data.dimSecZ)];
        changedGrid.push_back(grid);
      }
    }
    data.brickCount=uint32_t(pages.size()-freeSlots.size());
  }
};
inline LiveInfo liveInfo(const LiveGrid* grid){return grid->info;}
inline uint32_t liveAt(const LiveGrid* grid,Cell p){return grid->at(p);}
inline const char* liveState(const LiveGrid* grid,uint32_t id){return grid->names.at(id).c_str();}
} // namespace viewer
