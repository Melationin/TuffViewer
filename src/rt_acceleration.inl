// Members of HeadlessCtx. Geometry inputs are discarded after the static build.
bool supportsRayQuery=false;
RaymarchWorldData rtWorld;
std::vector<BlockRenderInfo> rtBlocks;
std::vector<BakedQuadGpu> rtQuads;
VkPipeline rtPipeline=VK_NULL_HANDLE;
struct Acceleration {
  VkAccelerationStructureKHR handle=VK_NULL_HANDLE;
  AllocatedBuffer data{};
};
std::vector<Acceleration> acceleration, entityAcceleration;
AllocatedBuffer faceData;
double rtMeshMs=0,rtBuildMs=0,rtResident=0,rtPeak=0;
uint64_t rtTriangles=0;

void freeRtBuffer(AllocatedBuffer& buf) {
  if (buf.buffer) vmaDestroyBuffer(allocator,buf.buffer,buf.allocation);
  buf={};
}
void releaseStructures(std::vector<Acceleration>& items) {
  if (!items.empty()) {
    auto destroy=reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device,"vkDestroyAccelerationStructureKHR"));
    for(auto it=items.rbegin();it!=items.rend();++it) {
      if(it->handle) destroy(device,it->handle,nullptr);
      freeRtBuffer(it->data);
    }
    items.clear();
  }
}
void releaseAcceleration() {
  releaseStructures(acceleration);
  freeRtBuffer(faceData);
}
VkDeviceAddress address(const AllocatedBuffer& buf) {
  VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
  info.buffer=buf.buffer;
  return vkGetBufferDeviceAddress(device,&info);
}
static constexpr auto rtInput=VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
static constexpr auto rtStage=VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
static constexpr auto rtRead=VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
struct Work {
  HeadlessCtx& ctx;
  AllocatedBuffer vertices{},indices{},scratch{};
  ~Work(){ctx.freeRtBuffer(vertices);ctx.freeRtBuffer(indices);ctx.freeRtBuffer(scratch);}
};

// The block and entity TLAS have independent lifetimes and descriptor sets.
template<class Populate>
bool buildStructures(std::vector<Acceleration>& target,
                     const VkPhysicalDeviceAccelerationStructurePropertiesKHR& limits,
                     double before, std::string& error, Populate populate) {
#define LOAD_RT(f) auto f=reinterpret_cast<PFN_##f>(vkGetDeviceProcAddr(device,#f)); if(!f){error=#f " unavailable";return false;}
  LOAD_RT(vkCreateAccelerationStructureKHR)
  LOAD_RT(vkGetAccelerationStructureBuildSizesKHR)
  LOAD_RT(vkCmdBuildAccelerationStructuresKHR)
  LOAD_RT(vkGetAccelerationStructureDeviceAddressKHR)
#undef LOAD_RT
  auto build=[&](VkAccelerationStructureGeometryKHR& geometry,uint32_t count,Work& work,bool top) {
    VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bi.type=top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bi.flags=&target==&acceleration && top && count>100000 ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR :
                                     VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bi.mode=VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.geometryCount=1;
    bi.pGeometries=&geometry;
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&bi,&count,&sizes);
    auto& as=target.emplace_back();
    const VkDeviceSize align=limits.minAccelerationStructureScratchOffsetAlignment;
    if(!createBuffer(sizes.accelerationStructureSize,VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR|
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,0,as.data,error) ||
       !createBuffer(sizes.buildScratchSize+align,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,0,work.scratch,error)) return false;
    if (&target==&acceleration) rtPeak=std::max(rtPeak,queryDeviceLocalUsedMB()-before);
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer=as.data.buffer; ci.size=sizes.accelerationStructureSize; ci.type=bi.type;
    auto res=vkCreateAccelerationStructureKHR(device,&ci,nullptr,&as.handle);
    if(res!=VK_SUCCESS){ error="BVH creation failed: "+vkResultStr(res); return false; }
    bi.dstAccelerationStructure=as.handle;
    bi.scratchData.deviceAddress=(address(work.scratch)+align-1)&~(align-1);
    VkAccelerationStructureBuildRangeInfoKHR range{count,0,0,0};
    const auto* ptr=&range;
    if(!beginCmd(error)) return false;
    vkCmdBuildAccelerationStructuresKHR(cmd,1,&bi,&ptr);
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask=rtStage; barrier.srcAccessMask=VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    barrier.dstStageMask=rtStage|VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; barrier.dstAccessMask=rtRead;
    if (&target==&entityAcceleration) barrier.dstStageMask|=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount=1; dep.pMemoryBarriers=&barrier;
    vkCmdPipelineBarrier2(cmd,&dep);
    return submitAndWait(error);
  };
  auto lastAddress=[&]() {
    VkAccelerationStructureDeviceAddressInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    info.accelerationStructure=target.back().handle;
    return vkGetAccelerationStructureDeviceAddressKHR(device,&info);
  };
  std::vector<VkAccelerationStructureInstanceKHR> instances;
  if (!populate(build,lastAddress,instances)) return false;
  {
    Work w{*this};
    if(!uploadDeviceBuffer(instances.data(),instances.size()*sizeof(VkAccelerationStructureInstanceKHR),rtInput,
                           rtStage,VK_ACCESS_2_SHADER_READ_BIT,w.vertices,error)) return false;
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.geometryType=VK_GEOMETRY_TYPE_INSTANCES_KHR;
    g.geometry.instances.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    g.geometry.instances.data.deviceAddress=address(w.vertices);
    if(!build(g,uint32_t(instances.size()),w,true)) return false;
  }
  return true;
}

