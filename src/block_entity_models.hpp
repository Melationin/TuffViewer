#pragma once

// Included in entity_mesher.cpp alongside the other MeshBuilder templates.
// Both the voxel baker and the raster fallback use these exact meshes.
uint32_t bannerDye(std::string_view name) {
  constexpr std::string_view colors[]{"white","orange","magenta","light_blue","yellow","lime","pink","gray",
                                      "light_gray","cyan","purple","blue","brown","green","red","black"};
  for (int i=0;i<16;++i) if (name==colors[i]) return dyeColorRgba(i);
  return 0xffffffffu;
}

TexSlice bannerCloth(EntityAtlasBuilder& atlas, std::string_view color, const SchematicBlockDetail* data,
                     std::unordered_map<std::string,TexSlice>& cache) {
  std::string key(color);
  if (data) for (const auto& [pattern,dye] : data->patterns) key+="|"+pattern+"="+dye;
  if (auto it=cache.find(key);it!=cache.end()) return it->second;

  // Compose before mip generation so successive masks do not z-fight.
  auto cloth=atlas.loadFromJar("assets/minecraft/textures/entity/banner/base.png",255,255,255);
  const auto src=cloth.layer;
  cloth.layer=atlas.allocateBlankLayer();
  auto* dst=atlas.layerPixels(cloth.layer);
  const auto* base=atlas.layerPixels(src);
  const auto tint=bannerDye(color);
  for (size_t p=0;p<kAtlasSize*kAtlasSize*4u;p+=4) {
    for (int c=0;c<3;++c) dst[p+c]=uint8_t(base[p+c]*((tint>>(8*c))&255)/255);
    dst[p+3]=base[p+3];
  }
  if (data) for (const auto& [pattern,dye] : data->patterns) {
    auto name=stripNamespace(pattern);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_")!=std::string::npos) continue;
    auto mask=atlas.loadFromJar("assets/minecraft/textures/entity/banner/"+name+".png");
    if (!mask.valid || mask.origW!=cloth.origW || mask.origH!=cloth.origH) continue;
    const auto ink=bannerDye(dye);
    // Loading another texture may have moved the atlas storage.
    dst=atlas.layerPixels(cloth.layer);
    const auto* layer=atlas.layerPixels(mask.layer);
    for (size_t p=0;p<kAtlasSize*kAtlasSize*4u;p+=4) {
      unsigned alpha=layer[p+3];
      for (int c=0;c<3;++c) {
        unsigned rgb=layer[p+c]*((ink>>(8*c))&255)/255;
        dst[p+c]=uint8_t((rgb*alpha+dst[p+c]*(255-alpha)+127)/255);
      }
    }
  }
  cache.emplace(std::move(key),cloth);
  return cloth;
}

