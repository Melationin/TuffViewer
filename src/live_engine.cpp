#include "live_api.hpp"
#include "tuff/simulation/litematic_import.hpp"
#include "tuff/simulation/redstone/controls_core.hpp"
#include "tuff/simulation/world_eater_pack.hpp"
#include "tuff/simulation/containers/storage_blocks_core.hpp"
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>

using namespace tuff;
struct Live {
  uint64_t lastInspectionId=0;
  LitematicSnapshot snapshot;
  PreviewData preview;
  std::unordered_map<uint32_t, std::string> descriptions;
  litematicWorld& world() const { return *snapshot.world; }
};

namespace {
template<class F> bool guard(LiveError* error, F action) {
  error->text[0]=error->warning[0]=0;
  try { action(); return true; }
  catch (const std::exception& e) { std::snprintf(error->text,sizeof error->text,"%s",e.what()); }
  catch (...) { std::snprintf(error->text,sizeof error->text,"TUFF simulation failed"); }
  return false;
}
BlockState parse(std::string text) {
  auto bracket=text.find('[');
  std::map<std::string,std::string> props;
  if (bracket!=std::string::npos) {
    if (text.back()!=']') throw std::invalid_argument("Expected name[key=value,...]");
    std::istringstream fields(text.substr(bracket+1,text.size()-bracket-2));
    text.resize(bracket);
    for (std::string kv; std::getline(fields,kv,',');) {
      auto sep=kv.find('=');
      if (!sep || sep==std::string::npos || !props.emplace(kv.substr(0,sep),kv.substr(sep+1)).second)
        throw std::invalid_argument("Invalid or duplicate block property");
    }
  }
  return litematicBlock(text,props,true);
}
}
Live* liveOpen(const wchar_t* path, Cell p, bool humid, LiveError* error) {
  std::unique_ptr<Live> result;
  if (!guard(error,[&] {
    result=std::make_unique<Live>();
    result->snapshot=loadLitematicWorld(path,Pos{p.x,p.y,p.z},std::uint64_t{256}<<20,
      [&](std::int64_t version) {
        std::snprintf(error->warning,sizeof error->warning,
          "投影数据版本 %lld 与 %d 不同，将按 26.1 读取，不自动转换。",
          static_cast<long long>(version),kLitematicTargetDataVersion);
      }, &result->preview);
    const auto &preview=result->preview;
    if (preview.staticBlocks || preview.specialCarts) {
      const auto len=std::strlen(error->warning);
      std::snprintf(error->warning+len,sizeof error->warning-len,
        "%s仅显示外观的方块或特殊矿车共 %zu 个，不模拟其专属功能。",
        len ? "\n" : "",preview.staticBlocks+preview.specialCarts);
    }
    result->world().setHumidBiome(humid);
    result->world().trackBlockChanges(true);
  })) return nullptr;
  return result.release();
}
bool liveDecoration(const Live* sim,size_t i,LiveDecoration* out) {
  if(i>=sim->preview.decorations.size()) return false;
  const auto& d=sim->preview.decorations[i];
  *out={{d.pos.x,d.pos.y,d.pos.z},d.side,d.pattern.c_str(),d.color.c_str()};
  return true;
}
bool liveDisplay(const Live* sim,size_t i,LiveDisplay* out) {
  if(i>=sim->preview.displays.size()) return false;
  const auto& d=sim->preview.displays[i];
  *out={d.id,d.state ? uint32_t(d.state->id()) : 0u,d.offset.value_or(0),
        d.state.has_value(),d.offset.has_value()};
  return true;
}
void liveClose(Live* sim) { delete sim; }
LiveInfo liveInfo(const Live* sim) {
  auto& w=sim->world();
  auto p=sim->snapshot.origin, n=sim->snapshot.size;
  return {{p.x,p.y,p.z},{n.x,n.y,n.z},{w.originX(),w.minY(),w.originZ()},
          {w.originX()+int(w.sizeX())-1,w.maxY()-1,w.originZ()+int(w.sizeZ())-1},
          w.gameTime(),int(w.chunks().chunkCount()),int(w.gridEntityCount()),int(sim->snapshot.regionCount)};
}
void liveHumidity(Live* sim, bool humid) { sim->world().setHumidBiome(humid); }
bool liveStep(Live* sim,int ticks,LiveError* error) {
  return guard(error,[&] {
    for(int i=0;i<ticks;++i) sim->world().tick();
  });
}
bool liveSet(Live* sim,Cell p,const char* state,LiveError* error) {
  return guard(error,[&] {
    auto& w=sim->world();
    Pos pos{p.x,p.y,p.z};
    if (!w.isLoaded(pos)) throw std::out_of_range("Outside loaded chunks / Y -64..319");
    if (state) {
      auto next=parse(state);
      if (w.getBlock(pos)!=next && !w.setBlock(pos,next,3))
        throw std::runtime_error("Block change rejected");
    } else {
      auto s=w.getBlock(pos);
      if (s.block().isFenceGate()) {
        // No player orientation in projection mode. Keep the authored facing.
        const auto next=s.with(PropertyKind::Open,std::uint8_t(s.getView("open")!="true"));
        if (!w.setBlock(pos,next,10)) throw std::runtime_error("Gate change rejected");
        return;
      }
      if (s.is(Blocks::NOTE_BLOCK)) {
        const auto note=static_cast<std::uint8_t>((propertyValue(s,PropertyKind::Note,0)+1)%25);
        const auto next=s.with(PropertyKind::Note,note);
        w.setBlock(pos,next,3);
        if(world_eater_pack::detail::noteBlockWorksAbove(next) ||
           w.getBlock(pos.relative(Direction::Up)).isAir())
          w.blockEvent(pos,next.block(),0,0);
        return;
      }
      if (!redstone_sim::leverUseT(w,pos,s) && !redstone_sim::buttonUseT(w,pos,s))
        throw std::invalid_argument("Select a lever, fence gate, note block or unpressed button");
    }
  });
}
uint32_t liveAt(const Live* sim,Cell p) { return sim->world().blockStateIdAt({p.x,p.y,p.z}); }
const char* liveState(Live* sim,uint32_t id) {
  try {
    auto [it,added]=sim->descriptions.try_emplace(id);
    if (added) {
      auto b=BlockState::fromId(id);
      auto& name=it->second;
      name=b.name();
      if (name.starts_with("minecraft:")) name.erase(0,10);
      bool first=true;
      for(auto& [k,v]:b.properties()) {
        name+=first?'[':',';
        first=false;
        name+=k+'='+v;
      }
      if(!first) name+=']';
    }
    return it->second.c_str();
  } catch (...) { return ""; }
}
void liveInspect(Live* sim,Cell p,char* dst,int capacity) {
  try {
    std::string label=liveState(sim,liveAt(sim,p));
    if(auto* c=sim->world().containerAt({p.x,p.y,p.z})) {
      for(int i=0;i<c->inv.size();++i) {
        auto& s=c->inv.getItem(i);
        if(!s.empty()) label+="\n"+std::to_string(i)+"  "+std::string(s.id())+" × "+std::to_string(s.count);
      }
    }
    std::snprintf(dst,capacity,"%s",label.c_str());
  } catch(...) { dst[0]=0; }
}
int liveEntities(const Live* sim,LiveEntity* dst,int capacity) {
  int n=0;
  for(const auto& e:sim->world().gridEntities()) {
    if(e->removed) continue;
    if(n>=capacity) break;
    auto& m=dst[n++];
    m={};
    m.x=e->position.x; m.y=e->position.y; m.z=e->position.z;
    m.id=e->id;
    const char* type="";
    const char* label=nullptr;
    switch(e->kind) {
      case GridEntityKind::ChestBoat:
        type=GridEntity::chestBoats[e->boatIndex].data();
        m.yaw=e->yaw;label="运输船";break;
      case GridEntityKind::Mob:
        m.yaw=e->yaw;
        switch(e->mob->kind) {
          case GridMobKind::Villager: type="villager";label="村民";break;
          case GridMobKind::Zombie: type="zombie";label="僵尸";break;
          case GridMobKind::ZombifiedPiglin: type="zombified_piglin";label="僵尸猪灵";break;
          case GridMobKind::IronGolem: type="iron_golem";label="铁傀儡";break;
          case GridMobKind::Mule: type="mule";label="骡子";break;
          case GridMobKind::Pig:
            type="pig";label="猪";
            if(e->mob->pigCoat==GridMob::PigCoat::Cold) std::strcpy(m.resource,"cold");
            if(e->mob->pigCoat==GridMob::PigCoat::Warm) std::strcpy(m.resource,"warm");
            break;
        }
        break;
      case GridEntityKind::Minecart:
        m.yaw=e->yaw; m.pitch=e->pitch;
        label="矿车";
        switch(e->cartKind) {
          case GridCartKind::Chest: type="chest_minecart"; break;
          case GridCartKind::Furnace:
            type="furnace_minecart";
            if(e->fuel>0) std::strcpy(m.resource,"lit");
            break;
          case GridCartKind::Hopper: type="hopper_minecart"; break;
          case GridCartKind::Tnt: type="tnt_minecart"; break;
          case GridCartKind::CommandBlock: type="command_block_minecart"; break;
          case GridCartKind::Spawner: type="spawner_minecart"; break;
          default: type="minecart"; break;
        }
        break;
      case GridEntityKind::PrimedTnt:
        type="tnt"; label="TNT"; m.fuse=e->fuse;
        break;
      case GridEntityKind::FallingBlock: {
        type="falling_block"; label="下落方块";
        const auto name=e->blockState.name();
        std::snprintf(m.resource,sizeof m.resource,"%.*s",int(name.size()),name.data());
        break;
      }
      case GridEntityKind::Projectile:
      case GridEntityKind::Item: {
        type=e->isItemEntity()?"item":"projectile";
        m.age=e->isItemEntity()?e->tickCount:0;
        m.yaw=e->yaw; m.pitch=e->pitch;
        std::string_view id=e->itemStack.id();
        std::snprintf(m.resource,sizeof m.resource,"%.*s",int(id.size()),id.data());
        if(id.starts_with("minecraft:")) id.remove_prefix(10);
        std::snprintf(m.label,sizeof m.label,"%.*s × %d",int(id.size()),id.data(),int(e->itemStack.count));
        break;
      }
    }
    std::snprintf(m.type,sizeof m.type,"%s",type);
    if(label) std::snprintf(m.label,sizeof m.label,"%s",label);
  }
  return n;
}
int liveMovingBlocks(const Live* sim,LiveMovingBlock* dst,int capacity) {
  const auto& world=sim->world();
  if(!dst) return int(world.pistonEntityCount()*2);
  int n=0;
  for(const auto& [pos,ptr]:world.pistonEntities()) {
    const auto& piston=*ptr;
    if(piston.removed || piston.movedState.isAir()) continue;
    const Cell cell{pos.x,pos.y,pos.z};
    const auto axis=Pos{}.relative(piston.direction);
    const float offset=piston.extendedProgress();
    auto state=piston.movedState;
    // PistonHeadRenderer at the end of the current simulation step.
    if(state.is(Blocks::PISTON_HEAD)) {
      state=state.with("short",piston.progress<=.5f?"true":"false");
    } else if(piston.source && !piston.extending) {
      if(n==capacity) break;
      dst[n++]={cell,state.with("extended","true").id(),0,0,0};
      state=Blocks::PISTON_HEAD.defaultState()
                .with("type",state.is(Blocks::STICKY_PISTON)?"sticky":"normal")
                .with("facing",directionNameView(piston.direction))
                .with("short",piston.progress>=.5f?"true":"false");
    }
    if(n==capacity) break;
    dst[n++]={cell,state.id(),offset*axis.x,offset*axis.y,offset*axis.z};
  }
  return n;
}

