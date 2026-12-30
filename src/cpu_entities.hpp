#pragma once

#include "cpu_detail_grid.hpp"
#include "headless_snapshot.hpp"

namespace tuff::vkc {

// Reuse the exact placement, style, model and BVH records of entity_bvh.frag.
// Distances stay in world units even for non-uniform display transforms.
struct CpuEntities {
  struct Hit {
    float t;
    uint32_t instance,face;
    glm::vec4 color;
  };
  const EntityRenderScene& scene;
  const TextureAtlasArray& blocks;
  CpuDetailIndex fixed;
  EntityBvh bvh;
  glm::vec3 offset;
  int minY;

  CpuEntities(const EntityRenderScene& s,const RaymarchWorldData& w,const AssetPack& assets)
      : scene(s),blocks(assets.blockTextures),bvh(s,size_t(UINT32_MAX)*16,false,&fixed),
        offset(w.minSecX*16.-s.originX,w.minSecY*16.-s.originY,w.minSecZ*16.-s.originZ),
        minY(w.minSecY*16) {}

  glm::vec3 xyz(uint32_t i) const {
    return glm::uintBitsToFloat(glm::uvec3(bvh.data[i]));
  }
  static glm::vec3 reciprocal(glm::vec3 d) {
    for (int i=0;i<3;i++) d[i]=std::abs(d[i])<1e-25f ? 1e25f : 1.f/d[i];
    return d;
  }
  bool intersects(uint32_t node,glm::vec3 o,glm::vec3 inv,float limit) const {
    auto a=(xyz(node)-o)*inv, b=(xyz(node+1)-o)*inv;
    auto lo=glm::min(a,b),hi=glm::max(a,b);
    return std::max({0.f,lo.x,lo.y,lo.z})<=std::min({limit,hi.x,hi.y,hi.z});
  }
  glm::vec4 texel(const EntityStyle& mat,glm::vec2 uv) const {
    const bool block=mat.flags&4;
    const auto& atlas=scene.texAtlas;
    const auto w=block ? blocks.width : atlas.width, h=block ? blocks.height : atlas.height;
    if (!w || !h || (block && blocks.mips.empty())) return {};
    auto pixel=[&](int i,uint32_t dim) {
      float a=mat.uvRect[i], b=mat.uvRect[i+2];
      float v=a+b*std::clamp(uv[i],0.f,1.f);
      if (b*dim>=1.f) v=std::clamp(v,a+.48f/dim,a+b-.48f/dim);
      return uint32_t(std::clamp(v*dim,0.f,float(dim-1)));
    };
    const auto& data=block ? blocks.mips.front() : atlas.rgbaLayers;
    const size_t index=((size_t(mat.texLayer)*h+pixel(1,h))*w+pixel(0,w))*4;
    if (index+4>data.size()) return {};
    uint32_t color;
    std::memcpy(&color,&data[index],4);
    return glm::unpackUnorm4x8(color);
  }