std::vector<Acceleration> displayAcceleration;
uint32_t displayGroups=0;
bool buildDisplayAcceleration(std::vector<uint32_t>& data, size_t capacity, std::string& error) {
  constexpr uint32_t groupSize=4096;
  VkPhysicalDeviceAccelerationStructurePropertiesKHR caps{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&caps};
  vkGetPhysicalDeviceProperties2(physicalDevice,&props);
  if (caps.maxPerStageDescriptorAccelerationStructures<2 || caps.maxDescriptorSetAccelerationStructures<2) {
    error="Insufficient acceleration structure bindings"; return false;
  }
  std::vector<VkAabbPositionsKHR> boxes;
  // Header points to the primitive ID -> subtree root table. A node with
  // n leaves occupies 20*n + 8*(n-1) words. Never cut through touching
  // or intersecting siblings: their order must be resolved inside one group.
  const auto base=uint32_t(data.size());
  data[0]=base;
  auto f=[&](uint32_t i){return std::bit_cast<float>(data.at(i));};
  auto cut=[&](auto&& self,uint32_t i,uint32_t end)->void {
    auto right=data[i+3], split=data[i+7];
    const unsigned count=(end-i+8)/28;
    if(right && count>groupSize && split<3 && f(i+12+split)<f(right+split)){
      self(self,i+8,right);
      self(self,right,end);
    }else{
      data.push_back(i);
      boxes.push_back({f(i),f(i+1),f(i+2),f(i+4),f(i+5),f(i+6)});
    }
  };
  cut(cut,1,base);
  if (data.size()>capacity) {error="Group table exceeds storage buffer range";return false;}
  if(boxes.empty() || boxes.size()>caps.maxPrimitiveCount){error="Bad group count";return false;}
  const bool ok=buildStructures(displayAcceleration,caps,0,error,[&](auto build,auto lastAddress,auto& instances) {
    Work w{*this};
    if (!uploadDeviceBuffer(boxes.data(),boxes.size()*sizeof(VkAabbPositionsKHR),rtInput,
                            rtStage,VK_ACCESS_2_SHADER_READ_BIT,w.vertices,error))return false;
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.geometryType=VK_GEOMETRY_TYPE_AABBS_KHR;
    auto& b=g.geometry.aabbs;
    b.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    b.data.deviceAddress=address(w.vertices);
    b.stride=sizeof(VkAabbPositionsKHR);
    if (!build(g,uint32_t(boxes.size()),w,false)) return false;
    VkAccelerationStructureInstanceKHR inst{};
    for (int k=0;k<3;++k) inst.transform.matrix[k][k]=1.f;
    inst.mask=255;
    inst.accelerationStructureReference=lastAddress();
    instances.push_back(inst);
    return true;
  });
  if (ok) {
    displayGroups=uint32_t(boxes.size());
    std::printf("[DisplayBVH] %u spatial groups\n",displayGroups);
  }
  return ok;
}

