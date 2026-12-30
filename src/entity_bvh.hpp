#pragma once
#include "entity_types.hpp"
#include <glm/glm.hpp>
#include <algorithm>
#include <span>
#include <type_traits>
#include <cmath>
#include <unordered_map>

namespace tuff::vkc {

// Indices in entity_bvh.frag are in 16-byte records. Models use threaded
// preorder trees, so their traversal needs no per-ray stack. The top level
// splits by median and visits the near side first. One BLAS per mesh, one
// inverse per style; placements and material records stay in the original SSBO.
struct EntityBvh {
  using Word = glm::uvec4;
  static_assert(sizeof(Word)==16);
  struct Bounds {
    glm::vec3 lo{1e30f}, hi{-1e30f};
    void add(glm::vec3 p) { lo=glm::min(lo,p); hi=glm::max(hi,p); }
    glm::vec3 center() const { return (lo+hi)*.5f; }
  };
  struct Prim { Bounds bounds; uint32_t id, ref=0; };
  struct Model { Bounds bounds; uint32_t begin, end, lookup=0; };
  std::vector<Word> data{{0,0,0,0}};
  std::unordered_map<uint32_t,Model> models;
  std::unordered_map<uint64_t,uint32_t> transforms;
  uint32_t instances=0;
  size_t limit;
  bool rayQuery;
  // Vulkan instance custom indices point at the same leaves as software traversal.
  std::vector<uint32_t> hardwareLeaves;

  uint32_t append(Word w) {
    if (data.size()>=limit) throw std::length_error("Entity BVH exceeds storage buffer range");
    data.push_back(w);
    return uint32_t(data.size()-1);
  }

  template<class T> T read(const EntityRenderScene& scene, uint32_t index) const {
    T value;
    std::memcpy(&value,static_cast<const std::byte*>(scene.instances.data())+size_t(index)*16,sizeof(T));
    return value;
  }

  // lo.w = right child (TLAS) or escape (BLAS), hi.w = axis or primitive count.
  // A TLAS leaf has lo.w == 0 and stores the placement index in hi.w.
  template<class Emit>
  uint32_t tree(std::span<Prim> prims, bool top, const Emit& emit) {
    Bounds box,centers;
    for (auto& p:prims) {
      box.add(p.bounds.lo); box.add(p.bounds.hi); centers.add(p.bounds.center());
    }
    const auto pad=glm::max(glm::vec3(1e-6f),glm::max(glm::abs(box.lo),glm::abs(box.hi))*1e-6f);
    const uint32_t node=append(Word(glm::floatBitsToUint(box.lo-pad),0));
    append(Word(glm::floatBitsToUint(box.hi+pad),0));
    if (prims.size()<=(top ? 1u : 4u)) {
      data[node+1].w=top ? prims.front().id : uint32_t(prims.size());
      for (auto& p:prims) emit(p);
    } else {
      const auto extent=centers.hi-centers.lo;
      int axis=extent.y>extent.x ? 1 : 0;
      if (extent.z>extent[axis]) axis=2;
      const size_t mid=prims.size()/2;
      std::nth_element(prims.begin(),prims.begin()+mid,prims.end(),[axis](const Prim& a,const Prim& b) {
        const float x=a.bounds.center()[axis], y=b.bounds.center()[axis];
        return x==y ? a.id<b.id : x<y;
      });
      tree(prims.first(mid),top,emit);
      const uint32_t right=tree(prims.subspan(mid),top,emit);
      if (top) { data[node].w=right; data[node+1].w=axis; }
    }
    if (!top) data[node].w=uint32_t(data.size());
    return node;
  }

