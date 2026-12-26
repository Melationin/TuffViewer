#pragma once
#include "live_api.hpp"
#include "entity_mesher.hpp"
#include "viewer_scene.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <cstring>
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
  std::vector<size_t> indices;
  std::vector<std::vector<Instance>> byMesh;
  std::vector<Instance> packed;
  Cell origin{};
  bool needsBake=false;

  size_t intern(const LiveEntity& e) {
    const std::string key=std::string(e.type)+":"+e.resource;
    auto [it,added]=types.try_emplace(key,prototypes.size());
    if(added) {
      auto& model=prototypes.emplace_back();
      model.id=std::string_view(e.type)=="projectile"?"item":e.type;
      if(model.id.ends_with("_chest_boat"))
        model.variantStr=model.id.substr(0,model.id.size()-11);
      if(model.id=="bamboo_chest_raft") {model.id="chest_boat";model.variantStr="bamboo";}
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
  void primeTnt() {
    LiveEntity primed{};
    std::strcpy(primed.type,"tnt");
    intern(primed);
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
    details=tuff::vkc::buildEntityRenderScene(prototypes,{},scene.world,baker,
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
    for(auto& group:byMesh) group.clear();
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
    packed.clear();
    std::vector<EntityDrawBatch> batches;
    for(uint32_t i=0;i<byMesh.size();++i) {
      const auto& group=byMesh[i];
      if(group.empty()) continue;
      batches.push_back({i,uint32_t(packed.size()),uint32_t(group.size())});
      packed.insert(packed.end(),group.begin(),group.end());
    }
    std::string error;
    if(!target.gpu.replaceInstances(packed,std::move(batches),error)) renderFailure(error);
    target.entityCount=uint32_t(current.size());
    target.passCount=0;
  }
};
} // namespace viewer