void liveDrainChanges(Live* sim,void* context,VisitChange visit) {
  sim->world().drainBlockChanges([&](Pos p,BlockState::Id id) {
    visit(context,{p.x,p.y,p.z},id);
  });
}
void liveSections(const Live* sim,void* context,VisitSection visit) {
  uint32_t ids[4096];
  sim->world().forEachStoredSection([&](Pos p,const BlockPalettedContainer& blocks) {
    for(int i=0;i<4096;++i) ids[i]=blocks.get(i);
    visit(context,{p.x,p.y,p.z},ids);
  });
}

namespace {
std::string shortId(std::string_view id) {
  if(id.starts_with("minecraft:")) id.remove_prefix(10);
  return std::string(id);
}
}
void liveCatalog(void* context,VisitItem visit) {
  for(auto* item:allItems()) {
    if(!item || item==&airItem()) continue;
    auto id=shortId(item->name());
    std::string block=id;
    if(id=="redstone") block="redstone_wire";
    else if(id=="string") block="tripwire";
    else if(id=="wheat_seeds") block="wheat";
    else if(id=="sweet_berries") block="sweet_berry_bush";
    else if(id=="carrot" || id=="potato") block+="s";
    else if(id=="lever" || id.ends_with("_button")) block+="[face=floor,facing=north]";
    try { (void)parse(block); }
    catch(const std::exception&) {block.clear();}
    visit(context,id.c_str(),block.c_str(),item->maxStackSize());
  }
}
bool liveIsContainer(uint32_t state) {
  const auto kind=sim::containerKindFromBlockState(BlockState::fromId(state));
  return kind!=sim::ContainerKind::Unknown && kind!=sim::ContainerKind::BrewingStand;
}