  const Model& model(const EntityRenderScene& scene, uint32_t id) {
    auto [it,inserted]=models.try_emplace(id);
    auto& out=it->second;
    if (!inserted) return out;
    const auto& mesh=scene.templates.at(id);
    auto vertex=[&](uint32_t k)->const EntityVertex& {
      return scene.vertices.at(mesh.vertexOffset+scene.indices.at(mesh.indexOffset+k));
    };
    auto pos=[&](uint32_t k) {
      const auto& v=vertex(k);
      return glm::vec3(v.pos[0],v.pos[1],v.pos[2]);
    };
    // MeshBuilder emits indexed quads. Trace a parallelogram once instead
    // of testing both triangles (and double-blending the diagonal). Keep
    // the exact triangle split for non-affine geometry or UV mappings.
    auto uv=[&](uint32_t k) { const auto& v=vertex(k); return glm::vec2(v.uv[0],v.uv[1]); };
    std::vector<Prim> faces;
    faces.reserve(mesh.indexCount/6);
    for (uint32_t i=0;i<mesh.indexCount;) {
      const bool quad=i%6==0 && i+5<mesh.indexCount &&
          &vertex(i)==&vertex(i+3) && &vertex(i+2)==&vertex(i+4) &&
          glm::all(glm::lessThanEqual(glm::abs((pos(i+2)-pos(i+1))-(pos(i+5)-pos(i))),glm::vec3(1e-7f))) &&
          glm::all(glm::lessThanEqual(glm::abs((uv(i+2)-uv(i+1))-(uv(i+5)-uv(i))),glm::vec2(1e-7f)));
      Bounds b;
      for (int j=0;j<3;++j) b.add(pos(i+j));
      if (quad) b.add(pos(i+5));
      out.bounds.add(b.lo); out.bounds.add(b.hi);
      faces.push_back({b,i,uint32_t(quad)});
      i+=quad ? 6 : 3;
    }
    if (faces.empty()) throw std::domain_error("Empty entity mesh");
    // A shared quad has one shading record but two hardware triangle IDs.
    if (rayQuery) {
      out.lookup=uint32_t(data.size());
      for (uint32_t i=0;i<mesh.indexCount;i+=12) append(Word(0));
    }
    out.begin=tree(faces,false,[&](const Prim& face) {
      const uint32_t i=face.id, j=i+(face.ref ? 5 : 2);
      if (rayQuery) {
        for (uint32_t tri=i/3;tri<=i/3+face.ref;++tri)
          data[out.lookup+tri/4][tri%4]=uint32_t(data.size());
      }
      const auto p=pos(i);
      const auto& n=vertex(i).normal;
      append(Word(glm::floatBitsToUint(p),i));
      append(Word(glm::floatBitsToUint(pos(i+1)-p),face.ref));
      append(Word(glm::floatBitsToUint(pos(j)-p),0));
      append(glm::floatBitsToUint(glm::vec4(n[0],n[1],n[2],0)));
      append(glm::floatBitsToUint(glm::vec4(uv(i),uv(i+1)-uv(i))));
      append(glm::floatBitsToUint(glm::vec4(uv(j)-uv(i),0,0)));
    });
    out.end=uint32_t(data.size());
    return out;
  }