bool buildEntityAcceleration(const EntityRenderScene& scene, const EntityBvh& tree, std::string& error) {
  VkPhysicalDeviceAccelerationStructurePropertiesKHR caps{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&caps};
  vkGetPhysicalDeviceProperties2(physicalDevice,&props);
  if (tree.instances>caps.maxInstanceCount || tree.data.size()>0x1000000ull) {
    error="Entity BVH exceeds hardware instance or custom-index limit";
    return false;
  }
  return buildStructures(entityAcceleration,caps,0,error,[&](auto build,auto lastAddress,auto& instances) {
    // Upload template-local geometry once. All placements of a mesh share its BLAS.
    Work geometry{*this};
    if (!uploadDeviceBuffer(scene.vertices.data(),scene.vertices.size()*sizeof(EntityVertex),rtInput,
                            rtStage,VK_ACCESS_2_SHADER_READ_BIT,geometry.vertices,error) ||
        !uploadDeviceBuffer(scene.indices.data(),scene.indices.size()*sizeof(uint32_t),rtInput,
                            rtStage,VK_ACCESS_2_SHADER_READ_BIT,geometry.indices,error)) return false;
    std::unordered_map<uint32_t,VkDeviceAddress> addresses;
    for (const auto& [id,model]:tree.models) {
      const auto& tpl=scene.templates.at(id);
      if (tpl.indexCount/3>caps.maxPrimitiveCount) {error="Entity mesh too large"; return false;}
      VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
      g.geometryType=VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      auto& t=g.geometry.triangles;
      t.sType=VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
      t.vertexFormat=VK_FORMAT_R32G32B32_SFLOAT;
      t.vertexData.deviceAddress=address(geometry.vertices)+tpl.vertexOffset*sizeof(EntityVertex);
      t.vertexStride=sizeof(EntityVertex);
      t.maxVertex=uint32_t(scene.vertices.size()-tpl.vertexOffset-1);
      t.indexType=VK_INDEX_TYPE_UINT32;
      t.indexData.deviceAddress=address(geometry.indices)+tpl.indexOffset*sizeof(uint32_t);
      Work scratch{*this};
      if (!build(g,tpl.indexCount/3,scratch,false)) return false;
      addresses.emplace(model.begin,lastAddress());
    }
    instances.reserve(tree.instances);
    for (uint32_t leaf:tree.hardwareLeaves) {
      const uint32_t i=tree.data[leaf+1].w, xf=tree.data[leaf+2].x;
      const auto p=tree.read<EntityPlacement>(scene,i);
      const auto style=tree.read<EntityStyle>(scene,p.style);
      VkAccelerationStructureInstanceKHR inst{};
      for (int r=0;r<3;++r) for (int c=0;c<3;++c)
        inst.transform.matrix[r][c]=style.columns[4*c+r];
      inst.transform.matrix[0][3]=p.x;
      inst.transform.matrix[1][3]=p.y;
      inst.transform.matrix[2][3]=p.z;
      inst.instanceCustomIndex=leaf;
      inst.mask=i<scene.firstAlpha ? 1 : 2;
      inst.accelerationStructureReference=addresses.at(tree.data[xf+3].x);
      instances.push_back(inst);
    }
    return true;
  });
}