bool liveReadCargo(Live* handle,int id,LiveInventory* out) {
  auto* e=handle->world().gridEntityById(id);
  if(!e || !e->cargo) return false;
  *out={};
  std::snprintf(out->block,sizeof out->block,"%s",
      e->kind==GridEntityKind::ChestBoat?GridEntity::chestBoats[e->boatIndex].data():
      e->hasMountStorage()?"mule":
      e->cartKind==GridCartKind::Hopper?"hopper_minecart":"chest_minecart");
  out->size=e->cargo->size();
  out->columns=e->hasMountStorage()?5:std::min(9,out->size);
  for(int i=0;i<out->size;++i) {
    auto& slot=out->slots[i];
    slot.entityId=id;
    slot.disabled=e->hasMountStorage() && i==1;
    slot.index=i;
    const auto& stack=e->cargo->getItem(i);
    if(!stack.empty()) {
      slot.count=stack.count;
      std::snprintf(slot.item,sizeof slot.item,"%s",shortId(stack.id()).c_str());
    }
  }
  return true;
}

bool liveFuelCart(Live* handle,int id,double x,double z,const char* item,LiveError* error) {
  return guard(error,[&] {
    auto* e=handle->world().gridEntityById(id);
    auto* fuel=item?itemByName(item):nullptr;
    if(!e || !fuel || !e->addFuel({x,0,z},*fuel))
      throw std::runtime_error("无法加煤，请检查燃料或矿车状态");
  });
}

