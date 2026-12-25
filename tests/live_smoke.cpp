#include "live_session.hpp"
#include "viewer_export.hpp"
#include <iostream>
#include <map>

using namespace viewer;
static void check(bool ok,const char* why) {
  if(!ok) throw std::runtime_error(why);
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
  const Cell origin{-4,63,-4};
  std::string notice;
  LiveSession sim(path(L"basic.litematic"),origin,0,&notice);
  check(notice.empty(),"unexpected data version warning");
  check(sim.info().chunks==4 && sim.info().tick==0,"placement");
  char label[1024];
  Cell dispenser{-1,64,-1};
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
  sim.set({-2,64,-1},"redstone_block");
  sim.step(6);
  sim.refresh(src,frame);
  check(draw()!=a,"GPU after placing a power source");
  liveInspect(sim.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 2")!=std::string::npos,label);
  Marker markers[8];
  check(liveMarkers(sim.get(),markers,8)==2,"new item entity");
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
  sim.set({1,64,0},nullptr);
  check(sim.refresh(src,frame) && draw()!=a,"switch and update GPU");
  check(std::string(liveState(sim.get(),liveAt(sim.get(),{0,64,0}))).find("lit=true")!=std::string::npos,"lamp lit");
  sim.set({1,64,0},nullptr);sim.step(4);
  check(std::string(liveState(sim.get(),liveAt(sim.get(),{0,64,0}))).find("lit=false")!=std::string::npos,"lamp scheduled off");
  LiveError err;
  check(!liveSet(sim.get(),{16,64,0},"stone",&err),"chunk boundary");
  check(!liveSet(sim.get(),{0,63,0},"unknown_block",&err),"invalid edit");
  LiveSession reversed(path(L"negative.litematic"),origin,2);
  check(liveMarkers(reversed.get(),markers,8)==1 && markers[0].x==-1.5 && markers[0].y==64.35,"cart translation");
  LiveSession legacy(path(L"mismatch.litematic"),origin,0,&notice);
  check(notice.find("20060210")!=std::string::npos && notice.find("4786")!=std::string::npos,"version warning");
  legacy.set({-2,64,-1},"redstone_block");
  legacy.step(6);
  liveInspect(legacy.get(),dispenser,label,sizeof label);
  check(std::string(label).find("stone × 2")!=std::string::npos,label);
  LiveSession multi(path(L"multi_mismatch.litematic"),origin,0,&notice);
  check(multi.info().regions==2 && multi.info().size==Cell{26,6,8} &&
        multi.info().entities==2 && notice.find("20060210")!=std::string::npos,"merged placement");
  check(liveMarkers(multi.get(),markers,8)==2,"merged carts");
  check(std::any_of(markers,markers+2,[](const auto& m) {
    return m.x==-1.5 && m.y==66.35;
  }),"reversed region cart offset");
  multi.step(2);
  for(Cell p:{Cell{-1,66,-1},Cell{17,64,-1}}) {
    liveInspect(multi.get(),p,label,sizeof label);
    check(std::string(label).find("stone × 2")!=std::string::npos,label);
  }
  LiveSession boundary(path(L"boundary.litematic"),{15,64,0},0);
  boundary.set({15,64,0},"redstone_block");
  check(std::string(liveState(boundary.get(),liveAt(boundary.get(),{16,64,0}))).find("lit=true")!=std::string::npos,
        "cross-region power");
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
    const Cell trigger=noWall?Cell{4,87,793}:Cell{2,101,3};
    eater.set(trigger,nullptr);
    check(std::string(liveState(eater.get(),liveAt(eater.get(),trigger))).find(
        noWall?"open=true":"note=1")!=std::string::npos,"station input");
    int peakTnt=0;
    for(int step=1;step<=100;++step) {
      eater.step(10);
      const auto st=eater.info();
      std::vector<Marker> all(st.entities);
      int n=liveMarkers(eater.get(),all.data(),st.entities);
      auto count=[&](std::string_view name){
        return std::count_if(all.begin(),all.begin()+n,[&](auto& m){return m.label==name;});
      };
      peakTnt=std::max(peakTnt,int(count("TNT")));
      if(step%25!=0) continue;
      std::cout<<"GT="<<st.tick<<" entities="<<n<<" carts="<<count("矿车")<<" TNT="<<count("TNT")
               <<" falling="<<count("下落方块")<<std::endl;
      if(noWall) check(count("矿车")==0,"unexpected cart");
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
    check(scene->draw(view,1600,900,false,Quality{},false)!=nullptr,"W1 updated render");
  }
  return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
