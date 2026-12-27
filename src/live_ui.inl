// Included inside Viewer. Keep the static preview intact while editing a
// separate, disposable simulation. The worker owns all world reads and writes after initial upload.
struct Ready {
  std::string versionNotice, failure;
  std::unique_ptr<LiveSession> sim;
  std::unique_ptr<Projection> view;
};
std::future<Ready> waiting;
std::unique_ptr<Projection> original;
std::unique_ptr<LiveSession> sim;
Camera originalCamera;
Quality originalQuality;
bool running=false, markers=false;

int rate=20, preset=0;
int anchor[3]{0,64,0}, cursor[3]{0,64,0};
char brush[256]="redstone_block";
std::string liveMessage;
#include "live_inventory.inl"

void endLab() {
  input.unlock();
  menu={};
  running=lab=false;
  sim.reset();
  if(original) {
    scene=std::move(original);
    camera=originalCamera;
    quality=originalQuality;
    stats.bind(scene->stats,ImGui::GetTime());
  }
  dirty=true;
  liveMessage.clear();
}
void loadLab() {
  if(!scene || waiting.valid()) return;
  input.unlock();
  liveMessage.clear();
  settingsOpen=running=false;
  if(sim) sim->runAt(0);
  lab=true;
  try {
    waiting=std::async(std::launch::async,[src=scene->source,dest=Cell{anchor[0],anchor[1],anchor[2]},choice=preset]{
      Ready r;
      try {
        r.sim=std::make_unique<LiveSession>(src,dest,choice,&r.versionNotice);
        r.sim->refresh(src,r.view);
      } catch(const std::exception& e) { r.failure=e.what(); }
      return r;
    });
  } catch(const std::exception& e){liveMessage=e.what();}
}

void pollLab() {
  if(!waiting.valid() || waiting.wait_for(0s)!=std::future_status::ready) return;
  try {
    auto r=waiting.get();
    notice=std::move(r.versionNotice);
    noticeUntil=ImGui::GetTime()+(notice.empty()?0:7);
    if(!r.failure.empty()) {liveMessage=std::move(r.failure);return;}
    r.sim->startWorker();
    if(!original) {
      original=std::move(scene);
      originalCamera=camera;
      originalQuality=quality;
      quality=Quality{};
      camera.pose.pitch=-.53f;
    }
    sim=std::move(r.sim);
    menu={};
    chooseSlot(0);
    scene=std::move(r.view);
    std::copy_n(anchor,3,cursor);
    stats.bind(scene->stats,ImGui::GetTime());
    frameRequested=dirty=true;
  } catch(const std::exception& e){liveMessage=e.what();}
}

void liveChange(int n,Cell pos={},const char* state=nullptr) {
  if(!sim || waiting.valid()) return;
  try {
    liveMessage.clear();
    if(n) sim->step(n);
    else sim->set(pos,state);

  } catch(const DeviceLost& e) {restoreGpu(e.what());}
    catch(const std::exception& e) {running=false;liveMessage=e.what();}
}

void labClick(int w,int h) {
  if(!sim || waiting.valid()) return;
  const int button=ImGui::IsMouseClicked(ImGuiMouseButton_Left)?0:
                   ImGui::IsMouseClicked(ImGuiMouseButton_Right)?1:
                   ImGui::IsMouseClicked(ImGuiMouseButton_Middle)?2:-1;
  if(button<0) return;
  Sight sight(camera,w,h);
  auto hit=sight.aim(sim->view());
  if(button==1) {
    if(auto* e=sight.aimVehicle(sim->view(),sim->entities())) {
      std::string_view type=e->type;
      if(type=="hopper_minecart" || type=="chest_minecart" || type=="mule" ||
         type.ends_with("_chest_boat") || type=="bamboo_chest_raft") {
        cursor[0]=int(std::floor(e->x));cursor[1]=int(std::floor(e->y));cursor[2]=int(std::floor(e->z));
        openInventory(Cell{cursor[0],cursor[1],cursor[2]},e->id);
        return;
      }
      if(type=="furnace_minecart") {sim->fuel(e->id,sight.eye[0],sight.eye[2]);return;}
    }
  }
  if(!hit) return;
  auto [action,p]=targetBlock(sim->view(),*hit,button,ImGui::GetIO().KeyShift);
  if(action==BlockAction::Place && p==hit->block) return;
  cursor[0]=p.x; cursor[1]=p.y; cursor[2]=p.z;
  switch(action) {
    case BlockAction::Break: liveChange(0,p,"air"); break;
    case BlockAction::Place:
      if(*brush) liveChange(0,p,brush);
      else liveMessage="当前物品不能作为方块放置";
      break;
    case BlockAction::Open: openInventory(p); break;
    case BlockAction::Use: liveChange(0,p); break;
    case BlockAction::Pick:
      sim->creative.pickState(liveState(sim->view(),liveAt(sim->view(),p)));
      chooseSlot(sim->creative.selected);
      break;
  }
}