void emitHeadOrBody(const std::string& name, std::string_view state, glm::vec3 base,
                    TemplateLibrary& lib, auto& emit) {
  const glm::vec3 up(0,1,0);
  const auto facing=extractStateProp(state,"facing");
  const float angle=facing=="west" ? 90.f : facing=="north" ? 180.f : facing=="east" ? 270.f : 0.f;
  const float rotation=22.5f*float(std::atoi(extractStateProp(state,"rotation").c_str())&15);
  auto at=[&](float degrees) {
    return glm::rotate(glm::translate(glm::mat4(1),base),-degrees*kDegToRad,up);
  };
  if (name=="bell") {
    auto id=lib.getOrBuild("block/bell",[](MeshBuilder& m) {
      m.addMcBox({0,24,0},{},{-3,6,-3},{6,7,6},0,0,0,32,32);
      m.addMcBox({0,24,0},{},{-4,4,-4},{8,2,8},0,0,13,32,32);
    });
    // The bell and inactive conduit use upward-positive model Y.
    // Undo addMcBox's living-entity X/Y conversion for these two models.
    emit(id,glm::scale(at(0),glm::vec3(-1,-1,1)),"bell/bell_body");
  } else if (name=="conduit") {
    auto id=lib.getOrBuild("block/conduit",[](MeshBuilder& m) {
      m.addMcBox({0,24,0},{},{-3,-3,-3},{6,6,6},0,0,0,32,16);
    });
    const auto center=glm::translate(at(0),glm::vec3(0,.5f,0));
    emit(id,glm::scale(center,glm::vec3(-1,-1,1)),"conduit/base");
  } else {
    const bool wall=name.find("_wall_")!=std::string::npos;
    auto mat=at(wall ? angle+180 : rotation);
    if (wall) mat=glm::translate(mat,glm::vec3(0,.25f,.25f));
    auto kind=name.substr(0,name.rfind('_'));
    if (kind.ends_with("_wall")) kind.resize(kind.size()-5);
    if (kind=="dragon") {
      auto id=lib.getOrBuild("block/dragon_head",[](MeshBuilder& m) {
        const glm::vec3 pivot{0,24,0};
        m.addMcBox(pivot,{},{-6,-1,-24},{12,5,16},0,176,44,256,256);
        m.addMcBox(pivot,{},{-8,-8,-10},{16,16,16},0,112,30,256,256);
        for(float x : {-5.f,3.f}) {
          m.addMcBox(pivot,{},{x,-12,-4},{2,4,6},0,0,0,256,256,x<0);
          m.addMcBox(pivot,{},{x,-3,-22},{2,2,4},0,112,0,256,256,x<0);
        }
        m.addMcBox({0,28,-8},{11.46f,0,0},{-6,0,-16},{12,4,16},0,176,65,256,256);
      });
      emit(id,glm::scale(glm::translate(mat,{0,7.986666f/16,0}),glm::vec3(.75f)),"enderdragon/dragon");
    } else if (kind=="piglin") {
      auto id=lib.getOrBuild("block/piglin_head",[](MeshBuilder& m) {
        const glm::vec3 pivot{0,24,0};
        m.addMcBox(pivot,{},{-5,-8,-4},{10,8,8},0,0,0,64,64);
        m.addMcBox(pivot,{},{-2,-4,-5},{4,4,1},0,31,1,64,64);
        for (float side : {-1.f,1.f}) {
          m.addMcBox(pivot,{},{side>0?2.f:-3.f,-2,-5},{1,2,1},0,2,side>0?4:0,64,64);
          m.addMcBox({4.5f*side,18,0},{0,0,-30*side},{side>0?0.f:-1.f,0,-2},{1,5,4},0,side>0?51:39,6,64,64);
        }
      });
      emit(id,mat,"piglin/piglin");
    } else {
      const bool human=kind=="player" || kind=="zombie";
      const auto path=kind=="player"?"player/wide/steve":kind=="zombie"?"zombie/zombie":
                      kind=="creeper"?"creeper/creeper":kind=="wither_skeleton"?"skeleton/wither_skeleton":"skeleton/skeleton";
      auto id=lib.getOrBuild(human?"block/human_head":"block/skull",[&](MeshBuilder& m) {
        m.addMcBox({0,24,0},{},{-4,-8,-4},{8,8,8},0,0,0,64,human?64:32);
        if (human) m.addMcBox({0,24,0},{},{-4,-8,-4},{8,8,8},.25f,32,0,64,64);
      });
      emit(id,mat,path);
    }
  }
}

void emitPotSides(TemplateLibrary& lib, const glm::mat4& mat, auto& emit) {
  const glm::vec3 up(0,1,0);
  auto face=lib.getOrBuild("block/pot_side",[](MeshBuilder& m) {
    constexpr float a=7.f/16, u=1.f/16;
    m.addQuad({-a,1,a},{-a,0,a},{a,0,a},{a,1,a},{u,0},{u,1},{1-u,1},{1-u,0},{0,0,1});
  });
  // PotDecorations stores back, left (-X), right (+X), front.
  const float angles[]={180,-90,90,0};
  for(int i=0;i<4;++i) {
    emit(face,glm::rotate(mat,angles[i]*kDegToRad,up),i);
  }
}

