// Included inside Viewer. Keep the menu state on the UI thread. The world
// owns every real stack; the hotbar only stores creative item templates.
struct InventoryMenu {
  bool visible=false, opening=false, creative=false, resumeFlight=false;
  std::optional<Cell> target;
  uint64_t watch=0, edit=0;
  int category=0;
  char query[96]{};
} menu;

void chooseSlot(int n) {
  auto& bag=sim->creative;
  bag.selected=n;
  std::snprintf(brush,sizeof brush,"%s",bag.held().state.c_str());
}
void pickItem(const std::string& id) {
  sim->creative.pick(id);
  chooseSlot(sim->creative.selected);
}
void openInventory(std::optional<Cell> target={},int cart=0) {
  if(!sim || menu.visible || waiting.valid()) return;
  menu.visible=menu.opening=true;
  menu.creative=!target;
  menu.resumeFlight=input.locked;
  menu.target=target;
  menu.edit=0;
  liveMessage.clear();
  sim->slotMessage.clear();
  input.unlock();
  if(target) menu.watch=sim->watch(*target,true,cart);
}
void inventoryKeys() {
  if(!sim || waiting.valid() || !input.focused || ImGui::GetIO().WantTextInput) return;
  if(!menu.visible && ImGui::IsKeyPressed(ImGuiKey_E,false) && !ImGui::GetIO().KeyCtrl)
    openInventory();
  for(int i=0;i<9;++i)
    if(ImGui::IsKeyPressed(ImGuiKey(ImGuiKey_1+i),false)) chooseSlot(i);
}

void itemTile(ImVec2 a,float size,const std::string& id,int count=0,
              bool selected=false,bool hover=false,bool disabled=false,int key=0) {
  auto* draw=ImGui::GetWindowDrawList();
  const ImVec2 b{a.x+size,a.y+size};
  draw->AddRectFilled(a,b,selected?IM_COL32(37,88,77,250):hover?IM_COL32(58,72,83,255):IM_COL32(24,32,41,248),4*scale);
  draw->AddRect(a,b,selected?mint:hover?light:IM_COL32(85,102,115,154),4*scale,0,selected?2*scale:scale);
  const float x=a.x+size*.5f,y=a.y+size*.5f,r=size*.345f;
  if(disabled) {
    draw->AddLine({x-r,y-r},{x+r,y+r},muted,2*scale);
    draw->AddLine({x+r,y-r},{x-r,y+r},muted,2*scale);
  } else if(!id.empty()) {
    bool cube=false;
    auto image=display.inventoryIcon(sim->icons,id,cube);
    if(image && cube) {
      auto face=[&](ImVec2 p,ImVec2 q,ImVec2 u,ImVec2 v,ImU32 tint){
        draw->AddImageQuad(image,p,q,u,v,{0,0},{1,0},{1,1},{0,1},tint);
      };
      ImVec2 left{x-r,y-.55f*r},right{x+r,y-.55f*r},mid{x,y-.1f*r};
      ImVec2 base{x,y+1.04f*r};
      face(left,{x,y-r},right,mid,IM_COL32_WHITE);
      face(left,mid,base,{x-r,y+.59f*r},IM_COL32(220,220,220,255));
      face(mid,right,{x+r,y+.59f*r},base,IM_COL32(162,162,162,255));
    } else if(image) draw->AddImage(image,{x-r,y-r},{x+r,y+r});
    else {
      auto* item=sim->creative.find(id);
      auto caption=item && item->label!=id?item->label:id.substr(0,4);
      float font=std::min(15*scale,ImGui::GetFontSize()*size*.84f/std::max(1.f,ImGui::CalcTextSize(caption.c_str()).x));
      draw->AddText(ImGui::GetFont(),font,{x-ImGui::CalcTextSize(caption.c_str()).x*font/ImGui::GetFontSize()/2,y-font/2},light,caption.c_str());
    }
  }
  auto number=[&](int n,float px,float py,bool right) {
    auto text=std::to_string(n);
    float font=std::min(size*.34f,scale*16);
    if(right) px-=ImGui::CalcTextSize(text.c_str()).x*font/ImGui::GetFontSize();
    draw->AddText(ImGui::GetFont(),font,{px+scale,py+scale},IM_COL32_BLACK,text.c_str());
    draw->AddText(ImGui::GetFont(),font,{px,py},IM_COL32_WHITE,text.c_str());
  };
  if(count>1) number(count,b.x-4*scale,b.y-size*.42f,true);
  if(key) number(key,a.x+4*scale,a.y+scale,false);
}
void itemTip(const std::string& id,int count=0,int slot=-1) {
  ImGui::BeginTooltip();
  if(!id.empty()) {
    auto* item=sim->creative.find(id);
    if(item && item->label!=id) ImGui::TextUnformatted(item->label.c_str());
    ImGui::TextDisabled("minecraft:%s",id.c_str());
    if(count) ImGui::Text("数量  %d",count);
    else if(item) ImGui::Text("%s  ·  最大堆叠 %d",item->state.empty()?"物品":"可放置",item->limit);
  }
  if(slot>=0) ImGui::TextDisabled("槽位  %d",slot);
  ImGui::EndTooltip();
}
void drawHotbar(float x,float y,float pitch,bool interactive) {
  auto& bag=sim->creative;
  ImGui::PushID("hotbar");
  auto* d=ImGui::GetWindowDrawList();
  d->AddRectFilled({x-4*scale,y-4*scale},{x+pitch*9+scale,y+pitch+scale},IM_COL32(10,16,24,220),6*scale);
  for(int i=0;i<9;++i) {
    const ImVec2 a{x+i*pitch,y};
    const float size=pitch-3*scale;
    bool hovered=false;
    if(interactive) {
      ImGui::SetCursorScreenPos(a);
      ImGui::PushID(i);
      if(ImGui::InvisibleButton("slot",{size,size})) chooseSlot(i);
      hovered=ImGui::IsItemHovered();
      if(hovered && !bag.bar[i].id.empty()) itemTip(bag.bar[i].id);
      ImGui::PopID();
    }
    itemTile(a,size,bag.bar[i].id,0,i==bag.selected,hovered,false,i+1);
  }
  ImGui::PopID();
}