bool liveReadInventory(Live* handle,Cell cell,LiveInventory* out) {
  auto& w=handle->world();
  const Pos pos{cell.x,cell.y,cell.z};
  auto* first=w.containerAt(pos);
  if(!first) return false;
  auto state=w.getBlock(pos);
  auto* second=static_cast<GridContainerBlockEntity*>(nullptr);
  if(auto other=sim::resolveDoubleChestPartnerT(w,pos,state)) {
    second=w.containerAt(*other);
    // Vanilla combines the right half first.
    if(second && state.getView("type")=="left") std::swap(first,second);
  }
  *out={};
  std::snprintf(out->block,sizeof out->block,"%s",shortId(state.name()).c_str());
  out->crafter=first->inv.kind==sim::ContainerKind::Crafter;
  for(auto* part:{first,second}) {
    if(!part) continue;
    if(!part->inspectionId) part->inspectionId=++handle->lastInspectionId;
    for(int i=0;i<part->inv.size();++i) {
      if(out->size>=54) return false;
      auto& slot=out->slots[out->size++];
      const auto& stack=part->inv.getItem(i);
      auto p=part->pos;
      slot.pos={p.x,p.y,p.z};
      slot.owner=part->inspectionId;
      slot.index=i;
      slot.disabled=part->inv.isSlotDisabled(i);
      if(!stack.empty()) {
        slot.count=stack.count;
        std::snprintf(slot.item,sizeof slot.item,"%s",shortId(stack.id()).c_str());
      }
    }
  }
  out->columns=out->size==9?3:std::min(9,out->size);
  return out->size>0;
}

bool liveEditSlot(Live* handle,const LiveSlot* seen,SlotAction action,const char* id,LiveError* error) {
  return guard(error,[&] {
    auto& w=handle->world();
    Pos p{seen->pos.x,seen->pos.y,seen->pos.z};
    auto* c=seen->entityId?nullptr:w.containerAt(p);
    auto* e=seen->entityId?w.gridEntityById(seen->entityId):nullptr;
    auto* inv=e && e->cargo?&*e->cargo:
        c && seen->owner && c->inspectionId==seen->owner?&c->inv:nullptr;
    const int i=seen->index;
    if(!inv || i<0 || i>=inv->size())
      throw std::runtime_error("容器已被替换");
    auto stack=inv->getItem(i);
    if((inv->isSlotDisabled(i) || (e && e->hasMountStorage() && i==1))!=seen->disabled || seen->count!=(stack.empty()?0:stack.count)
       || (!stack.empty() && shortId(stack.id())!=seen->item))
      throw std::runtime_error("槽位已变化，请重试");
    if(action==SlotAction::Toggle) {
      if(e || !w.setCrafterSlotState(p,i,seen->disabled)) throw std::runtime_error("只能切换合成器的空槽位");
      return;
    }
    if(seen->disabled) throw std::runtime_error("此槽位已禁用");
    if(action==SlotAction::Clear || action==SlotAction::RemoveOne) {
      if(stack.empty()) return;
      if(action==SlotAction::Clear || --stack.count==0) stack={};
    } else {
      auto* item=id?itemByName(id):nullptr;
      if(!item || item==&airItem()) throw std::runtime_error("请在创造背包中选择物品");
      auto added=itemStack(item,1);
      if(!stack.empty() && !stack.isSameItemSameComponents(added))
        throw std::runtime_error("请先清空槽位或选择同种物品");
      if(!inv->canPlaceItem(i,added)) throw std::runtime_error("此槽位不能放入该物品");
      const int limit=inv->maxStackSize(added);
      if(stack.count>=limit) return;
      added.count=action==SlotAction::Fill?limit:stack.count+1;
      stack=std::move(added);
    }
    if(!(e?w.setCargoItem(e->id,i,stack):w.setContainerItem(p,i,stack))) throw std::runtime_error("写入失败");
  });
}