void emitBlockDetail(const std::string& name, std::string_view state, glm::vec3 base,
                     const SchematicBlockDetail* data, EntityAtlasBuilder& atlas, TemplateLibrary& lib,
                     std::unordered_map<std::string,TexSlice>& bannerCache, bool bakedSides, auto& emit) {
  auto skin=[&](const std::string& path) {
    return atlas.loadFromJar("assets/minecraft/textures/entity/"+path+".png");
  };
  const glm::vec3 up(0,1,0);
  const auto facing=extractStateProp(state,"facing");
  const float angle=facing=="west" ? 90.f : facing=="north" ? 180.f : facing=="east" ? 270.f : 0.f;
  const float rotation=22.5f*float(std::atoi(extractStateProp(state,"rotation").c_str())&15);
  auto at=[&](float degrees) {
    return glm::rotate(glm::translate(glm::mat4(1),base),-degrees*kDegToRad,up);
  };
  if (name=="end_portal" || name=="end_gateway") {
    auto id=lib.getOrBuild("block/"+name,[&](MeshBuilder& m) {
      if (name=="end_gateway") {
        m.addLocalBox({-.5f,0,-.5f},{.5f,1,.5f});
      } else {
        // TheEndPortalBlockEntity only exposes the two Y faces.
        for (float y : {.375f,.75f}) {
          float z=y>.5f?.5f:-.5f;
          m.addQuad({-.5f,y,-z},{-.5f,y,z},{.5f,y,z},{.5f,y,-z},
                    {0,0},{0,1},{1,1},{1,0},{0,2*z,0});
        }
      }
    });
    const auto portal=skin("end_portal/end_portal");
    emit(id,at(0),portal,portal.valid ? 0xffffffffu : 0xff23170bu,1u | (portal.valid ? 32u : 0u));
  } else if (name.ends_with("_banner")) {
    const bool wall=name.ends_with("_wall_banner");
    const auto color=name.substr(0,name.size()-(wall?12:7));
    auto mat=glm::scale(at((wall?angle:rotation)+180),glm::vec3(2.f/3.f));
    float y=wall?3.5f:-20.f, z=wall?10.5f:0.f;
    auto frame=lib.getOrBuild(wall?"block/banner_bar":"block/banner_stand",[&](MeshBuilder& m) {
      if (!wall) m.addMcBox({0,24,0},{},{-1,-42,-1},{2,42,2},0,44,0,64,64);
      m.addMcBox({0,y,z},{},{-10,0,-1},{20,2,2},0,0,42,64,64);
    });
    auto flag=lib.getOrBuild(wall?"block/banner_wall":"block/banner",[&](MeshBuilder& m) {
      m.addMcBox({0,y,z},{},{-10,0,-2},{20,40,1},0,0,0,64,64);
    });
    emit(frame,mat,skin("banner/banner_base"));
    emit(flag,mat,bannerCloth(atlas,color,data,bannerCache));
  } else if (name=="decorated_pot") {
    auto mat=at(angle+180);
    auto neck=lib.getOrBuild("block/pot_neck",[](MeshBuilder& m) {
      m.addMcBox({0,24,0},{},{-4,-20,-4},{8,3,8},-.1f,0,0,32,32);
      m.addMcBox({0,24,0},{},{-3,-17,-3},{6,1,6},.2f,0,5,32,32);
      constexpr float a=7.f/16, u=14.f/32, v=13.f/32;
      for (float y : {0.f,1.f}) {
        const float x=y*u;
        constexpr float v0=v+u, v1=v;
        m.addQuad({-a,y,-a},{-a,y,a},{a,y,a},{a,y,-a},
                  {x,v0},{x,v1},{x+u,v1},{x+u,v0},{0,2*y-1,0});
      }
    });
    emit(neck,mat,skin("decorated_pot/decorated_pot_base"));
    if (bakedSides) return;
    auto side = [&](uint32_t face, const glm::mat4& transform, int i) {
      std::string design="decorated_pot_side";
      if (data) {
        const auto id=stripNamespace(data->sherds[i]);
        if (id.ends_with("_pottery_sherd") && id.find_first_not_of("abcdefghijklmnopqrstuvwxyz_")==std::string::npos)
          design=id.substr(0,id.size()-6)+"_pattern";
      }
      auto tex=atlas.loadFirstAvailable({"assets/minecraft/textures/entity/decorated_pot/"+design+".png",
                                        "assets/minecraft/textures/entity/decorated_pot/decorated_pot_side.png"},145,76,54);
      emit(face,transform,tex);
    };
    emitPotSides(lib,mat,side);
  } else {
    auto withSkin = [&](uint32_t id, const glm::mat4& mat, const char* path) {
      emit(id, mat, skin(path));
    };
    emitHeadOrBody(name, state, base, lib, withSkin);
  }
}
