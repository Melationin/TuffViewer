#pragma once
#include "live_api.hpp"
#include "entity_mesher.hpp"
#include "viewer_scene.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <cstring>
#include <map>
#include <unordered_set>
#include <tuple>
#include <unordered_map>

namespace viewer {
// Bake one neutral pose per distinct model. The mesher can generate several
// draw calls for a single entity (e.g. a cart and its cargo).
class LiveModels {
  using Instance=tuff::vkc::EntityInstanceGpu;
  struct Part { uint32_t mesh; Instance local; };
  std::vector<tuff::vkc::SchematicEntity> prototypes;
  std::unordered_map<std::string,size_t> types;
  std::vector<std::vector<Part>> parts;
  std::vector<LiveEntity> current;
  std::vector<LiveMovingBlock> moving;
  std::unordered_map<uint32_t,size_t> blockTypes;
  std::vector<size_t> blockIndices;
  std::vector<size_t> indices;
  std::vector<std::vector<Instance>> byMesh;
  std::vector<Instance> packed;
  // One entry per visible special block. Keep the common voxel-only path
  // independent of schematic volume after the first snapshot.
  struct Fixed { Cell pos; size_t prototype; };
  using Key=std::tuple<int,int,int>;
  std::map<Key,Fixed> fixed;
  std::map<Key,size_t> decorationAt;
  std::vector<tuff::vkc::SchematicBlockDetail> decorations;
  std::unordered_map<int,LiveDisplay> displays;
  std::unordered_set<uint32_t> fixedStates;
  Cell origin{};
  bool needsBake=false;

  size_t intern(const LiveEntity& e) {
    std::string key=std::string(e.type)+":"+e.resource;
    const auto display=displays.find(e.id);
    if(display!=displays.end()) {
      const auto& d=display->second;
      if(d.hasState) key+=":b"+std::to_string(d.state);
      if(d.hasOffset) key+=":y"+std::to_string(d.offset);
    }
    auto [it,added]=types.try_emplace(key,prototypes.size());
    if(added) {
      auto& model=prototypes.emplace_back();
      model.id=std::string_view(e.type)=="projectile"?"item":e.type;
      if(model.id.ends_with("_chest_boat"))
        model.variantStr=model.id.substr(0,model.id.size()-11);
      if(model.id=="bamboo_chest_raft") {model.id="chest_boat";model.variantStr="bamboo";}
      if(model.id=="pig") model.variantStr=e.resource;
      if(model.id=="furnace_minecart") model.cartHasFuel=std::string_view(e.resource)=="lit";
      if(model.id=="mule") model.chestedHorse=true; // Only chested mules are imported.
      if(display!=displays.end()) {
        const auto& d=display->second;
        if(d.hasState) model.cartModel=uint16_t(d.state);
        if(d.hasOffset) model.cartDisplayOffset=d.offset;
      }
      model.yaw=180; // identity in buildEntityRenderScene
      if(model.id=="item") model.itemId=e.resource;
      if(model.id=="falling_block") model.blockStateName=e.resource;
      needsBake=true;
    }
    return it->second;
  }

  glm::mat4 pose(const LiveEntity& e) const {
    glm::vec3 pos(float(e.x-origin.x),float(e.y-origin.y),float(e.z-origin.z));
    const std::string_view kind=e.type;
    float yaw=0, pitch=0, scale=1;
    if(kind=="item") {
      const float phase=e.age*.1f+e.id*2.4f;
      pos.y+=.07f*std::sin(phase);
      yaw=phase*.5f;
    } else if(kind=="projectile") {
      pos.y-=.24f;
      yaw=glm::radians(180.f-e.yaw);
      pitch=glm::radians(e.pitch);
    } else if(kind.ends_with("minecart") || kind.ends_with("_chest_boat") || kind=="bamboo_chest_raft" || kind=="mule" || kind=="villager" || kind=="pig" ||
              kind=="zombie" || kind=="zombified_piglin" || kind=="iron_golem") {
      yaw=glm::radians(180.f-e.yaw);
      pitch=glm::radians(-e.pitch);
    } else if(kind=="tnt") {
      float swell=std::clamp(1.f-float(e.fuse)/10.f,0.f,1.f);
      scale+=.3f*swell*swell*swell*swell;
    }
    auto result=glm::translate(glm::mat4(1),pos);
    if(yaw) result=glm::rotate(result,yaw,glm::vec3(0,1,0));
    if(pitch) result=glm::rotate(result,pitch,glm::vec3(0,0,1));
    if(scale!=1) result=glm::scale(result,glm::vec3(scale));
    return result;
  }

public:
  const std::vector<LiveEntity>& entities() const {return current;}
  template<class Model>
  void loadAppearance(Live* world,Model model) {
    LiveDecoration layer{};
    for(size_t i=0;liveDecoration(world,i,&layer);++i) {
      const auto [x,y,z]=layer.pos;
      auto [it,added]=decorationAt.try_emplace(Key{x,y,z},decorations.size());
      if(added) decorations.emplace_back();
      auto& d=decorations[it->second];
      if(layer.side<0) {
        if(d.patterns.size()<16) d.patterns.emplace_back(layer.pattern,layer.color);
      } else d.sherds.at(layer.side)=layer.pattern;
    }
    LiveDisplay d{};
    for(size_t i=0;liveDisplay(world,i,&d);++i) {
      if(d.hasState) d.state=model(d.state);
      displays.emplace(d.entity,d);
    }
  }
  void markFixed(uint32_t state) { fixedStates.insert(state); }
  bool updateFixed(Cell p,uint32_t old,uint32_t state,uint16_t sid) {
    if(fixedStates.empty()) return false;
    const Key key{p.x,p.y,p.z};
    const bool remove=fixedStates.contains(old);
    if(remove) {
      fixed.erase(key);
      decorationAt.erase(key);
    }
    if(!fixedStates.contains(state)) return remove;
    const auto it=decorationAt.find(key);
    std::string type="fixed:"+std::to_string(sid);
    if(it!=decorationAt.end()) type+=":"+std::to_string(it->second);
    auto [entry,added]=types.try_emplace(type,prototypes.size());
    if(added) {
      auto& model=prototypes.emplace_back();
      model.id="fixed_block";
      model.detailState=sid;
      if(it!=decorationAt.end()) model.decoration=it->second;
      needsBake=true;
    }
    fixed.insert_or_assign(key,Fixed{p,entry->second});
    return true;
  }
  void primeTnt() {
    LiveEntity primed{};
    std::strcpy(primed.type,"tnt");
    intern(primed);
  }
  size_t movingCount() const {return moving.size();}
  template<class Model>
  bool collectMoving(std::vector<LiveMovingBlock>& scratch, Model model) {
    if(moving==scratch) return false;
    blockIndices.clear();
    for(const auto& block:scratch) {
      auto [it,added]=blockTypes.try_emplace(block.state,prototypes.size());
      if(added) {
        const auto id=model(block.state);
        auto& proto=prototypes.emplace_back();
        proto.id="moving_block";
        proto.movingState=id;
        needsBake=true;
      }
      blockIndices.push_back(it->second);
    }
    moving.swap(scratch);
    return true;
  }
  bool dirtyAtlas() const {return needsBake;}
  bool collect(std::vector<LiveEntity>& scratch) {
    if(scratch==current) return false;
    indices.clear();
    for(const auto& e:scratch) indices.push_back(intern(e));
    current.swap(scratch);
    return true;
  }

