#pragma once
#include "live_api.hpp"
#include <array>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace viewer {
struct CreativeItem {
  std::string id, state, label;
  int limit;
  bool redstone;
};

class CreativeInventory {
  std::unordered_map<std::string,size_t> index;
public:
  std::vector<CreativeItem> items;
  struct Choice {std::string id,state;};
  std::array<Choice,9> bar;
  int selected=0;
  const CreativeItem* find(const std::string& id) const {
    auto it=index.find(id);
    return it==index.end()?nullptr:&items[it->second];
  }
  const Choice& held() const {return bar[selected];}
  void pick(const std::string& id) {
    if(auto* item=find(id)) bar[selected]={id,item->state};
  }
  void pickState(std::string state) {
    auto id=state.substr(0,state.find('['));
    if(id.starts_with("minecraft:")) id.erase(0,10);
    if(id=="redstone_wire") id="redstone";
    bar[selected]={id,std::move(state)};
  }
  CreativeInventory() {
    static const std::unordered_map<std::string,std::string> names{
      {"redstone","红石粉"},{"redstone_block","红石块"},{"lever","拉杆"},{"observer","侦测器"},
      {"redstone_torch","红石火把"},{"redstone_lamp","红石灯"},{"stone_button","石头按钮"},
      {"repeater","红石中继器"},{"comparator","红石比较器"},{"target","标靶"},{"chest","箱子"},
      {"trapped_chest","陷阱箱"},{"barrel","木桶"},{"hopper","漏斗"},{"dispenser","发射器"},
      {"dropper","投掷器"},{"crafter","合成器"},{"shulker_box","潜影盒"},{"furnace","熔炉"},
      {"blast_furnace","高炉"},{"smoker","烟熏炉"},{"piston","活塞"},{"sticky_piston","黏性活塞"},
      {"slime_block","黏液块"},{"honey_block","蜂蜜块"},{"stone","石头"},{"glass","玻璃"},
      {"cobblestone","圆石"},{"grass_block","草方块"},{"dirt","泥土"},{"sand","沙子"},
      {"tnt","TNT 炸药"},{"note_block","音符盒"},{"rail","铁轨"},{"powered_rail","动力铁轨"},
      {"activator_rail","激活铁轨"},{"detector_rail","探测铁轨"},{"sculk_sensor","幽匿感测体"},
      {"oak_fence_gate","橡木栅栏门"},{"oak_planks","橡木木板"},{"oak_log","橡木原木"},
      {"obsidian","黑曜石"},{"iron_block","铁块"},{"gold_block","金块"},{"diamond_block","钻石块"},
      {"iron_ingot","铁锭"},{"gold_ingot","金锭"},{"raw_iron","粗铁"},{"diamond","钻石"},
      {"coal","煤炭"},{"charcoal","木炭"},{"stick","木棍"},{"arrow","箭"},{"fire_charge","火焰弹"},
      {"bucket","桶"},{"water_bucket","水桶"},{"lava_bucket","熔岩桶"},{"minecart","矿车"},
      {"hopper_minecart","漏斗矿车"},{"chest_minecart","运输矿车"},{"tnt_minecart","TNT 矿车"},
      {"string","线"},{"tripwire_hook","绊线钩"},{"slime_ball","黏液球"},{"gunpowder","火药"},
      {"snowball","雪球"},{"egg","鸡蛋"},{"bone_meal","骨粉"},{"crafting_table","工作台"}
    };
    liveCatalog(this,[](void* ctx,const char* name,const char* state,int limit){
      auto& self=*static_cast<CreativeInventory*>(ctx);
      std::string id=name;
      auto it=names.find(id);
      auto label=it==names.end()?id:it->second;
      bool circuit=false;
      for(auto key:{"redstone","piston","lever","button","rail","observer","hopper","dispenser",
                    "dropper","repeater","comparator","slime","honey","target","tripwire","sculk_sensor",
                    "pressure_plate","note_block","crafter","minecart","daylight_detector","tnt","chest","barrel"})
        if(id.find(key)!=std::string::npos){circuit=true;break;}
      self.index.emplace(id,self.items.size());
      self.items.push_back({id,state,label,limit,circuit});
    });
    for(auto id:{"redstone_block","lever","redstone","repeater","comparator","observer","sticky_piston","hopper","chest"}) {
      pick(id);
      ++selected;
    }
    selected=0;
  }
  std::vector<int> search(std::string query,int category) const {
    if(query.starts_with("minecraft:")) query.erase(0,10);
    for(char& c:query) if(c>='A' && c<='Z') c+='a'-'A'; else if(c==' ') c='_';
    std::vector<int> found;
    for(int i=0;i<int(items.size());++i) {
      auto& it=items[i];
      if((category==1 && it.state.empty()) || (category==2 && !it.redstone) ||
         (category==3 && !it.state.empty())) continue;
      if(it.id.find(query)!=std::string::npos || it.label.find(query)!=std::string::npos)
        found.push_back(i);
    }
    return found;
  }
};
} // namespace viewer
