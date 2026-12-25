#include "live_api.hpp"
#include "tuff/simulation/litematic_import.hpp"
#include "tuff/simulation/redstone/controls_core.hpp"
#include "tuff/simulation/world_eater_pack.hpp"
#include <cstdio>
#include <sstream>
#include <unordered_map>

using namespace tuff;
struct Live {
  LitematicSnapshot snapshot;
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
  return litematicBlock(text,props);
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
      });
    result->world().setHumidBiome(humid);
    result->world().trackBlockChanges(true);
  })) return nullptr;
  return result.release();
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
      case GridEntityKind::Minecart:
        m.yaw=e->yaw; m.pitch=e->pitch;
        label="矿车";
        switch(e->cartKind) {
          case GridCartKind::Chest: type="chest_minecart"; break;
          case GridCartKind::Furnace: type="furnace_minecart"; break;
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
