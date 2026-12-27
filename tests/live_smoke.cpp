#include "live_session.hpp"
#include "viewer_export.hpp"
#include <iostream>
#include <map>

using namespace viewer;
static void check(bool ok,const char* why) {
  if(!ok) throw std::runtime_error(why);
}
// Compare the render-side state against a fresh scan, including air in
// populated sections. The page count also catches stale emptied sections.
static void checkMirror(LiveSession& sim) {
  struct Scan {const LiveGrid* grid; unsigned pages=0; bool mismatch=false;} scan{sim.view()};
  liveSections(sim.get(),&scan,[](void* context,Cell p,const uint32_t* ids) {
    auto& s=*static_cast<Scan*>(context);
    bool used=false;
    for(int i=0;i<4096;++i) {
      used|=ids[i]!=0;
      if(s.grid->at({p.x+(i&15),p.y+(i>>8),p.z+((i>>4)&15)})!=ids[i]) s.mismatch=true;
    }
    if(used) ++s.pages;
  });
  check(!scan.mismatch && scan.pages==scan.grid->data.brickCount,"incremental mirror differs from world");
}
int wmain(int argc,wchar_t** argv) try {
  if(argc!=3 && argc!=5) throw std::runtime_error("live_smoke <fixture-dir> <asset-zip> [<W1-file> <snapshot.png>]");
  dda::RenderOptions src;
  src.clientJarPath=std::filesystem::absolute(argv[2]);
  src.shaderDir=std::filesystem::absolute(argv[0]).parent_path()/L"shaders";
  auto path=[&](const wchar_t* name) {
    src.schematicPath=std::filesystem::absolute(argv[1])/name;
    return src;
  };
  {
    using namespace std::chrono_literals;
    LiveSession carts(path(L"carts.litematic"),{0,63,0},0);
    std::unique_ptr<Projection> scene;
    carts.refresh(src,scene);
    Camera cam{};
    cam.pose.x=3.5; cam.pose.y=64.35; cam.pose.z=4.5;
    cam.pose.pitch=cam.pose.yaw=0;
    Sight ray(cam,960,600);
    const auto* hit=ray.aimVehicle(carts.view(),carts.entities());
    check(hit && hit->id==1 && !ray.pickVehicle(carts.entities(),1),"nearest unobstructed cart");
    carts.set({4,64,4},"stone");
    carts.refresh(src,scene);
    check(!ray.aimVehicle(carts.view(),carts.entities()),"solid wall hides carts");
    carts.set({4,64,4},"air");
    carts.refresh(src,scene);
    carts.startWorker();
    auto wait=[&](uint64_t command) {
      const auto deadline=std::chrono::steady_clock::now()+5s;
      while(carts.ack<command) {
        check(std::chrono::steady_clock::now()<deadline,"cart worker timeout");
        carts.refresh(src,scene);
        std::this_thread::sleep_for(1ms);
      }
    };
    for(int id:{1,2,4,5,6}) {
      Cell cell{id==1?5:8,64,4};
      wait(carts.watch(cell,true,id));
      const auto* slots=carts.contents(cell);
      int size=id==1?5:id==6?17:27;
      if(id==6) check(slots && slots->slots[1].disabled && slots->slots[2].count==2,"mule cargo offset");
      check(slots && slots->size==size,"open cart by ID");
      auto original=slots->slots[size-1];
      wait(carts.edit(original,SlotAction::AddOne,"stone"));
      slots=carts.contents(cell);
      check(slots && slots->slots[size-1].count==1,"edit last cart slot");
      wait(carts.edit(original,SlotAction::Clear,""));
      check(!carts.slotMessage.empty(),"reject stale cart snapshot");
      wait(carts.watch(cell,false));
      wait(carts.watch(cell,true,id));
      check(carts.contents(cell) && carts.contents(cell)->slots[size-1].count==1,"cart contents persist");
      wait(carts.watch(cell,false));
    }
    carts.creative.pick("coal");
    wait(carts.fuel(3,9.5,4.5));
    wait(carts.step(10));
    auto& entities=carts.entities();
    auto engine=std::find_if(entities.begin(),entities.end(),[](auto& e){return e.id==3;});
    check(engine!=entities.end() && engine->x>11.5,"furnace cart moves after fuelling");
    std::cout<<"cart ray, worker, 5/27/17 slots, stale edits and fuel passed\n";
  }
  {
    LiveSession passive(path(L"passive.litematic"),{0,63,0},0);
    // Look west at one pig, with the second behind the camera.
    std::unique_ptr<Projection> preview;
    passive.refresh(src,preview);
    Camera side;
    side.pose={6.5,64.5,4.5,3.14159265f,0};
    side.fov=44;
    auto* pixels=preview->draw(side,640,360,false,Quality{},false);
    std::vector<uint8_t> pig(pixels,pixels+640*360*4);
    Quality background;
    background.entities=false;
    pixels=preview->draw(side,640,360,false,background,false);
    int first=-1,last=-1;
    for(int y=0;y<360;++y) {
      int start=y*640*4;
      if(std::equal(pig.begin()+start,pig.begin()+start+640*4,pixels+start)) continue;
      if(first<0) first=y;
      else check(last==y-1,"pig body disconnected from legs");
      last=y;
    }
    check(last-first>100,"pig visible from side");
    passive.step(2);
    LiveEntity mobs[2];
    check(liveEntities(passive.get(),mobs,2)==2 &&
          mobs[0].y==64.0+0.125*0.98f && mobs[1].y==64.0,
          "passive mob gravity and NoGravity");
    LiveSession farm(path(L"dry.litematic"),{0,63,0},0);
    farm.step(100);
    check(farm.info().entities==4,"passive villagers do not summon golems");
    std::cout<<"passive physics and disabled farm behaviors passed\n";
  }
  {
    LiveSession push(path(L"piston.litematic"),{0,0,0},0);
    std::unique_ptr<Projection> scene;
    push.refresh(src,scene);
    push.set({2,1,3},"redstone_block");
    push.step(1);
    push.refresh(src,scene);
    LiveMovingBlock parts[4];
    check(push.entities().empty() && push.movingCount()==2 &&
          liveMovingBlocks(push.get(),parts,4)==2 && parts[0].dx==-.5f && parts[1].dx==-.5f,
          "piston head and load halfway east");
    Camera side;
    side.pose={4,2,-2,1.57079633f,-.08f};
    side.fov=32;
    auto* px=scene->draw(side,640,360,false,Quality{},false);
    std::vector<uint8_t> visible(px,px+640*360*4);
    push.setPistons(false);
    push.refresh(src,scene);
    px=scene->draw(side,640,360,false,Quality{},false);
    check(push.movingCount()==0 && !std::equal(visible.begin(),visible.end(),px),"hide moving blocks");
    push.setPistons(true);
    push.step(2);
    push.refresh(src,scene);
    check(push.movingCount()==0,"settled load");
    push.set({2,1,3},"air");
    push.step(1);
    push.refresh(src,scene);
    check(push.movingCount()==2,"retracting head and base");
    std::cout<<"pig silhouette and piston movement passed\n";
  }
  {
    std::string warning;
    LiveSession preview(path(L"preview.litematic"),{-4,63,-4},0,&warning);
    check(!warning.empty() && preview.info().entities==2,"static preview notice and carts");
    std::unique_ptr<Projection> scene;
    preview.refresh(src,scene);
    Camera cam;
    cam.pose={0,65,6,-1.57079633f,-.08f};
    cam.fov=45;
    auto pixels=[&](bool entities) {
      Quality quality;
      quality.entities=entities;
      quality.signs=false;
      const auto* p=scene->draw(cam,800,480,false,quality,false);
      return std::vector<uint8_t>(p,p+800*480*4);
    };
    const auto initial=pixels(false);
    check(scene->stats.entityTriangles>0 && initial!=pixels(true),"fixed blocks and carts have independent visibility");
    preview.step(12);
    preview.refresh(src,scene);
    check(initial==pixels(false),"static block models changed while carts ticked");
    preview.set({2,64,-1},"redstone_block");
    preview.step(1);
    preview.refresh(src,scene);
    check(preview.inspect({1,64,-1}).find("lit=true")!=std::string::npos,"lamp next to static blocks");
    const auto before=pixels(false);
    preview.set({-3,64,-1},"air");
    preview.refresh(src,scene);
    const auto removed=pixels(false);
    check(before!=removed,"stale banner after removal");
    preview.set({-3,64,-1},"red_banner[rotation=0]");
    preview.refresh(src,scene);
    const auto plain=pixels(false);
    check(plain!=removed && plain!=before,"replaced banner reused imported pattern");
    std::cout<<"static preview, decoration lifecycle, cart ticks and adjacent redstone passed\n";
  }
  const Cell origin{-4,63,-4};
  std::string notice;
  LiveSession sim(path(L"basic.litematic"),origin,0,&notice);
  check(notice.empty(),"unexpected data version warning");
  check(sim.info().chunks==4 && sim.info().tick==0,"placement");
  char label[1024];
  Cell dispenser{-1,64,-1};
  LiveInventory inv{};
  check(liveReadInventory(sim.get(),dispenser,&inv) && inv.size==9 && inv.columns==3 &&
        inv.slots[0].count==3 && std::string(inv.slots[0].item)=="stone","dispenser slots");
  auto& bag=sim.creative;
  check(bag.items.size()>1000 && bag.held().id=="redstone_block" &&
        bag.find("redstone") && bag.find("redstone")->state=="redstone_wire" &&
        bag.find("diamond") && bag.find("diamond")->state.empty() &&
        !bag.search("漏斗",2).empty() && bag.search("minecraft:STICKY_PISTON",1).size()==1,
        "creative catalog");
  LiveError slotError{};
  auto oldSlot=inv.slots[1];
  check(liveEditSlot(sim.get(),&oldSlot,SlotAction::Fill,"stone",&slotError),slotError.text);
  check(!liveEditSlot(sim.get(),&oldSlot,SlotAction::Clear,"",&slotError),"reject stale edit");
  check(liveReadInventory(sim.get(),dispenser,&inv) && inv.slots[1].count==64,"fill slot");
  check(liveEditSlot(sim.get(),&inv.slots[1],SlotAction::Clear,"",&slotError),slotError.text);
  {
    LiveSession boxes(src,origin,0);
    const Cell left{0,74,0},right{1,74,0};
    boxes.set(left,"chest[facing=north,type=left]");
    boxes.set(right,"chest[facing=north,type=right]");
    check(liveReadInventory(boxes.get(),left,&inv) && inv.size==54 && inv.columns==9 &&
          inv.slots[0].pos.x==right.x && inv.slots[27].pos.x==left.x,"double chest slot order");
    check(liveEditSlot(boxes.get(),&inv.slots[53],SlotAction::Fill,"ender_pearl",&slotError),slotError.text);
    check(liveReadInventory(boxes.get(),right,&inv) && inv.slots[53].count==16,"read from either half");
    auto before=inv.slots[0];
    boxes.set(right,"air");
    boxes.set(right,"chest");
    check(!liveEditSlot(boxes.get(),&before,SlotAction::AddOne,"stone",&slotError),"replaced container");
    boxes.set(left,"crafter");
    check(liveReadInventory(boxes.get(),left,&inv) && inv.crafter,"crafter slots");
    check(liveEditSlot(boxes.get(),&inv.slots[4],SlotAction::Toggle,"",&slotError),slotError.text);
    check(liveReadInventory(boxes.get(),left,&inv) && inv.slots[4].disabled,"disable slot");
    check(!liveEditSlot(boxes.get(),&inv.slots[4],SlotAction::Fill,"stone",&slotError),"reject disabled slot");
    check(liveEditSlot(boxes.get(),&inv.slots[4],SlotAction::Toggle,"",&slotError),slotError.text);
    check(liveReadInventory(boxes.get(),left,&inv) && !inv.slots[4].disabled,"enable slot");
  }
  liveInspect(sim.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 3")!=std::string::npos,label);
  std::unique_ptr<Projection> frame;
  check(sim.refresh(src,frame),"first frame");
  check(!sim.refresh(src,frame),"idle upload");
  Camera cam;
  cam.pose.pitch=-.65f;
  cam.fit(frame->bounds,1.6);
  Sight sight(cam,640,400);
  auto hit=sight.pick(sim.get(),320,200);
  check(hit.has_value() && liveAt(sim.get(),hit->block) && !liveAt(sim.get(),hit->adjacent),"camera picker");
  auto draw=[&] {
    auto* pixels=frame->draw(cam,640,400,false,Quality{},false);
    return std::vector<uint8_t>(pixels,pixels+640*400*4);
  };
  auto a=draw();
  Quality withoutEntities;
  withoutEntities.entities=false;
  auto* hidden=frame->draw(cam,640,400,false,withoutEntities,false);
  check(!std::equal(a.begin(),a.end(),hidden),"minecart visible without a label");
  sim.set({-2,64,-1},"redstone_block");
  sim.step(6);
  sim.refresh(src,frame);
  check(draw()!=a,"GPU after placing a power source");
  liveInspect(sim.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 2")!=std::string::npos,label);
  LiveEntity markers[8];
  check(liveEntities(sim.get(),markers,8)==2,"new item entity");
  check(std::any_of(markers,markers+2,[](const auto& e){
    return std::string_view(e.type)=="item" && std::string_view(e.resource).ends_with("stone");
  }),"dropped item model id");
  check(frame->stats.entityTriangles>0,"cart and item instances");
  if(argc==5) {
    auto file=std::filesystem::path(argv[4]).replace_extension(L"cart.png");
    auto* snapshot=frame->draw(cam,960,600,false,Quality{},false);
    tuff::vkc::StreamingImageWriter png;
    check(png.begin(file,960,600) && png.writeBandRgba(snapshot,600) && png.finish(),"cart screenshot");
  }
  sim.set({-2,64,-1},"air");
  sim.refresh(src,frame);
  check(!liveAt(sim.get(),{-2,64,-1}),"break");
  for(int x=-4;x<4;++x) for(int z=-4;z<4;++z)
    sim.set({x,63,z},"grass_block");
  sim.refresh(src,frame);
  a=draw();
  sim.setBiome(5,*frame);
  check(draw()!=a && sim.info().tick==6,"real grass tint, no reset");
  sim.set({0,64,0},"redstone_lamp");
  sim.set({1,64,0},"lever[face=floor,facing=north]");
  sim.refresh(src,frame);
  a=draw();
  Camera player;
  player.pose.x=3.5;player.pose.y=64.5;player.pose.z=.5;
  player.pose.yaw=Camera::pi;player.pose.pitch=0;
  auto focus=Sight(player,911,637).aim(sim.get());
  check(focus && focus->block==Cell{1,64,0} && focus->adjacent==Cell{2,64,0},"viewport center");
  auto use=targetBlock(sim.get(),*focus,1,false);
  check(use.action==BlockAction::Use && use.pos==focus->block,"right click lever");
  check(targetBlock(sim.get(),*focus,0,false).action==BlockAction::Break,"left break");
  check(targetBlock(sim.get(),*focus,2,false).action==BlockAction::Pick,"middle pick");
  auto place=targetBlock(sim.get(),*focus,1,true);
  check(place.action==BlockAction::Place && place.pos==focus->adjacent,"sneak placement");
  sim.set(place.pos,"stone");
  auto stone=Sight(player,911,637).aim(sim.get());
  check(stone && stone->block==place.pos && targetBlock(sim.get(),*stone,1,false).action==BlockAction::Place,
        "right click plain block");
  sim.set(targetBlock(sim.get(),*stone,0,false).pos,"air");
  sim.set(use.pos,nullptr);
  check(sim.refresh(src,frame) && draw()!=a,"switch and update GPU");
  check(std::string(liveState(sim.get(),liveAt(sim.get(),{0,64,0}))).find("lit=true")!=std::string::npos,"lamp lit");
  sim.set({1,64,0},nullptr);sim.step(4);
  check(std::string(liveState(sim.get(),liveAt(sim.get(),{0,64,0}))).find("lit=false")!=std::string::npos,"lamp scheduled off");
  LiveError err;
  check(!liveSet(sim.get(),{16,64,0},"stone",&err),"chunk boundary");
  check(!liveSet(sim.get(),{0,63,0},"unknown_block",&err),"invalid edit");
  LiveSession reversed(path(L"negative.litematic"),origin,2);
  check(liveEntities(reversed.get(),markers,8)==1 && markers[0].x==-1.5 && markers[0].y==64.1,"cart translation");
  LiveSession legacy(path(L"mismatch.litematic"),origin,0,&notice);
  check(notice.find("20060210")!=std::string::npos && notice.find("4786")!=std::string::npos,"version warning");
  legacy.set({-2,64,-1},"redstone_block");
  legacy.step(6);
  liveInspect(legacy.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 2")!=std::string::npos,label);
  LiveSession multi(path(L"multi_mismatch.litematic"),origin,0,&notice);
  check(multi.info().regions==2 && multi.info().size==Cell{26,6,8} &&
        multi.info().entities==2 && notice.find("20060210")!=std::string::npos,"merged placement");
  check(liveEntities(multi.get(),markers,8)==2,"merged carts");
  check(std::any_of(markers,markers+2,[](const auto& m) {
    return m.x==-1.5 && m.y==66.1;
  }),"reversed region cart offset");
  multi.step(2);
  for(Cell p:{Cell{-1,66,-1},Cell{17,64,-1}}) {
    liveInspect(multi.get(),p,label,sizeof label);
    check(std::string(label).find("stone × 2")!=std::string::npos,label);
  }
  {
    using namespace std::chrono_literals;
    LiveSession threaded(path(L"boundary.litematic"),{15,64,0},0);
    std::unique_ptr<Projection> scene;
    threaded.refresh(src,scene);
    threaded.startWorker();
    auto waitFor=[&](uint64_t command) {
      auto deadline=std::chrono::steady_clock::now()+5s;
      while(threaded.ack<command) {
        check(std::chrono::steady_clock::now()<deadline,"worker timeout");
        threaded.refresh(src,scene);
        std::this_thread::sleep_for(1ms);
      }
    };
    const Cell top{31,319,15}, bottom{0,-64,0}, lamp{16,64,0};
    auto* grid=threaded.view();
    const auto initial=grid->blocks;
    const auto layers=grid->occupiedLayers();
    const auto* resident=scene.get();
    waitFor(threaded.set(top,"barrel"));
    waitFor(threaded.watch(top,true));
    auto* slots=threaded.contents(top);
    check(slots && slots->size==27,"async barrel contents");
    waitFor(threaded.edit(slots->slots[25],SlotAction::AddOne,"iron_ingot"));
    check(threaded.contents(top)->slots[25].count==1,"async container write");
    waitFor(threaded.set(top,"stone"));
    check(!threaded.contents(top),"container removed");
    waitFor(threaded.watch(top,false));
    check(grid->at(top) && grid->blocks==initial+1,"new section");
    check(scene.get()==resident && scene->cfg.lastLayer==23,"new block atlas and top bound");
    waitFor(threaded.set(top,"air"));
    check(!grid->at(top) && grid->blocks==initial,"section emptied");
    check(grid->occupiedLayers()==layers && scene->cfg.lastLayer==layers.second,"contract after removal");
    // Hold the first pending frame. Neither the tick loop nor writes should
    // need a renderer acknowledgement to make progress.
    threaded.runAt(40);
    threaded.set({15,64,0},"redstone_block");
    for(int i=0;i<128;++i) {
      threaded.set(bottom,"stone");
      threaded.set(bottom,"air");
    }
    threaded.set(bottom,"stone");
    std::this_thread::sleep_for(250ms);
    check(threaded.actualTps()>0,"TPS should advance with an unconsumed frame");
    threaded.runAt(0);
    check(threaded.actualTps()==0,"paused TPS");
    waitFor(threaded.step(1));
    auto tick=threaded.info().tick;
    check(tick>=4,"worker blocked by unconsumed frame");
    check(scene.get()==resident && scene->cfg.firstLayer==0,"bottom bound after frame skip");
    check(grid->at(bottom) && !grid->at(top) && grid->blocks==initial+1,"merged edits and page reuse");
    check(std::string_view(liveState(grid,grid->at(lamp))).find("lit=true")!=std::string_view::npos,
          "threaded cross-chunk lamp");
    std::this_thread::sleep_for(80ms);
    threaded.set({15,64,0},"air");
    waitFor(threaded.step(1));
    check(threaded.info().tick==tick+1,"paused single step");
    waitFor(threaded.step(20));
    check(threaded.info().tick==tick+21 && !grid->at({15,64,0}) &&
          std::string_view(liveState(grid,grid->at(lamp))).find("lit=false")!=std::string_view::npos,
          "paused multi-step and delayed lamp");
    check(threaded.actualTps()==0,"manual steps must not count towards TPS");
    const auto start=threaded.info().tick;
    threaded.runAt(maxLiveTps);
    std::this_thread::sleep_for(500ms);
    const auto measured=threaded.actualTps();
    threaded.runAt(0);
    waitFor(threaded.step(1));
    const auto advanced=threaded.info().tick-start-1;
    std::cout<<"5000 TPS target, measured "<<measured<<" TPS, "<<advanced<<" automatic ticks in ~500 ms\n";
    check(advanced>25 && measured>40,"high speed still limited to 40 TPS");
    check(threaded.actualTps()==0,"high speed pause");
  }
  LiveSession boundary(path(L"boundary.litematic"),{15,64,0},0);
  boundary.set({15,64,0},"redstone_block");
  check(std::string(liveState(boundary.get(),liveAt(boundary.get(),{16,64,0}))).find("lit=true")!=std::string::npos,
        "cross-region power");
  {
    std::unique_ptr<Projection> test;
    check(boundary.refresh(src,test),"empty entity scene");
    auto* original=test.get();
    boundary.set({9,201,0},"redstone_block");
    boundary.set({10,201,0},"tnt");
    check(boundary.info().entities==1 && boundary.refresh(src,test),"primed TNT");
    check(test.get()==original,"first entity keeps GPU");
    Camera close;
    close.pose={10.5,201.5,-6.0,Camera::pi/2,0};
    auto render=[&](bool visible) {
      Quality q; q.entities=visible; q.adaptiveDdaBatch=false;
      const auto* px=test->draw(close,640,400,false,q,false);
      return std::vector<uint8_t>(px,px+640*400*4);
    };
    auto before=render(true);
    check(before!=render(false),"visible primed TNT");
    boundary.step(6);
    check(boundary.refresh(src,test) && test.get()==original,"entity-only motion keeps GPU");
    check(render(true)!=before && !test->stats.reusedEntities,"moving TNT invalidates cache");
    boundary.step(80);
    check(boundary.refresh(src,test) && boundary.entities().empty(),"expired TNT removed");
    const auto gone=render(true);
    check(test->stats.entityTriangles==0 && gone==render(false),"no stale entity geometry");
    boundary.set({10,201,0},"sand");
    boundary.step(4);
    check(boundary.refresh(src,test) && boundary.entities().size()==1,"falling sand");
    check(test.get()==original,"new mesh without scene replacement");
    auto& sand=boundary.entities().front();
    check(std::string_view(sand.type)=="falling_block" &&
          std::string_view(sand.resource).ends_with("sand"),"falling block type");
    auto falling=render(true);
    check(falling!=render(false),"falling block pixels");
    // In this scene the sand is now entirely outside the occupied block
    // layers. Empty-layer skipping must not clip the independent entity pass.
    auto first=test->cfg.firstLayer;
    test->cfg.firstLayer=-1;
    check(render(true)==falling,"bounded and full-height traversal disagree");
    test->cfg.firstLayer=first;
  }
  LiveSession pending(path(L"scheduled.litematic"),origin,0);
  pending.step(2);
  liveInspect(pending.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 2")!=std::string::npos,label);
  check(!liveOpen(path(L"multi.litematic").schematicPath.c_str(),origin,false,&err),"duplicate container rejected");
  std::cout<<"TUFF live preview OK, "<<frame->stats.gpuName<<"\n";
  if(argc==5) {
    src.schematicPath=std::filesystem::absolute(argv[3]);
    LiveSession eater(src,{0,64,0},0,&notice);
    std::unique_ptr<Projection> scene;
    const auto stats=eater.info();
    const bool noWall=stats.size==Cell{800,81,800};
    check(stats.chunks==2500 && notice.find("20060210")!=std::string::npos,"W1 import");
    if(noWall) check(stats.regions==386 && stats.entities==0,"no-wall layout");
    else check(stats.regions==410 && stats.entities==133 && stats.size==Cell{800,83,800},"W1 layout");
    check(eater.refresh(src,scene) && scene->info.nonAirBlocks==(noWall?60823:70112),"W1 live blocks");
    Camera view;
    view.pose.pitch=-.65f;
    view.fit(scene->bounds,16./9.);
    const auto* pixels=scene->draw(view,1600,900,false,Quality{},false);
    tuff::vkc::StreamingImageWriter image;
    check(image.begin(argv[4],scene->cfg.width,scene->cfg.height) &&
          image.writeBandRgba(pixels,scene->cfg.height) && image.finish(),"W1 snapshot");
    std::cout<<"W1 regions="<<stats.regions<<" chunks="<<stats.chunks<<" blocks="<<scene->info.nonAirBlocks
             <<" entities="<<stats.entities<<std::endl;
    auto* initialScene=scene.get();
    const Cell trigger=noWall?Cell{4,87,793}:Cell{2,101,3};
    if(noWall) {
      Camera station;
      station.pose.x=5.5; station.pose.y=87.5; station.pose.z=793.5;
      station.pose.yaw=Camera::pi; station.pose.pitch=0;
      auto gate=Sight(station,1365,910).aim(eater.get());
      check(gate && gate->block==trigger,"station gate under crosshair");
      auto click=targetBlock(eater.get(),*gate,1,false);
      check(click.action==BlockAction::Use,"station gate right-click");
      eater.set(click.pos,nullptr);
    } else eater.set(trigger,nullptr);
    check(std::string(liveState(eater.get(),liveAt(eater.get(),trigger))).find(
        noWall?"open=true":"note=1")!=std::string::npos,"station input");
    int peakTnt=0;
    for(int step=1;step<=100;++step) {
      eater.step(10);
      const auto st=eater.info();
      std::vector<LiveEntity> all(st.entities);
      int n=liveEntities(eater.get(),all.data(),st.entities);
      auto count=[&](std::string_view name){
        return std::count_if(all.begin(),all.begin()+n,[&](auto& m){return m.label==name;});
      };
      peakTnt=std::max(peakTnt,int(count("TNT")));
      if(step%25!=0) continue;
      std::cout<<"GT="<<st.tick<<" entities="<<n<<" carts="<<count("矿车")<<" TNT="<<count("TNT")
               <<" falling="<<count("下落方块")<<std::endl;
      if(noWall) {
        check(count("矿车")==0 && count("TNT")==931,"no-wall cart/TNT checkpoint");
        if(step<100) {
          eater.refresh(src,scene);
          checkMirror(eater);
        }
      }
      else check(count("矿车")==133 && count("TNT")== (step==100?1064:0),"W1 minecart/TNT checkpoint");
      if(step==100) {
        std::map<std::string,int> groups;
        for(const auto& m:all) ++groups[m.label];
        for(const auto& [label,num]:groups) if(num>10) std::cout<<label<<"="<<num<<" ";
        std::cout<<std::endl;
      }
    }
    std::cout<<"Peak primed TNT (10 GT samples)="<<peakTnt<<std::endl;
    check(peakTnt>0,"no TNT fired");
    check(eater.refresh(src,scene),"W1 changed after startup");
    checkMirror(eater);
    check(scene.get()==initialScene,"world eater keeps GPU across model changes");
    check(scene->draw(view,1600,900,false,Quality{},false)!=nullptr,"W1 updated render");
    if(noWall) {
      check(eater.movingCount()>0 && scene->stats.entityTriangles>931*12,"W1 moving blocks rendered");
      eater.setPistons(false);
      eater.refresh(src,scene);
      scene->draw(view,1600,900,false,Quality{},false);
      check(scene->entityCount==931 && scene->stats.entityTriangles==931*12,"all TNT cube faces submitted");
      eater.setPistons(true);
      // Three ticks later the top row is between flashes. Use the same GPU
      // scene for the new transforms and the updated piston positions.
      auto* resident=scene.get();
      eater.step(3);
      check(eater.refresh(src,scene) && scene.get()==resident,"reuse W1 meshes");
      const auto& bodies=eater.entities();
      auto target=std::min_element(bodies.begin(),bodies.end(),[](const auto& a,const auto& b){
        return std::abs(a.x-400)+std::abs(a.fuse-57)<std::abs(b.x-400)+std::abs(b.fuse-57);
      });
      std::cout<<"TNT camera target "<<target->x<<" "<<target->y<<" "<<target->z
               <<" fuse="<<target->fuse<<" triangles="<<scene->stats.entityTriangles<<std::endl;
      Camera close;
      close.pose={target->x-6,target->y+3,target->z-10,1.03f,-.20f};
      const auto* px=scene->draw(close,1280,720,false,Quality{},false);
      std::vector<uint8_t> visible(px,px+1280*720*4);
      tuff::vkc::StreamingImageWriter png;
      auto file=std::filesystem::path(argv[4]).replace_extension(L"tnt.png");
      check(png.begin(file,1280,720) && png.writeBandRgba(px,720) && png.finish(),"TNT screenshot");
      const auto* off=scene->draw(close,1280,720,false,withoutEntities,false);
      check(!std::equal(visible.begin(),visible.end(),off),"W1 entity pixels");
    }
  }
  return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