  void prepare(tuff::vkc::ModelBaker& baker) const {
    if(prototypes.empty()) return;
    baker.internBlockState("minecraft:birch_planks",{});
    tuff::vkc::preInternEntityBlockStates(prototypes,baker);
  }
  void bake(dda::Scene& scene,tuff::vkc::ModelBaker& baker,Cell base) {
    if(prototypes.empty()) return;
    origin=base;
    std::vector<uint32_t> sources;
    auto& details=scene.details;
    details=tuff::vkc::buildEntityRenderScene(prototypes,decorations,scene.world,baker,
                                              scene.assets,0,0,0,{},&sources);
    details.originX=origin.x; details.originY=origin.y; details.originZ=origin.z;
    parts.assign(prototypes.size(),{});
    byMesh.resize(details.templates.size());
    for(const auto& batch:details.batches)
      for(uint32_t i=batch.firstInstance;i<batch.firstInstance+batch.instanceCount;++i)
        parts.at(sources.at(i)).push_back({batch.templateId,details.instances[i]});
    for(size_t i=0;i<parts.size();++i)
      if(parts[i].empty()) throw std::runtime_error("Missing entity model: "+prototypes[i].id);
    needsBake=false;
  }

  void upload(Projection& target) {
    using namespace tuff::vkc;
    if(prototypes.empty()) return;
    // append() empties all groups after each pass.
    for(size_t i=0;i<current.size();++i) {
      const auto& e=current[i];
      const auto matrix=pose(e);
      for(const auto& part:parts[indices[i]]) {
        auto& instance=byMesh[part.mesh].emplace_back(part.local);
        const auto world=matrix*glm::make_mat4(part.local.model);
        std::memcpy(instance.model,glm::value_ptr(world),sizeof instance.model);
        if(e.fuse>0 && (e.fuse/5)%2==0) instance.flags|=16u;
      }
    }
    for(size_t i=0;i<moving.size();++i) {
      const auto& b=moving[i];
      for(const auto& part:parts[blockIndices[i]]) {
        auto& instance=byMesh[part.mesh].emplace_back(part.local);
        instance.model[12]=float(b.pos.x-origin.x)+.5f+b.dx;
        instance.model[13]=float(b.pos.y-origin.y)+.5f+b.dy;
        instance.model[14]=float(b.pos.z-origin.z)+.5f+b.dz;
      }
    }
    packed.clear();
    std::vector<EntityDrawBatch> batches;
    auto append=[&] {
      for(uint32_t i=0;i<byMesh.size();++i) {
        auto& group=byMesh[i];
        if(group.empty()) continue;
        batches.push_back({i,uint32_t(packed.size()),uint32_t(group.size())});
        packed.insert(packed.end(),group.begin(),group.end());
        group.clear();
      }
    };
    append();
    auto entityBatches=uint32_t(batches.size());
    for(const auto& [key,block]:fixed) {
      const auto p=block.pos;
      for(const auto& part:parts[block.prototype]) {
        auto& instance=byMesh[part.mesh].emplace_back(part.local);
        instance.model[12]+=float(p.x-origin.x)+.5f;
        instance.model[13]+=float(p.y-origin.y);
        instance.model[14]+=float(p.z-origin.z)+.5f;
      }
    }
    if(!fixed.empty()) append();
    auto fixedBatches=uint32_t(batches.size())-entityBatches;
    std::string error;
    if(!target.gpu.replaceInstances(packed,std::move(batches),fixedBatches,error)) renderFailure(error);
    target.entityCount=uint32_t(current.size());
    target.passCount=0;
  }
};
} // namespace viewer