bool buildAcceleration(std::string& error) {
  if (!supportsRayQuery || rtBlocks.empty()) { error="Vulkan ray queries unavailable"; return false; }
  using Clock=std::chrono::steady_clock;
  const auto start=Clock::now();
  VkPhysicalDeviceAccelerationStructurePropertiesKHR limits{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&limits};
  vkGetPhysicalDeviceProperties2(physicalDevice,&props);
  RtMesh mesh;
  size_t maxFaces=96u*1024u*1024u;
  if(!buildRtMesh(rtWorld,rtBlocks,rtQuads,maxFaces,mesh,error)) return false;
  if(mesh.faces.empty()) {error="No BVH primitives";return false;}
  const auto built=Clock::now();
  rtMeshMs=std::chrono::duration<double,std::milli>(built-start).count();
  if(mesh.faces.size()*16ull>props.properties.limits.maxStorageBufferRange) {
    error="BVH face metadata exceeds the GPU storage buffer range";return false;
  }
  rtTriangles=mesh.totalFaces*2;
  const double before=queryDeviceLocalUsedMB();
  rtPeak=0;
  if(!uploadStorageBuffer(mesh.faces.data(),mesh.faces.size()*16,faceData,error)) return false;
  if (!buildStructures(acceleration,limits,before,error,[&](auto build,auto lastAddress,auto& instances) {
    // Encode the base in units of four faces to fit the 24-bit custom index.
    // At most three opaque faces spill to the slower candidate range.
    const uint32_t opaqueEnd=mesh.opaqueFaces&~3u;
    // Build spatially ordered batches. Only one batch's inputs and scratch are live.
    size_t groupIndex=0,instanceCount=0;
    for(auto& g:mesh.groups) instanceCount+=g.positions.size();
    instances.reserve(instanceCount+mesh.uniqueEnd/262144+2);
    for(uint32_t first=0;first<mesh.uniqueEnd || groupIndex<mesh.groups.size();) {
      const RtRepeat* repeat=nullptr;
      if(first>=mesh.uniqueEnd) {
        repeat=&mesh.groups[groupIndex++];
        first=repeat->first;
      }
      const bool opaque=first<opaqueEnd;
      const uint32_t end=repeat ? first+repeat->count : opaque ? opaqueEnd : mesh.uniqueEnd;
      uint32_t n=std::min({end-first,262144u,uint32_t(std::min<uint64_t>(limits.maxPrimitiveCount/2,262144))});
      if(n<end-first) n&=~3u;
      if(!n || instances.size()>=limits.maxInstanceCount) {error="BVH exceeds device limits";return false;}
      Work w{*this};
      VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
      expandRtBatch(mesh,rtBlocks,rtQuads,first,n);
      auto* indices=mesh.indices.data();
      if(!uploadDeviceBuffer(mesh.vertices.data(),VkDeviceSize(n)*48,rtInput,rtStage,VK_ACCESS_2_SHADER_READ_BIT,w.vertices,error) ||
         !uploadDeviceBuffer(indices,VkDeviceSize(n)*24,rtInput,rtStage,VK_ACCESS_2_SHADER_READ_BIT,w.indices,error)) return false;
      g.geometryType=VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      g.flags=opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
      auto& t=g.geometry.triangles;
      t={VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
      t.vertexFormat=VK_FORMAT_R32G32B32_SFLOAT;
      t.vertexData.deviceAddress=address(w.vertices);
      t.vertexStride=12; t.maxVertex=n*4-1;
      t.indexType=VK_INDEX_TYPE_UINT32; t.indexData.deviceAddress=address(w.indices);
      if(!build(g,n*2,w,false)) return false;
      VkAccelerationStructureInstanceKHR inst{};
      inst.transform.matrix[0][0]=inst.transform.matrix[1][1]=inst.transform.matrix[2][2]=1.f;
      inst.instanceCustomIndex=first>>2; inst.mask=255;
      inst.accelerationStructureReference=lastAddress();
      if(repeat) {
        if (instances.size()+repeat->positions.size()>limits.maxInstanceCount) {
          error="BVH exceeds Vulkan instance limit";return false;
        }
        for(const auto& point:repeat->positions) {
          for(int i=0;i<3;++i) inst.transform.matrix[i][3]=float(point[i]);
          instances.push_back(inst);
        }
      } else instances.push_back(inst);
      first+=n;
    }
    return true;
  })) return false;
  VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  as.accelerationStructureCount=1;
  as.pAccelerationStructures=&acceleration.back().handle;
  VkDescriptorBufferInfo faces{faceData.buffer,0,faceData.size};
  VkWriteDescriptorSet writes[2]{};
  for(uint32_t i=0;i<2;++i) {
    writes[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet=descSet; writes[i].dstBinding=18+i; writes[i].descriptorCount=1;
  }
  writes[0].pNext=&as; writes[0].descriptorType=VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
  writes[1].pBufferInfo=&faces; writes[1].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  vkUpdateDescriptorSets(device,2,writes,0,nullptr);
  rtResident=queryDeviceLocalUsedMB()-before;
  rtBuildMs=std::chrono::duration<double,std::milli>(Clock::now()-built).count();
  rtWorld.clearCpuData();
  std::vector<BlockRenderInfo>().swap(rtBlocks);
  std::vector<BakedQuadGpu>().swap(rtQuads);
  return true;
}