  void trace(glm::vec3 origin,glm::vec3 d,const HeadlessSnapshotConfig& cfg,
             glm::vec3 sun,std::vector<Hit>& hits,float limit) const {
    const auto& nodes=bvh.data;
    const glm::vec3 o=origin+offset, invD=reciprocal(d);
    Hit opaque{limit,UINT32_MAX,UINT32_MAX,{}};
    auto before=[](const Hit& a,const Hit& b) {
      if (a.t!=b.t) return a.t<b.t;
      return a.instance!=b.instance ? a.instance<b.instance : a.face<b.face;
    };
    // TLAS leaves already passed a world-space slab test. Grid cells can
    // contain many unrelated boards, so reject them before the inverse transform.
    const bool checkGrid=glm::all(glm::greaterThanEqual(glm::abs(d),glm::vec3(1e-7f)));
    const auto pad=glm::abs(o)*4e-6f;
    auto model=[&](uint32_t idx,uint32_t xf,bool alpha,bool grid) {
      auto place=bvh.read<EntityPlacement>(scene,idx);
      const auto relative=o-glm::vec3(place.x,place.y,place.z);
      if (grid && checkGrid) {
        const auto a=(xyz(xf+4)-relative-pad)*invD,b=(xyz(xf+5)-relative+pad)*invD;
        const auto lo=glm::min(a,b),hi=glm::max(a,b);
        if (std::max({0.f,lo.x,lo.y,lo.z})>std::min({opaque.t,hi.x,hi.y,hi.z})) return;
      }
      glm::mat3 inv(xyz(xf),xyz(xf+1),xyz(xf+2));
      const auto mesh=nodes[xf+3];
      auto ro=inv*relative,rd=inv*d,rcp=reciprocal(rd);
      for (uint32_t n=mesh.x;n<mesh.y;) {
        if (!intersects(n,ro,rcp,opaque.t)) { n=nodes[n].w; continue; }
        auto count=nodes[n+1].w;
        n+=2;
        for (uint32_t j=0;j<count;++j,n+=6) {
          auto a=ro-xyz(n),e=xyz(n+1),f=xyz(n+2);
          auto p=glm::cross(rd,f),q=glm::cross(a,e);
          float det=glm::dot(e,p);
          if (std::abs(det)<1e-12f) continue;
          float t=glm::dot(f,q)/det;
          if (!(t>.00001f && t<=opaque.t)) continue;
          if (cfg.slice.enabled) {
            float y=minY+origin.y+t*d.y;
            if (y<cfg.slice.minY || y>=cfg.slice.maxY+1.f) continue;
          }
          float u=glm::dot(a,p)/det,v=glm::dot(rd,q)/det;
          if (std::min(u,v)<-1e-6f || (nodes[n+1].w ? std::max(u,v) : u+v)>1.000001f) continue;
          auto normal=glm::normalize(xyz(n+3)*inv);
          if (alpha && glm::dot(d,normal)>=0) continue;
          if (!alpha && ((det<0)!=(mesh.z!=0))) normal=-normal;
          auto st=glm::uintBitsToFloat(nodes[n+4]);
          const auto mat=bvh.read<EntityStyle>(scene,place.style);
          auto tex=texel(mat,glm::vec2(st)+u*glm::vec2(st.z,st.w)+v*glm::vec2(xyz(n+5)));
          if (alpha ? tex.a<=0.f : tex.a<.5f) continue;
          tex*=glm::unpackUnorm4x8(mat.tintRgba);
          float shade=glm::dot(normal*normal,glm::vec3(.6f,normal.y>=0 ? 1.f : .5f,.8f));
          if (mat.flags&1) shade=glm::mix(shade,1.f,.65f);
          else if (cfg.enableSunShadow && glm::dot(normal,sun)<=0) shade*=.85f;
          Hit hit{t,idx,nodes[n].w,glm::vec4(glm::vec3(tex)*shade,alpha ? tex.a : 1.f)};
          if (alpha) hits.push_back(hit);
          else if (before(hit,opaque)) opaque=hit;
        }
      }
    };
    auto visit=[&](uint32_t node,bool alpha=false) {
      // Median splits bound the stack by the bit width of an instance index.
      uint32_t stack[33],size=0;
      while (node) {
        if (intersects(node,o,invD,opaque.t)) {
          if (auto right=nodes[node].w) {
            bool reverse=d[nodes[node+1].w]<0;
            stack[size++]=reverse ? node+2 : right;
            node=reverse ? right : node+2;
            continue;
          }
          model(nodes[node+1].w,nodes[node+2].x,alpha,false);
        }
        node=size ? stack[--size] : 0;
      }
    };
    if (cfg.showEntities) visit(nodes[0].x);
    visit(nodes[0].z);
    auto gridModel=[&](uint32_t idx,uint32_t xf,bool alpha){model(idx,xf,alpha,true);};
    fixed.blocks.trace(o,d,opaque.t,gridModel);
    if (cfg.showSigns) {
      visit(nodes[0].w);
      fixed.signs.trace(o,d,opaque.t,gridModel);
    }
    if (cfg.showEntities) visit(nodes[0].y,true);
    if (opaque.instance!=UINT32_MAX) hits.push_back(opaque);
    if (hits.size()>1) {
      std::sort(hits.begin(),hits.end(),before);
      hits.erase(std::unique(hits.begin(),hits.end(),[](const Hit& a,const Hit& b) {
        return a.t==b.t && a.instance==b.instance;
      }),hits.end());
    }
  }
};

} // namespace tuff::vkc