  // A CPU detail grid can stream placements without materializing a TLAS.
  template<class DetailIndex=void>
  explicit EntityBvh(const EntityRenderScene& scene, size_t maxBytes, bool hardware=false,
                     DetailIndex* details=nullptr):limit(maxBytes/16),rayQuery(hardware) {
    std::vector<Prim> objects;
    const auto count=scene.entityBatchCount ? scene.batches[scene.entityBatchCount-1].firstInstance+
        scene.batches[scene.entityBatchCount-1].instanceCount : 0u;
    if ((size_t(count)+scene.alphaParts.size())*5>limit+3)
      throw std::length_error("Entity BVH exceeds storage buffer range");
    objects.reserve(std::max<size_t>(count,scene.alphaParts.size()));
    // Packed scenes frequently alternate between a few hundred styles.
    // A fixed-size cache keeps lookup bounded even with one style per placement.
    struct Transform {
      uint64_t key=0;
      uint32_t ref=0;
      glm::vec3 center{},half{};
    };
    std::array<Transform,512> cache{};
    auto populate=[&](Transform& cached,uint64_t key,uint32_t tpl,uint32_t styleIndex) {
      const auto style=read<EntityStyle>(scene,styleIndex);
      glm::mat3 m;
      for (int c=0;c<3;++c) for (int r=0;r<3;++r) m[c][r]=style.columns[c*4+r];
      const float det=glm::determinant(m);
      if (!std::isfinite(det) || std::abs(det)<1e-10f || style.w!=1.f || (!details && (style.flags&32u)))
        throw std::domain_error("Unsupported entity transform or portal");
      const auto& mesh=model(scene,tpl);
      auto [it,fresh]=transforms.try_emplace(key,uint32_t(data.size()));
      cached.center=m*mesh.bounds.center();
      const auto h=(mesh.bounds.hi-mesh.bounds.lo)*.5f;
      cached.half=glm::abs(m[0])*h.x+glm::abs(m[1])*h.y+glm::abs(m[2])*h.z;
      if (fresh) {
        const auto inv=glm::inverse(m);
        for (int c=0;c<3;++c) append(Word(glm::floatBitsToUint(inv[c]),0));
        append(Word(mesh.begin,mesh.end,det<0,mesh.lookup));
        if constexpr (!std::is_void_v<DetailIndex>) {
          // CPU grid references share one placement-relative world box per
          // transform. The GPU and its four-word transform layout are unchanged.
          const auto pad=glm::max(glm::vec3(.001f),cached.half*1e-5f);
          append(Word(glm::floatBitsToUint(cached.center-cached.half-pad),0));
          append(Word(glm::floatBitsToUint(cached.center+cached.half+pad),0));
        }
      }
      cached.ref=it->second;
      cached.key=key;
    };
    auto primitive=[&](uint32_t i,uint32_t tpl) -> Prim {
      const auto p=read<EntityPlacement>(scene,i);
      const uint64_t key=(uint64_t(tpl)<<32)|p.style;
      // The five-word style stride is odd. Within a template consecutive
      // palette entries use distinct slots until the cache wraps.
      auto& cached=cache[(p.style^(tpl*37u))&511u];
      if (!cached.ref || key!=cached.key) populate(cached,key,tpl,p.style);
      const auto mid=cached.center+glm::vec3(p.x,p.y,p.z);
      const auto half=cached.half;
      for (int k=0;k<3;++k)
        if (!std::isfinite(mid[k]) || !std::isfinite(half[k])) throw std::domain_error("Invalid entity bounds");
      return {{mid-half,mid+half},i,cached.ref};
    };
    auto finish=[&]() {
      if (objects.empty()) return 0u;
      instances+=uint32_t(objects.size());
      auto root=tree(objects,true,[&](const Prim& p) {
        if (rayQuery) hardwareLeaves.push_back(uint32_t(data.size()-2));
        append(Word(p.ref,0,0,0));
      });
      objects.clear();
      return root;
    };
    for (uint32_t b=0;b<scene.entityBatchCount;++b) {
      const auto& batch=scene.batches[b];
      for (uint32_t j=0;j<batch.instanceCount;++j) objects.push_back(primitive(batch.firstInstance+j,batch.templateId));
    }
    data[0].x=finish();
    for (uint32_t i=0;i<scene.alphaParts.size();++i) objects.push_back(primitive(scene.firstAlpha+i,scene.alphaParts[i].templateId));
    data[0].y=finish();
    // GPU rasterizes these ranges. CPU traces them with separate visibility.
    if constexpr (!std::is_void_v<DetailIndex>) {
      if (!details) return;
      auto range=[&](size_t begin,size_t end,bool signs) {
        if (begin==end) return 0u;
        size_t total=0;
        for (size_t b=begin;b<end;++b) total+=scene.batches[b].instanceCount;
        auto visit=[&](auto emit) {
          for (size_t b=begin;b<end;++b) {
            const auto& batch=scene.batches[b];
            for (uint32_t j=0;j<batch.instanceCount;++j)
              if (!emit(primitive(batch.firstInstance+j,batch.templateId))) return false;
          }
          return true;
        };
        if (details->build(total,signs,visit)) return 0u;
        // Only the BVH fallback needs full per-placement boxes for sorting.
        objects.reserve(total);
        visit([&](const Prim& p){objects.push_back(p);return true;});
        return finish();
      };
      const size_t signs=scene.entityBatchCount+scene.blockBatchCount;
      data[0].z=range(scene.entityBatchCount,signs,false);
      data[0].w=range(signs,scene.batches.size(),true);
    }
  }
};
} // namespace tuff::vkc