void drawLab(float width,float top,float height,float side) {
  const float s=scale;
  auto* d=ImGui::GetWindowDrawList();
  const bool loading=waiting.valid();
  auto cell=[&]{return Cell{cursor[0],cursor[1],cursor[2]};};
  if(sim && !loading){
    Sight sight(camera,int(width),int(height));
    auto mouse=input.locked?ImVec2{width/2,top+height/2}:ImGui::GetIO().MousePos;
    std::optional<LiveHit> hit;
    if(input.locked && !ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup))
      hit=sight.aim(sim->view());
    d->PushClipRect({0,top},{width,top+height},true);
    auto p=hit?hit->block:cell();
    ImVec2 corners[8];bool visible[8];
    if(hit || !input.locked) for(int i=0;i<8;i++){
      auto& pt=corners[i];
      visible[i]=sight.project(double(p.x)+(i&1),double(p.y)+((i>>1)&1),
                               double(p.z)+((i>>2)&1),pt.x,pt.y);
      pt.y+=top;
      if(visible[i]) for(int bit:{1,2,4}) if((i&bit)&&visible[i-bit])
        d->AddLine(pt,corners[i-bit],hit?mint:IM_COL32(255,216,128,182),1.5f*s);
    }
    if(markers) {
      const auto& markerBuffer=sim->entities();
      const int count=int(markerBuffer.size());
      bool labeled=false;
      for(int i=0;i<count;i++){
        const auto& m=markerBuffer[i];
        float x,y;
        if(!sight.project(m.x,m.y+.3,m.z,x,y)) continue;
        y+=top;
        if(x<0 || x>=width || y<top || y>=top+height) continue;
        const auto color=std::string_view(m.label)=="TNT"?IM_COL32(255,110,85,255):mint;
        if(count>24) {
          d->AddRectFilled({x-1.5f*s,y-1.5f*s},{x+1.5f*s,y+1.5f*s},color);
          if(labeled || std::abs(x-mouse.x)>6*s || std::abs(y-mouse.y)>6*s) continue;
          labeled=true;
        } else d->AddCircleFilled({x,y},4*s,color);
        auto size=ImGui::CalcTextSize(m.label);
        d->AddRectFilled({x+7*s,y-12*s},{x+19*s+size.x,y+12*s},IM_COL32(17,23,29,218),4*s);
        d->AddText({x+13*s,y-size.y/2},light,m.label);
      }
    }
    if(hit){
      char pos[320];
      std::snprintf(pos,sizeof pos,"%d  %d  %d    %s",p.x,p.y,p.z,liveState(sim->view(),liveAt(sim->view(),p)));
      d->AddRectFilled({12*s,top+12*s},{32*s+ImGui::CalcTextSize(pos).x,top+42*s},IM_COL32(15,21,28,222),4*s);
      d->AddText({22*s,top+18*s},light,pos);
    }
    if(!menu.visible && width>=280*s) {
      float pitch=std::min(47*s,(width-30*s)/9);
      drawHotbar((width-9*pitch)*.5f,top+height-pitch-13*s,pitch,false);
    }
    d->PopClipRect();
  }
  ImGui::SetCursorScreenPos({width,top});
  ImGui::PushStyleColor(ImGuiCol_ChildBg,panel);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{16*s,14*s});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{7*s,8*s});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{7*s,5*s});
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,4*s);
  if(ImGui::BeginChild("lab",{side,height},ImGuiChildFlags_AlwaysUseWindowPadding)) {
    auto header=[](const char* text){
      ImGui::PushStyleColor(ImGuiCol_Text,mint);
      ImGui::SeparatorText(text);ImGui::PopStyleColor();
    };
    auto coords=[&](const char* id,int* xyz) {
      ImGui::PushID(id);
      float field=(ImGui::GetContentRegionAvail().x-14*s)/3;
      for(int i=0;i<3;++i) {
        if(i) ImGui::SameLine();
        ImGui::PushID(i);
        ImGui::SetNextItemWidth(field);
        const char* formats[]{"X  %d","Y  %d","Z  %d"};
        ImGui::DragInt("##axis",xyz+i,0.2f,i==1?-64:-16000000,i==1?319:16000000,formats[i],ImGuiSliderFlags_AlwaysClamp);
        ImGui::PopID();
      }
      ImGui::PopID();
    };
    auto info=sim ? sim->info():LiveInfo{};
    ImGui::TextUnformatted("模拟预览");
    ImGui::SameLine();
    if(loading) ImGui::TextDisabled("载入中…");
    else if(sim) ImGui::TextDisabled("  %lld GT · %d 区域 · %d 区块",static_cast<long long>(info.tick),info.regions,info.chunks);
    ImGui::BeginDisabled(loading);
    if(!liveMessage.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text,IM_COL32(255,181,126,255));
      ImGui::TextWrapped("%s",liveMessage.c_str()); ImGui::PopStyleColor();
    }
    float full=ImGui::GetContentRegionAvail().x;
    if(sim) {
      float col=(full-14*s)/3;
      ImGui::PushStyleColor(ImGuiCol_Button,mint);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered,IM_COL32(162,244,211,255));
      ImGui::PushStyleColor(ImGuiCol_Text,IM_COL32(13,40,36,255));
      if(ImGui::Button(running?"暂停":"运行",{col,34*s})) {
        running=!running;
      }
      ImGui::PopStyleColor(3);
      ImGui::SameLine();
      if(ImGui::Button("单步",{col,34*s})){running=false;liveChange(1);}
      ImGui::SameLine();
      if(ImGui::Button("+20 GT",{col,34*s})){running=false;liveChange(20);}
      ImGui::SetNextItemWidth(full);
      ImGui::SliderInt("##tps",&rate,1,maxLiveTps,"目标速度  %d TPS",
                       ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
      if(ImGui::IsItemHovered()) ImGui::SetTooltip("按住 Ctrl 单击可输入精确速度");
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(mint),"实时 TPS  %.1f",sim->actualTps());
      if(sim->mspt>0) {
        ImGui::SameLine(0,16*s);
        ImGui::TextDisabled("%.2f ms / GT",sim->mspt);
      }
    }
    header("投影放置");
    coords("origin",anchor);
    ImGui::TextDisabled("最小角坐标  ·  拖动或双击输入");
    ImGui::SetNextItemWidth(full);
    if(ImGui::BeginCombo("##biome",biomes[preset].label)){
      for(int i=0;i<int(std::size(biomes));++i)
        if(ImGui::Selectable(biomes[i].label,i==preset)){
          preset=i;
          if(sim){sim->setBiome(i,*scene);dirty=true;}
        }
      ImGui::EndCombo();
    }
    if(ImGui::Button(sim?"按此位置重新载入":"加载投影",{full,0})) loadLab();
    ImGui::TextDisabled("重载和退出会清除临时修改");
    if(sim) {
      header("方块编辑");
      if(ImGui::Button("创造背包    E",{full,0})) openInventory();
      const bool container=liveIsContainer(sim->view()->at(cell()));
      if(container && ImGui::Button("打开容器",{full,0})) openInventory(cell());
      if(ImGui::CollapsingHeader("漫游与方块操作")) {
        ImGui::TextUnformatted("左键进入漫游，Esc 释放鼠标\nWASD / 方向键移动，鼠标转向\n空格上升，Shift 下降，滚轮调速\n左键破坏，右键使用或放置\nShift + 右键强制放置，中键吸取");
        ImGui::TextDisabled("E 打开背包，数字键 1–9 切换快捷栏");
      }
      const char* names[]{"红石块","拉杆","红石粉","红石灯","石头","草方块","侦测器","按钮"};
      const char* ids[]{"redstone_block","lever[face=floor,facing=north]","redstone_wire","redstone_lamp","stone","grass_block","observer[facing=north]","stone_button[face=floor,facing=north]"};
      for(int i=0;i<8;++i){
        if(i%4) ImGui::SameLine();
        bool sel=std::string_view(brush)==ids[i];
        if(sel) ImGui::PushStyleColor(ImGuiCol_Button,IM_COL32(35,98,81,255));
        if(ImGui::Button(names[i],{(full-21*s)/4,0})) {
          sim->creative.pickState(ids[i]);chooseSlot(sim->creative.selected);
        }
        if(sel) ImGui::PopStyleColor();
      }
      ImGui::SetNextItemWidth(full);
      if(ImGui::InputTextWithHint("##state","方块 ID[属性=值]",brush,sizeof brush))
        sim->creative.pickState(brush);
      coords("cursor",cursor);
      ImGui::BeginDisabled(!*brush);
      if(ImGui::Button("写入",{(full-14*s)/3,0})) liveChange(0,cell(),brush);
      ImGui::EndDisabled();
      ImGui::SameLine();
      if(ImGui::Button("移除",{(full-14*s)/3,0})) liveChange(0,cell(),"air");
      ImGui::SameLine();
      if(ImGui::Button("使用",{(full-14*s)/3,0})) {
        if(container) openInventory(cell()); else liveChange(0,cell());
      }
      ImGui::TextWrapped("%s",sim->inspect(cell()).c_str());
      if(ImGui::Checkbox("实体模型",&quality.entities)) dirty=true;
      ImGui::SameLine();
      ImGui::BeginDisabled(!quality.entities);
      bool pistons=sim->showPistons;
      if(ImGui::Checkbox("活塞动画",&pistons)) sim->setPistons(pistons);
      ImGui::EndDisabled();
      ImGui::Checkbox("标记",&markers);
      ImGui::SameLine();
      ImGui::TextDisabled("%d 个实体",info.entities);
      ImGui::TextDisabled("X %d … %d   Z %d … %d",info.min.x,info.max.x,info.min.z,info.max.z);
    }
    ImGui::EndDisabled();
  }
  ImGui::EndChild();
  ImGui::PopStyleVar(4);
  ImGui::PopStyleColor();
  drawInventory(width);
}