void drawCreative(float pitch,float area) {
  auto& bag=sim->creative;
  const char* tabs[]{"全部","方块","红石","物品"};
  bool reset=false;
  for(int i=0;i<4;++i) {
    if(i) ImGui::SameLine();
    if(ImGui::Selectable(tabs[i],menu.category==i,ImGuiSelectableFlags_NoAutoClosePopups,{48*scale,25*scale})) {
      menu.category=i;reset=true;
    }
  }
  ImGui::SameLine();
  ImGui::SetNextItemWidth(-1);
  if(ImGui::InputTextWithHint("##search","搜索名称或 ID",menu.query,sizeof menu.query)) reset=true;
  auto found=bag.search(menu.query,menu.category);
  area=std::max(pitch,std::floor(area/pitch)*pitch-2*scale);
  if(ImGui::BeginChild("catalog",{0,area},ImGuiChildFlags_None,ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
    if(reset) ImGui::SetScrollY(0);
    if(found.empty()) ImGui::TextDisabled("没有匹配的物品，试试英文 ID");
    ImGuiListClipper rows;
    rows.Begin((int(found.size())+8)/9,pitch);
    while(rows.Step()) for(int row=rows.DisplayStart;row<rows.DisplayEnd;++row) {
      const auto start=ImGui::GetCursorScreenPos();
      for(int j=0;j<9 && row*9+j<int(found.size());++j) {
        int idx=found[row*9+j];
        const auto& entry=bag.items[idx];
        ImGui::PushID(idx);
        ImVec2 a{start.x+pitch*j,start.y};
        ImGui::SetCursorScreenPos(a);
        const float size=pitch-3*scale;
        if(ImGui::InvisibleButton("item",{size,size})) {
          pickItem(entry.id);
          if(menu.target) menu.creative=false;
        }
        bool hover=ImGui::IsItemHovered();
        itemTile(a,size,entry.id,0,entry.id==bag.held().id,hover);
        if(hover) itemTip(entry.id);
        ImGui::PopID();
      }
      ImGui::SetCursorScreenPos({start.x,start.y+pitch});
    }
  }
  ImGui::EndChild();
  ImGui::TextDisabled("%d 项  ·  单击放入选中的快捷栏，数字键 1–9 切换",int(found.size()));
}

void drawContainer(float pitch,float area) {
  auto& bag=sim->creative;
  const auto* inv=sim->contents(*menu.target);
  if(ImGui::BeginChild("slots",{0,area},ImGuiChildFlags_None)) {
    if(!inv) ImGui::TextDisabled(sim->ack<menu.watch?"正在读取容器…":"容器已移除或不可用");
    else {
      const int rows=(inv->size+inv->columns-1)/inv->columns;
      auto a=ImGui::GetCursorScreenPos();
      a.x+=(ImGui::GetContentRegionAvail().x-pitch*inv->columns)/2;
      a.y+=std::max(0.f,(area-pitch*rows)/2);
      for(int i=0;i<inv->size;++i) {
        const auto& slot=inv->slots[i];
        ImGui::PushID(i);
        ImVec2 pos{a.x+pitch*(i%inv->columns),a.y+pitch*(i/inv->columns)};
        ImGui::SetCursorScreenPos(pos);
        const float size=pitch-3*scale;
        ImGui::InvisibleButton("cell",{size,size},ImGuiButtonFlags_MouseButtonLeft|ImGuiButtonFlags_MouseButtonRight|ImGuiButtonFlags_MouseButtonMiddle);
        bool hover=ImGui::IsItemHovered();
        itemTile(pos,size,slot.item,slot.count,false,hover,slot.disabled);
        if(hover) {
          itemTip(slot.item,slot.count,i);
          const bool left=ImGui::IsMouseClicked(ImGuiMouseButton_Left);
          const bool right=ImGui::IsMouseClicked(ImGuiMouseButton_Right);
          const bool shift=ImGui::GetIO().KeyShift;
          if(ImGui::IsMouseClicked(ImGuiMouseButton_Middle) && slot.count) pickItem(slot.item);
          if((left || right) && sim->ack>=menu.edit) {
            liveMessage.clear();
            if(inv->crafter && !slot.count && (shift || slot.disabled))
              menu.edit=sim->edit(slot,SlotAction::Toggle,{});
            else if(shift)
              menu.edit=sim->edit(slot,left?SlotAction::Clear:SlotAction::RemoveOne,{});
            else if(left && slot.count) pickItem(slot.item);
            else menu.edit=sim->edit(slot,left?SlotAction::Fill:SlotAction::AddOne,bag.held().id);
          }
        }
        ImGui::PopID();
      }
    }
  }
  ImGui::EndChild();
  ImGui::TextDisabled("左键填满空格或取样    右键加一    Shift + 左 / 右键清空 / 减一");
  if(inv && inv->crafter) ImGui::TextDisabled("Shift + 单击空格可切换禁用状态");
  if(inv && inv->size==3) ImGui::TextDisabled("从左到右为输入、燃料、产物");
}
void drawInventory(float viewWidth) {
  if(!menu.visible || !sim) return;
  const auto& io=ImGui::GetIO();
  const float s=scale;
  const float pitch=std::clamp((io.DisplaySize.x-75*s)/9,26*s,53*s);
  const float w=9*pitch+60*s;
  const auto* inv=menu.target?sim->contents(*menu.target):nullptr;
  int rows=menu.creative?6:inv?(inv->size+inv->columns-1)/inv->columns:3;
  const float h=std::min(io.DisplaySize.y-16*s,rows*pitch+(menu.creative?225:210)*s);
  bool opening=std::exchange(menu.opening,false);
  if(opening) ImGui::OpenPopup("##inventory");
  ImGui::SetNextWindowPos({io.DisplaySize.x/2,io.DisplaySize.y/2},ImGuiCond_Always,{.5f,.5f});
  ImGui::SetNextWindowSize({w,h});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{18*s,15*s});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{6*s,7*s});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{7*s,4*s});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,10*s);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,4*s);
  ImGui::PushStyleColor(ImGuiCol_PopupBg,panel);
  if(ImGui::BeginPopupModal("##inventory",nullptr,ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
                            ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoSavedSettings)) {
    auto* titleItem=inv?sim->creative.find(inv->block):nullptr;
    std::string title=menu.creative?"创造背包":inv && inv->size==54?"大型箱子":titleItem?titleItem->label:"容器";
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(mint),"%s",title.c_str());
    if(menu.target) {
      ImGui::SameLine();
      ImGui::TextDisabled(" %d  %d  %d",menu.target->x,menu.target->y,menu.target->z);
      ImGui::SameLine(w-208*s);
      if(ImGui::Button(menu.creative?"返回容器":"创造背包",{90*s,0})) menu.creative=!menu.creative;
    }
    ImGui::SameLine(w-110*s);
    bool close=ImGui::Button("关闭 Esc",{88*s,0}) || ImGui::IsKeyPressed(ImGuiKey_Escape,false) ||
               (!opening && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_E,false));
    ImGui::Separator();
    float space=std::max(pitch,ImGui::GetContentRegionAvail().y-pitch-103*s);
    if(menu.creative) drawCreative(pitch,space);
    else drawContainer(pitch,space+25*s);
    if(!sim->slotMessage.empty()) ImGui::TextColored({1,.68f,.43f,1},"%s",sim->slotMessage.c_str());
    else if(!liveMessage.empty()) ImGui::TextColored({1,.68f,.43f,1},"%s",liveMessage.c_str());
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(),h-pitch-50*s));
    auto& bag=sim->creative;
    auto* held=bag.find(bag.held().id);
    ImGui::Text("快捷栏  %d   ·   %s",bag.selected+1,held?held->label.c_str():bag.held().id.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s",bag.held().state.empty()?"仅物品":"可放置");
    auto pt=ImGui::GetCursorScreenPos();
    drawHotbar(pt.x+10*s,pt.y+3*s,pitch,true);
    if(close) {
      if(menu.target) sim->watch(*menu.target,false);
      ImGui::CloseCurrentPopup();
      menu.visible=false;
      if(menu.resumeFlight) input.lock(int(viewWidth/2));
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(5);
}
