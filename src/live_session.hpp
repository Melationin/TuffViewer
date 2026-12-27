#pragma once
#include "live_api.hpp"
#include "live_items.hpp"
#include "live_models.hpp"
#include "live_grid.hpp"
#include "viewer_scene.hpp"
#include "schematic_loader.hpp"
#include <deque>
#include <optional>
#include <sstream>
#include <unordered_map>

namespace viewer {
struct Biome {
  const char* label;
  float temperature, rainfall;
  uint32_t water, grass=0, foliage=0;
  bool humid=false;
  std::array<uint16_t,3> tint(const tuff::vkc::BiomeColormapData& maps) const {
    auto rgb=[](uint32_t c) {
      return tuff::vkc::BiomeColormapData::packRgb565(uint8_t(c>>16),uint8_t(c>>8),uint8_t(c));
    };
    return {grass ? rgb(grass) : maps.sampleGrassRgb565(temperature,rainfall),
            foliage ? rgb(foliage) : maps.sampleFoliageRgb565(temperature,rainfall),rgb(water)};
  }
};
// Uniform presets from 26.1 worldgen/biome. Swamp grass uses one of its
// two colours rather than the position-dependent noise modifier.
inline constexpr Biome biomes[]{
  {"平原",.8f,.4f,0x3f76e4}, {"森林",.7f,.8f,0x3f76e4},
  {"沙漠",2.f,0.f,0x3f76e4}, {"丛林",.95f,.9f,0x3f76e4,0,0,true},
  {"沼泽",.8f,.9f,0x617b64,0x6a7039,0x6a7039,true},
  {"樱花树林",.5f,.8f,0x5db7ef,0xb6db61,0xb6db61},
  {"恶地",2.f,0.f,0x3f76e4,0x90814d,0x9e814d},
  {"积雪的平原",0.f,.5f,0x3f76e4}, {"针叶林",.25f,.8f,0x3f76e4}
};

struct LiveHit { Cell block, adjacent; double depth=0; };
struct Sight {
  std::array<double,3> eye,forward,right,up;
  double halfW,halfH,focal;
  Sight(const Camera& camera, int w,int h) {
    auto& p=camera.pose;
    double c=std::cos(p.yaw),s=std::sin(p.yaw),cp=std::cos(p.pitch),sp=std::sin(p.pitch);
    eye={p.x,p.y,p.z}; forward={c*cp,sp,s*cp}; right={-s,0,c}; up={-c*sp,cp,-s*sp};
    halfW=w*.5; halfH=h*.5; focal=halfH/std::tan(camera.fov*Camera::pi/360.);
  }
  bool project(double x,double y,double z,float& sx,float& sy) const {
    auto dot=[&](auto& d){return (x-eye[0])*d[0]+(y-eye[1])*d[1]+(z-eye[2])*d[2];};
    double depth=dot(forward);
    if(depth<.025) return false;
    sx=float(halfW+focal*dot(right)/depth);
    sy=float(halfH-focal*dot(up)/depth);
    return true;
  }
  const LiveEntity* pickVehicle(const std::vector<LiveEntity>& entities,double limit) const {
    const LiveEntity* result=nullptr;
    for(const auto& e:entities) {
      const std::string_view type=e.type;
      const bool boat=type.ends_with("_chest_boat") || type=="bamboo_chest_raft";
      const bool mule=type=="mule";
      if(!boat && !mule && !type.ends_with("minecart")) continue;
      const double radius=boat?.6875:mule?.6982422:.49;
      const double height=boat?.5625:mule?1.6:.7;
      const double low[]{e.x-radius,e.y,e.z-radius},high[]{e.x+radius,e.y+height,e.z+radius};
      double enter=0,leave=limit;
      for(int i=0;i<3;i++) {
        if(std::abs(forward[i])<1e-12) {
          if(eye[i]<low[i] || eye[i]>high[i]) {leave=-1;break;}
          continue;
        }
        double a=(low[i]-eye[i])/forward[i],b=(high[i]-eye[i])/forward[i];
        enter=std::max(enter,std::min(a,b));
        leave=std::min(leave,std::max(a,b));
      }
      if(enter<=leave && enter<limit) {result=&e;limit=enter;}
    }
    return result;
  }
  template<class View> std::optional<LiveHit> aim(View* sim) const { return pick(sim,halfW,halfH); }
  const LiveEntity* aimVehicle(const LiveGrid* grid,const std::vector<LiveEntity>& entities) const {
    // Test the first solid cell behind rails/water as the occlusion limit.
    auto block=pick(grid,halfW,halfH,true);
    return pickVehicle(entities,block?block->depth:1e12);
  }
  template<class View> std::optional<LiveHit> pick(View* sim,double mx,double my,bool vehicleRay=false) const {
    // Intersect the loaded columns first so even distant cameras work.
    auto info=liveInfo(sim);
    int lo[]{info.min.x,info.min.y,info.min.z},hi[]{info.max.x,info.max.y,info.max.z};
    double d[3],begin=0,end=1e12;
    int face=-1;
    for(int i=0;i<3;i++){
      d[i]=forward[i]+((mx-halfW)*right[i]+(halfH-my)*up[i])/focal;
      if(std::abs(d[i])<1e-12){
        if(eye[i]<lo[i] || eye[i]>=hi[i]+1) return {};
        d[i]=0; continue;
      }
      double a=(lo[i]-eye[i])/d[i], b=(hi[i]+1-eye[i])/d[i];
      if(a>b) std::swap(a,b);
      if(a>begin){begin=a;face=i;}
      end=std::min(end,b);
    }
    if(end<=begin) return {};
    int p[3],step[3];
    double next[3],delta[3];
    for(int i=0;i<3;i++) {
      p[i]=int(std::floor(eye[i]+(begin+1e-7)*d[i]));
      step[i]=d[i]>0 ? 1 : -1;
      next[i]=d[i] ? (p[i]+(d[i]>0)-eye[i])/d[i] : 1e30;
      delta[i]=d[i] ? std::abs(1./d[i]) : 1e30;
    }
    while(begin<end) {
      Cell hit{p[0],p[1],p[2]};
      if(auto id=liveAt(sim,hit)) {
        bool occludes=true;
        if(vehicleRay) {
          std::string_view name=liveState(sim,id);
          name=name.substr(0,name.find('['));
          if(name.starts_with("minecraft:")) name.remove_prefix(10);
          occludes=name!="water" && name!="rail" && !name.ends_with("_rail");
        }
        if(occludes) {
          if(face>=0) p[face]-=step[face];
          return LiveHit{hit,{p[0],p[1],p[2]},begin};
        }
      }
      face=int(std::min_element(next,next+3)-next);
      begin=next[face]; next[face]+=delta[face]; p[face]+=step[face];
    }
    return {};
  }
};

enum class BlockAction { Break, Use, Place, Pick, Open };
struct BlockTarget { BlockAction action; Cell pos; };

template<class View> BlockTarget targetBlock(View* sim, LiveHit hit, int button, bool sneak) {
  if(button==0) return {BlockAction::Break,hit.block};
  if(button==2) return {BlockAction::Pick,hit.block};
  auto id=liveAt(sim,hit.block);
  if(!sneak && liveIsContainer(id)) return {BlockAction::Open,hit.block};
  std::string_view name=liveState(sim,id);
  auto block=name.substr(0,name.find('['));
  if(!sneak && (block=="lever" || block=="note_block" ||
                block.ends_with("_fence_gate") || block.ends_with("_button")))
    return {BlockAction::Use,hit.block};
  return {BlockAction::Place,hit.adjacent};
}

// Measure completed ticks over roughly one second of wall time. Sampling
// from the UI keeps timing and smoothing out of the simulation loop.
class LiveThroughput {
  using Clock=std::chrono::steady_clock;
  struct Sample {Clock::time_point time; uint64_t ticks;};
  std::deque<Sample> samples;
  double value=0;
public:
  void reset(uint64_t ticks) {
    samples.clear();
    samples.push_back({Clock::now(),ticks});
    value=0;
  }
  double read(uint64_t ticks) {
    const auto now=Clock::now();
    if(samples.empty() || now-samples.back().time<std::chrono::milliseconds(200)) return value;
    const auto cutoff=now-std::chrono::seconds(1);
    while(samples.size()>1 && samples[1].time<=cutoff) samples.pop_front();
    const auto& base=samples.front();
    value=double(ticks-base.ticks)/std::chrono::duration<double>(now-base.time).count();
    samples.push_back({now,ticks});
    return value;
  }
};

class LiveSession {
  std::unique_ptr<Live,decltype(&liveClose)> handle{nullptr,liveClose};
  tuff::vkc::ModelBaker baker;
  std::unordered_map<uint32_t,uint16_t> models{{0,0}};
  uint32_t atlasCount=0;
  bool first=true;
  LiveGrid mirror;
  LiveCapture capture;
  std::unique_ptr<LiveWorker> worker;
  Cell inspected{},requested{};
  std::string description;
  std::unique_ptr<LiveInventory> inventory;
  LiveThroughput throughput;
  int sentRate=0;
  bool retry=false;
  LiveModels liveModels;
  uint16_t model(uint32_t id) {
    if (auto i=models.find(id); i!=models.end()) return i->second;
    std::string spec=liveState(&mirror,id);
    auto bracket=spec.find('[');
    auto name=spec.substr(0,bracket);
    std::vector<std::pair<std::string,std::string>> props;
    if(bracket!=std::string::npos){
      std::istringstream fields(spec.substr(bracket+1,spec.size()-bracket-2));
      for(std::string kv;std::getline(fields,kv,',');) {
        auto a=kv.find('=');
        props.emplace_back(kv.substr(0,a),kv.substr(a+1));
      }
    }
    auto sid=baker.internBlockState(name,props);
    if(tuff::vkc::needsFixedModel(name)) liveModels.markFixed(id);
    // A TNT block can become a rendered entity without another block edit.
    if(first && name=="tnt") liveModels.primeTnt();
    // An extending piston introduces a moving block and a head even if
    // neither exists in the input. Reuse the device across those frames.
    if(name=="piston" || name=="sticky_piston") {
      const char* type=name=="sticky_piston"?"sticky":"normal";
      for(const auto& [key,facing]:props) if(key=="facing") {
        // A sticky piston also creates normal movers for its payload.
        for(const char* mover:{"normal","sticky"})
          baker.internBlockState("moving_piston",{{"facing",facing},{"type",mover}});
        for(const char* value:{"false","true"})
          baker.internBlockState("piston_head",{{"facing",facing},{"type",type},{"short",value}});
      }
    }
    // A detached wall in a moving assembly loses its side connections.
    if(name.ends_with("_wall")) {
      auto detached=props;
      for(auto& [k,v]:detached) {
        if(k=="north" || k=="south" || k=="west" || k=="east") v="none";
        if(k=="up") v="true";
      }
      baker.internBlockState(name,detached);
    }
    // Prime the other half of common redstone switches so an edge can
    // reuse the texture atlas and GPU device.
    for(auto& [k,v]:props)
      if(k=="lit" || k=="powered" || k=="triggered" || k=="enabled" || k=="extended" || k=="open") {
        std::string old=v;
        v=v=="true"?"false":"true";
        baker.internBlockState(name,props);
        v=old;
      }
    return models.emplace(id,sid).first->second;
  }
public:
  int biome=0;
  std::string slotMessage;
  CreativeInventory creative;
  tuff::vkc::JarArchive icons;
  Live* get() const {
    if(worker) throw std::logic_error("Simulation thread owns this world");
    return handle.get();
  }
  LiveInfo info() const {return worker?mirror.info:liveInfo(get());}
  const LiveGrid* view() const {return &mirror;}
  uint64_t ack=0;
  double mspt=0;
  void startWorker() {
    if(worker || first) throw std::logic_error("Initial snapshot required");
    worker=std::make_unique<LiveWorker>(handle.get(),std::move(capture),requested);
  }
  void runAt(int rate) {
    if(!worker) return;
    rate=std::clamp(rate,0,maxLiveTps);
    if(rate==sentRate) return;
    if(!sentRate && rate) throughput.reset(worker->automaticTicks());
    worker->rate(rate);
    sentRate=rate;
  }
  double actualTps() {
    return worker && sentRate ? throughput.read(worker->automaticTicks()) : 0;
  }
  std::string inspect(Cell p) {
    if(worker && requested!=p) {worker->inspect(p);requested=p;}
    return inspected==p?description:liveState(&mirror,mirror.at(p));
  }
  uint64_t fuel(int cart,double x,double z) {
    return worker->fuel(cart,x,z,creative.held().id);
  }
  uint64_t watch(Cell p,bool on,int cart=0) {
    inventory.reset();
    requested=p;
    return worker->inspect(p,on,cart);
  }
  const LiveInventory* contents(Cell p) const {return inspected==p?inventory.get():nullptr;}
  uint64_t edit(const LiveSlot& slot,SlotAction action,const std::string& id) {
    slotMessage.clear();
    return worker->edit(slot,action,id);
  }
  const auto& entities() const {return liveModels.entities();}
  size_t movingCount() const {return liveModels.movingCount();}
  bool showPistons=true;
  void setPistons(bool enabled) {
    showPistons=enabled;
    if(worker) worker->pistons(enabled);
    else capture.showPistons=enabled;
  }
  LiveSession(const dda::RenderOptions& src, Cell dest, int preset, std::string* notice=nullptr):biome(preset) {
    if(_wcsicmp(src.schematicPath.extension().c_str(),L".litematic"))
      throw std::runtime_error("模拟需要 .litematic 文件");
    LiveError e;
    handle.reset(liveOpen(src.schematicPath.c_str(),dest,biomes[biome].humid,&e));
    if(notice) *notice=e.warning;
    if(!handle) throw std::runtime_error(e.text);
    mirror.initialize(liveInfo(get()));
    if(icons.open(src.clientJarPath)) {
      std::unordered_map<std::string,std::string> names;
      tuff::vkc::loadZhCnBlockNames(icons,names,true);
      for(auto& item:creative.items) {
        auto it=names.find("minecraft:"+item.id);
        if(it==names.end() || it->second.empty()) continue;
        // Keep built-in Chinese names if the pack only has English labels.
        if(item.label==item.id || std::any_of(it->second.begin(),it->second.end(),[](unsigned char c){return c>=128;}))
          item.label=std::move(it->second);
      }
    }
    requested=dest;
    if(!baker.init(src.clientJarPath,{})) throw std::runtime_error("无法加载方块材质");
    liveModels.loadAppearance(get(),[this](uint32_t id) {
      mirror.names.try_emplace(id,liveState(get(),id));
      return model(id);
    });
  }
  void setBiome(int i,Projection& scene) {
    biome=i;
    if(worker) worker->humidity(biomes[i].humid);
    else liveHumidity(get(),biomes[i].humid);
    scene.cfg.biomeTint=biomes[i].tint(baker.colormaps());
    scene.passCount=0;
  }
  uint64_t set(Cell p,const char* state) {
    if(worker) return worker->set(p,state);
    LiveError e;
    if(!liveSet(get(),p,state,&e)) throw std::runtime_error(e.text);
    return 0;
  }
  uint64_t step(int n) {
    if(worker) {sentRate=0;return worker->step(n);}
    LiveError e;
    if(!liveStep(get(),n,&e)) throw std::runtime_error(e.text);
    return 0;
  }
  bool refresh(const dda::RenderOptions& src,std::unique_ptr<Projection>& target) {
    using namespace tuff::vkc;
    std::optional<LiveFrame> next;
    if(worker) next=worker->take();
    else next=capture.capture(get(),requested,first);
    if(!next && !retry) return false;
    std::string failure;
    bool entityChange=false;
    const bool recovering=retry;
    retry=true;
    if(next) {
      ack=next->ack;
      mspt=next->mspt;
      inspected=next->inspected;
      description=next->description;
      inventory=std::move(next->inventory);
      if(!next->slotMessage.empty()) slotMessage=std::move(next->slotMessage);
      failure=std::move(next->error);
      mirror.apply(*next,[this,&entityChange](Cell pos,uint32_t old,uint32_t id){
        const auto sid=model(id);
        entityChange |= liveModels.updateFixed(pos,old,id,sid);
        return sid;
      });
      entityChange |= liveModels.collect(next->entities);
      entityChange|=liveModels.collectMoving(next->moving,[this](uint32_t id){return model(id);});
      first=false;
    }
    const bool blockChange=!mirror.changedGrid.empty() || !mirror.changedPages.empty();
    const bool rebuild=recovering || !target;
    const bool meshes=rebuild || liveModels.dirtyAtlas();
    const bool assets=meshes || atlasCount!=baker.internedStateCount();
    auto [p,n,lo,hi,gt,chunks,entityCount,regions]=mirror.info;
    if(assets) {
      dda::Scene world;
      liveModels.prepare(baker);
      world.assets=baker.finalizeAssetPack();
      if(meshes) liveModels.bake(world,baker,p);
      if(rebuild) {
        world.bounds={p.x,p.y,p.z,p.x+n.x-1,p.y+n.y-1,p.z+n.z-1};
        world.world=mirror.data;
        target=std::make_unique<Projection>(src,world);
        target->cfg.biomeTint=biomes[biome].tint(baker.colormaps());
      } else {
        std::string error;
        target->prepareAssets(world);
        if(!target->gpu.replaceModels(world.assets,meshes?&world.details:nullptr,error))
          renderFailure(error);
      }
      atlasCount=baker.internedStateCount();
    }
    if(!rebuild && blockChange) {
      std::string error;
      if(!target->gpu.patchVoxels(mirror.data,mirror.changedGrid,mirror.changedPages,error))
        renderFailure(error);
    }
    const bool changed=rebuild || blockChange || entityChange;
    if(rebuild || blockChange) {
      auto [firstLayer,lastLayer]=mirror.occupiedLayers();
      target->cfg.firstLayer=firstLayer;
      target->cfg.lastLayer=lastLayer;
    }
    if(changed) target->passCount=0;
    target->info.sizeX=n.x;target->info.sizeY=n.y;target->info.sizeZ=n.z;
    target->info.nonAirBlocks=mirror.blocks;
    if(meshes || entityChange) liveModels.upload(*target);
    target->entityCount=entityCount;
    retry=false;
    if(!failure.empty()) {sentRate=0;throw std::runtime_error(failure);}
    return changed;
  }
};
} // namespace viewer
