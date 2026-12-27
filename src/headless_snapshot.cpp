#include <bit>
#include "headless_snapshot.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef TUFF_NO_OIDN
#include <OpenImageDenoise/oidn.h>
#endif

#include <vulkan/vulkan.h>
#include <vma/vk_mem_alloc.h>

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <unordered_map>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>

namespace tuff::vkc {
namespace {

#include "path_lights.inl"
#include "rt_instances.inl"
#include "rt_mesh.inl"

struct SnapshotPushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t maxSteps;
  uint32_t flags; // bit 0: sunShadow, bit 1: hasBrickLights, bit 2: volumetricTrans
  uint32_t width;
  uint32_t height;
  uint32_t ssaa; // 1, 2 (2x2), or 4 (4x4)
  uint32_t pad0;
};
static_assert(sizeof(SnapshotPushConstants) == 48, "SnapshotPushConstants must be 48 bytes");

struct EntitySeedPC {
  uint32_t width;
  uint32_t bandRows;
};
static_assert(sizeof(EntitySeedPC) == 8, "EntitySeedPC must be 8 bytes");

struct EntityDrawPC {
  float originToCam[3];
  uint32_t width;
  float bandScaleY;
  float bandBiasY;
  uint32_t bandRows;
  uint32_t flags;
};
static_assert(sizeof(EntityDrawPC) == 32, "EntityDrawPC must be 32 bytes");

struct AllocatedBuffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  VmaAllocationInfo info{};
  VkDeviceSize size = 0;
};

struct AllocatedImage {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
};

std::string vkResultStr(VkResult r) {
  if (r == VK_ERROR_DEVICE_LOST) return "VK_ERROR_DEVICE_LOST (-4)";
  return "VkResult(" + std::to_string(static_cast<int>(r)) + ")";
}

bool readSpirvWords(const std::filesystem::path& path, std::vector<uint32_t>& outWords, std::string& error) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    error = "Failed to open SPIR-V shader: " + path.string();
    return false;
  }
  const std::streamsize sz = ifs.tellg();
  if (sz <= 0 || (sz % 4) != 0) {
    error = "Invalid SPIR-V shader size: " + path.string();
    return false;
  }
  outWords.resize(static_cast<size_t>(sz) / 4);
  ifs.seekg(0, std::ios::beg);
  if (!ifs.read(reinterpret_cast<char*>(outWords.data()), sz)) {
    error = "Failed to read SPIR-V shader: " + path.string();
    return false;
  }
  return true;
}

std::filesystem::path resolveExeDir() {
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    return std::filesystem::current_path();
  }
  return std::filesystem::path(buf).parent_path();
}

#ifndef TUFF_NO_OIDN
#include "neural_filter.inl"
#endif

std::filesystem::path resolveSnapshotShaderPath(const std::filesystem::path& shaderDir) {
  constexpr const char* kName = "raymarch_parallel.comp.spv";
  std::error_code ec;
  if (!shaderDir.empty()) {
    const auto p = shaderDir / kName;
    if (std::filesystem::exists(p, ec)) {
      return p;
    }
  }
  const auto exeDir = resolveExeDir();
  for (const auto& cand : {exeDir / "shaders" / kName,
                            exeDir / kName,
                            std::filesystem::current_path() / "shaders" / kName}) {
    if (std::filesystem::exists(cand, ec)) {
      return cand;
    }
  }
  return shaderDir.empty() ? (exeDir / "shaders" / kName) : (shaderDir / kName);
}

void cmdBufferBarrier(VkCommandBuffer cmd,
                      VkBuffer buffer,
                      VkPipelineStageFlags2 srcStage,
                      VkAccessFlags2 srcAccess,
                      VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess,
                      VkDeviceSize size = VK_WHOLE_SIZE) {
  VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.buffer = buffer;
  b.offset = 0;
  b.size = size;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.bufferMemoryBarrierCount = 1;
  dep.pBufferMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void cmdImageBarrier(VkCommandBuffer cmd,
                     VkImage image,
                     VkImageLayout oldLayout,
                     VkImageLayout newLayout,
                     VkPipelineStageFlags2 srcStage,
                     VkAccessFlags2 srcAccess,
                     VkPipelineStageFlags2 dstStage,
                     VkAccessFlags2 dstAccess,
                     uint32_t mipLevels,
                     uint32_t layers, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.oldLayout = oldLayout;
  b.newLayout = newLayout;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange.aspectMask = aspect;
  b.subresourceRange.baseMipLevel = 0;
  b.subresourceRange.levelCount = mipLevels;
  b.subresourceRange.baseArrayLayer = 0;
  b.subresourceRange.layerCount = layers;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = 1;
  dep.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void extractFrustumPlanes(const glm::mat4& vp, float outPlanes[6][4]) {
  auto row = [&](int r) -> glm::vec4 {
    return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]);
  };
  const glm::vec4 r0 = row(0);
  const glm::vec4 r1 = row(1);
  const glm::vec4 r2 = row(2);
  const glm::vec4 r3 = row(3);

  const glm::vec4 raw[6] = {
      r3 + r0,
      r3 - r0,
      r3 + r1,
      r3 - r1,
      r2,
      r3 - r2,
  };

  for (int i = 0; i < 6; ++i) {
    const float len = glm::length(glm::vec3(raw[i]));
    const glm::vec4 n = (len > 1e-8f) ? (raw[i] / len) : raw[i];
    outPlanes[i][0] = n.x;
    outPlanes[i][1] = n.y;
    outPlanes[i][2] = n.z;
    outPlanes[i][3] = n.w;
  }
}

void computeSkyAndFogColors(float timeOfDay,
                            glm::vec3& outSunDir,
                            glm::vec3& outHorizonFog,
                            glm::vec3& outZenith) {
  constexpr float kTwoPi = 6.2831853071795864769f;
  const float angle = timeOfDay * kTwoPi;
  outSunDir = glm::normalize(glm::vec3(std::cos(angle), std::sin(angle), -0.25f));

  const float sunY = outSunDir.y;
  const float dayFactor = std::clamp((sunY + 0.10f) / 0.32f, 0.0f, 1.0f);
  const float twilight = std::clamp(1.0f - std::abs(sunY) / 0.22f, 0.0f, 1.0f);

  const glm::vec3 dayZenith(0.47f, 0.66f, 1.00f);
  const glm::vec3 nightZenith(0.015f, 0.022f, 0.060f);
  const glm::vec3 dayHorizon(0.75f, 0.85f, 1.00f);
  const glm::vec3 nightHorizon(0.030f, 0.042f, 0.090f);
  const glm::vec3 sunsetHorizon(0.96f, 0.48f, 0.24f);

  outZenith = glm::mix(nightZenith, dayZenith, dayFactor);
  outHorizonFog = glm::mix(nightHorizon, dayHorizon, dayFactor);
  outHorizonFog = glm::mix(outHorizonFog, sunsetHorizon, twilight * twilight * 0.55f);
}

// Only these resources depend on the set of known live models. A refresh
// keeps the device, frame attachments, descriptors, pipelines and voxels.
struct BlockAssets {
  AllocatedImage blockTexImage;
  VkSampler blockTexSampler = VK_NULL_HANDLE;
  AllocatedImage lightmapImage;
  VkSampler lightmapSampler = VK_NULL_HANDLE;

  AllocatedBuffer blockInfoBuffer;
  AllocatedBuffer raymarchBoxBuffer;
};
struct EntityAssets {
  AllocatedBuffer entityVertexBuffer;
  AllocatedBuffer entityIndexBuffer;
  AllocatedBuffer entityInstanceBuffer;
  AllocatedBuffer entityIndirectBuffer;
  AllocatedImage entityTexImage;
  VkSampler entityTexSampler = VK_NULL_HANDLE;
};

struct HeadlessCtx : BlockAssets, EntityAssets {
  uint32_t liveWidth=0, liveRows=0;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  float timestampPeriodNs = 1.0f;
  uint64_t timestampMask = ~uint64_t(0);
  bool profileStages = false, shaderClock = false, executableStats = false;
  AllocatedBuffer profileBuffer;
  VkPipeline detailDda[3]{}; // single, multisample and counter variants, built on demand
  VkPipeline profilePipeline = VK_NULL_HANDLE, singlePipeline = VK_NULL_HANDLE;
  VkPipeline rayProbes[2]{};
  VkPipeline bouncePipeline = VK_NULL_HANDLE, denoisePipeline = VK_NULL_HANDLE;
  bool hasSceneFluids = false, supportsPaths = false;
  BuiltEmissiveGrid lights;
  BuiltCoarseGrid coarse;
  std::array<AllocatedBuffer,6> pathBuffers{};
  float lightInfo[4]{};
  uint32_t pathCapacity = 0;
  std::filesystem::path bounceShader;
  VmaAllocator allocator = VK_NULL_HANDLE;

  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkQueryPool queryPool = VK_NULL_HANDLE;

  AllocatedBuffer raymarchGridBuffer;
  AllocatedBuffer raymarchMaskBuffer;
  AllocatedBuffer raymarchVoxelBuffer;
  AllocatedBuffer raymarchLightBuffer;
  AllocatedBuffer uniformBuffer;
  AllocatedBuffer outPixelBuffer;
#ifndef TUFF_NO_OIDN
  NeuralFilter neural;
  AllocatedBuffer oidnBuffer;
#endif
  AllocatedBuffer readbackBuffer;

  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSet = VK_NULL_HANDLE;

  // Instanced Entity Graphics Pass resources (allocated only when entities exist in DDA mode)
  AllocatedImage entityColorMsaa;
  AllocatedImage entityDepthMsaa;
  AllocatedImage entityResolveImg;
  VkDescriptorSetLayout entitySeedSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entitySeedPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entitySeedPipeline = VK_NULL_HANDLE;
  VkDescriptorSetLayout entityDrawSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entityDrawPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entityDrawPipeline = VK_NULL_HANDLE;
  VkDescriptorPool entityDescPool = VK_NULL_HANDLE;
  VkDescriptorSet entitySeedSet = VK_NULL_HANDLE;
  VkDescriptorSet entityDrawSet = VK_NULL_HANDLE;
  AllocatedBuffer entityDepthBuffer;
  EntityRenderScene details;
  uint32_t rasterSamples = 1;
  std::vector<uint8_t> straightRgba;
  bool hasMultiDrawIndirect = false;
  bool liveInstances = false;
  uint32_t maxDraws = 1;

  #include "rt_acceleration.inl"

  void destroyBuf(AllocatedBuffer& b) {
    if (b.buffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
      vmaDestroyBuffer(allocator, b.buffer, b.allocation);
    }
    b = {};
  }
  void destroyImg(AllocatedImage& img) {
    if (img.view != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
      vkDestroyImageView(device, img.view, nullptr);
    }
    if (img.image != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
      vmaDestroyImage(allocator, img.image, img.allocation);
    }
    img = {};
  }

  void releaseAssets(BlockAssets& a) {
    if (a.blockTexSampler) vkDestroySampler(device,a.blockTexSampler,nullptr);
    if (a.lightmapSampler) vkDestroySampler(device,a.lightmapSampler,nullptr);
    destroyImg(a.blockTexImage);
    destroyImg(a.lightmapImage);
    destroyBuf(a.blockInfoBuffer);
    destroyBuf(a.raymarchBoxBuffer);
  }
  void releaseAssets(EntityAssets& a) {
    if (a.entityTexSampler) vkDestroySampler(device,a.entityTexSampler,nullptr);
    destroyImg(a.entityTexImage);
    destroyBuf(a.entityVertexBuffer);
    destroyBuf(a.entityIndexBuffer);
    destroyBuf(a.entityInstanceBuffer);
    destroyBuf(a.entityIndirectBuffer);
  }

  ~HeadlessCtx() {
    if (device != VK_NULL_HANDLE) {
      vkDeviceWaitIdle(device);
    }
    if (device != VK_NULL_HANDLE) {
      if (entityDescPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, entityDescPool, nullptr);
      if (entityDrawPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entityDrawPipeline, nullptr);
      if (entityDrawPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entityDrawPipelineLayout, nullptr);
      if (entityDrawSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entityDrawSetLayout, nullptr);
      if (entitySeedPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entitySeedPipeline, nullptr);
      if (entitySeedPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entitySeedPipelineLayout, nullptr);
      if (entitySeedSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entitySeedSetLayout, nullptr);
      if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
      for (auto handle : detailDda) if (handle) vkDestroyPipeline(device,handle,nullptr);
      if (singlePipeline) vkDestroyPipeline(device,singlePipeline,nullptr);
      if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
      if (profilePipeline) vkDestroyPipeline(device, profilePipeline, nullptr);
      if (denoisePipeline) vkDestroyPipeline(device, denoisePipeline, nullptr);
      for (auto p : rayProbes) if (p) vkDestroyPipeline(device,p,nullptr);
      releaseAcceleration();
      if(rtPipeline) vkDestroyPipeline(device,rtPipeline,nullptr);
      if (bouncePipeline) vkDestroyPipeline(device, bouncePipeline, nullptr);
      if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
      if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
      if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
      if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
      if (cmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmdPool, nullptr);
    }

    releaseAssets(static_cast<BlockAssets&>(*this));
    releaseAssets(static_cast<EntityAssets&>(*this));
    destroyImg(entityResolveImg);
    destroyImg(entityDepthMsaa);
    destroyImg(entityColorMsaa);
    destroyBuf(entityDepthBuffer);
#ifndef TUFF_NO_OIDN
    destroyBuf(oidnBuffer);
#endif
    destroyBuf(readbackBuffer);
    for (auto& buf : pathBuffers) destroyBuf(buf);
    destroyBuf(profileBuffer);
    destroyBuf(outPixelBuffer);
    destroyBuf(uniformBuffer);
    destroyBuf(raymarchLightBuffer);
    destroyBuf(raymarchVoxelBuffer);
    destroyBuf(raymarchMaskBuffer);
    destroyBuf(raymarchGridBuffer);

    if (allocator != VK_NULL_HANDLE) {
      vmaDestroyAllocator(allocator);
    }
    if (device != VK_NULL_HANDLE) {
      vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE) {
      vkDestroyInstance(instance, nullptr);
    }
  }

  bool createBuffer(VkDeviceSize size,
                    VkBufferUsageFlags usage,
                    VmaMemoryUsage memUsage,
                    VmaAllocationCreateFlags flags,
                    AllocatedBuffer& out,
                    std::string& error) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = memUsage;
    aci.flags = flags;

    const VkResult res = vmaCreateBuffer(allocator, &bci, &aci, &out.buffer, &out.allocation, &out.info);
    if (res != VK_SUCCESS) {
      error = "vmaCreateBuffer failed (" + std::to_string(size) + " bytes): " + vkResultStr(res);
      return false;
    }
    out.size = size;
    return true;
  }

  bool beginCmd(std::string& error) {
    VkResult res = vkResetCommandPool(device, cmdPool, 0);
    if (res != VK_SUCCESS) {
      error = "vkResetCommandPool failed: " + vkResultStr(res);
      return false;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = vkBeginCommandBuffer(cmd, &bi);
    if (res != VK_SUCCESS) {
      error = "vkBeginCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool submitAndWait(std::string& error) {
    VkResult res = vkEndCommandBuffer(cmd);
    if (res != VK_SUCCESS) {
      error = "vkEndCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    res = vkResetFences(device, 1, &fence);
    if (res != VK_SUCCESS) {
      error = "vkResetFences failed: " + vkResultStr(res);
      return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    res = vkQueueSubmit(queue, 1, &si, fence);
    if (res != VK_SUCCESS) {
      error = "vkQueueSubmit failed: " + vkResultStr(res);
      return false;
    }
    // A timeout is not a failed job. Never reset the command pool or free
    // staging resources while this submission is still in flight.
    do {
      res = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    } while (res == VK_TIMEOUT);
    if (res != VK_SUCCESS) {
      error = "vkWaitForFences failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadDeviceBuffer(const void* data,
                          VkDeviceSize byteSize,
                          VkBufferUsageFlags usage,
                          VkPipelineStageFlags2 dstStage,
                          VkAccessFlags2 dstAccess,
                          AllocatedBuffer& outBuf,
                          std::string& error) {
    const VkDeviceSize allocBytes = std::max<VkDeviceSize>(byteSize, 64ull);
    if (!createBuffer(allocBytes,
                      usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, outBuf, error)) {
      return false;
    }
    constexpr VkDeviceSize kMaxChunkBytes = 64ull * 1024ull * 1024ull;
    const VkDeviceSize stageBytes = std::min<VkDeviceSize>(allocBytes, kMaxChunkBytes);
    AllocatedBuffer staging{};
    if (!createBuffer(stageBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    const uint8_t* srcBytes = static_cast<const uint8_t*>(data);
    bool ok = true;
    for (VkDeviceSize offset = 0; offset < allocBytes; offset += stageBytes) {
      const VkDeviceSize chunkBytes = std::min<VkDeviceSize>(stageBytes, allocBytes - offset);
      if (srcBytes != nullptr && offset < byteSize) {
        const VkDeviceSize copyLen = std::min<VkDeviceSize>(chunkBytes, byteSize - offset);
        std::memcpy(staging.info.pMappedData, srcBytes + offset, static_cast<size_t>(copyLen));
        if (copyLen < chunkBytes) {
          std::memset(static_cast<uint8_t*>(staging.info.pMappedData) + copyLen, 0,
                      static_cast<size_t>(chunkBytes - copyLen));
        }
      } else {
        std::memset(staging.info.pMappedData, 0, static_cast<size_t>(chunkBytes));
      }
      vmaFlushAllocation(allocator, staging.allocation, 0, chunkBytes);

      if (!beginCmd(error)) {
        ok = false;
        break;
      }
      const VkBufferCopy cpy{0, offset, chunkBytes};
      vkCmdCopyBuffer(cmd, staging.buffer, outBuf.buffer, 1, &cpy);
      if (offset + chunkBytes >= allocBytes) {
        cmdBufferBarrier(cmd, outBuf.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         dstStage, dstAccess);
      }
      if (!submitAndWait(error)) {
        ok = false;
        break;
      }
    }
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    return ok;
  }

  bool uploadStorageBuffer(const void* data, VkDeviceSize byteSize, AllocatedBuffer& outBuf, std::string& error) {
    return uploadDeviceBuffer(data, byteSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                              outBuf, error);
  }

#ifndef TUFF_NO_OIDN
  // The DDA profiler and OIDN run in mutually exclusive modes.
  void bindScratch(const AllocatedBuffer& b) {
    VkDescriptorBufferInfo info{b.buffer,0,b.size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=descSet;
    write.dstBinding=11;
    write.descriptorCount=1;
    write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo=&info;
    vkUpdateDescriptorSets(device,1,&write,0,nullptr);
  }
#endif

  bool preparePathBuffers(std::string& error) {
    if (!supportsPaths || !pathCapacity) {
      error = "Path tracing requires 15 compute storage buffer bindings.";
      return false;
    }
    if (pathBuffers[0].buffer) return true;
    lightInfo[0] = float(lights.lights.size());
    lightInfo[1] = lights.totalGlobalPower;
    lightInfo[2] = std::max(1.f, float(lights.rawFoundCount)/std::max(1.f,lightInfo[0]));
    auto upload = [&](size_t slot, const auto& data) {
      return uploadStorageBuffer(data.data(),data.size()*sizeof(data[0]),pathBuffers[slot],error);
    };
    if (!createBuffer(VkDeviceSize(pathCapacity)*32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, pathBuffers[0], error) ||
        !upload(1,lights.lights) || !upload(2,lights.cells) || !upload(3,lights.aliasTable) ||
        !upload(4,lights.macroNeighborPrefix) || !upload(5,coarse.masks)) {
      for (auto& b : pathBuffers) {
        if (b.buffer) vmaDestroyBuffer(allocator,b.buffer,b.allocation);
        b = {};
      }
      return false;
    }
    for (uint32_t i=0; i<pathBuffers.size(); ++i) {
      const auto& b = pathBuffers[i];
      VkDescriptorBufferInfo info{b.buffer,0,b.size};
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = descSet;
      w.dstBinding = 12+i;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      w.pBufferInfo = &info;
      vkUpdateDescriptorSets(device,1,&w,0,nullptr);
    }
    auto freeData = [](auto& data) { data.clear(); data.shrink_to_fit(); };
    freeData(lights.lights);
    freeData(lights.cells);
    freeData(lights.aliasTable);
    freeData(lights.macroNeighborPrefix);
    freeData(coarse.masks);
    return true;
  }

  bool initComputeDevice(std::string& outGpuName, std::string& error, bool graphics) {
    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "TuffMC Headless Snapshot";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "TuffVK";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_3;

    std::vector<const char*> layers;
    bool wantValidation = false;
#if !defined(NDEBUG)
    wantValidation = true;
#endif
    {
      char envBuf[8]{};
      const DWORD envLen = GetEnvironmentVariableA("TUFF_VK_VALIDATION", envBuf, static_cast<DWORD>(sizeof(envBuf)));
      if (envLen == 1 && envBuf[0] == '1') {
        wantValidation = true;
      }
    }
    if (wantValidation) {
      uint32_t layerCount = 0;
      vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
      std::vector<VkLayerProperties> avail(layerCount);
      vkEnumerateInstanceLayerProperties(&layerCount, avail.data());
      for (const auto& lp : avail) {
        if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
          layers.push_back("VK_LAYER_KHRONOS_validation");
          break;
        }
      }
    }

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = 0;
    ici.ppEnabledExtensionNames = nullptr;
    ici.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    VkResult res = vkCreateInstance(&ici, nullptr, &instance);
    if (res != VK_SUCCESS) {
      error = "vkCreateInstance(headless) failed: " + vkResultStr(res);
      return false;
    }

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance, &devCount, nullptr);
    if (devCount == 0) {
      error = "No Vulkan physical devices found.";
      return false;
    }
    std::vector<VkPhysicalDevice> devices(devCount);
    vkEnumeratePhysicalDevices(instance, &devCount, devices.data());

    struct Candidate {
      VkPhysicalDevice pd = VK_NULL_HANDLE;
      uint32_t validBits = 0;
      uint32_t qFamily = 0;
      int64_t score = -1;
      bool hasAniso = false;
      float maxAniso = 1.0f;
      VkPhysicalDeviceProperties props{};
    } best{};

    for (VkPhysicalDevice pd : devices) {
      VkPhysicalDeviceProperties props{};
      vkGetPhysicalDeviceProperties(pd, &props);
      if (props.apiVersion < VK_API_VERSION_1_3) {
        continue;
      }

      VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
      VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      f2.pNext = &f13;
      vkGetPhysicalDeviceFeatures2(pd, &f2);
      if (!f13.synchronization2 ||
          (graphics && (!f13.dynamicRendering || !f13.shaderDemoteToHelperInvocation))) {
        continue;
      }

      uint32_t qfCount = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
      std::vector<VkQueueFamilyProperties> qfs(qfCount);
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());

      bool foundQueue = false;
      uint32_t chosenQf = 0;
      for (uint32_t i = 0; i < qfCount; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0 && qfs[i].timestampValidBits > 0 &&
            (!graphics || (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))) {
          chosenQf = i;
          foundQueue = true;
          break;
        }
      }
      if (!foundQueue) {
        continue;
      }

      VkPhysicalDeviceMemoryProperties memProps{};
      vkGetPhysicalDeviceMemoryProperties(pd, &memProps);
      uint64_t vramBytes = 0;
      for (uint32_t h = 0; h < memProps.memoryHeapCount; ++h) {
        if ((memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
          vramBytes += memProps.memoryHeaps[h].size;
        }
      }

      int64_t score = static_cast<int64_t>(vramBytes >> 20);
      if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        score += 1'000'000;
      } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        score += 10'000;
      }

      if (score > best.score) {
        best.pd = pd;
        best.qFamily = chosenQf;
        best.validBits = qfs[chosenQf].timestampValidBits;
        best.score = score;
        best.hasAniso = (f2.features.samplerAnisotropy == VK_TRUE);
        best.maxAniso = best.hasAniso ? std::min(16.0f, props.limits.maxSamplerAnisotropy) : 1.0f;
        best.props = props;
      }
    }

    if (best.pd == VK_NULL_HANDLE) {
      error = graphics ? "Vulkan 1.3 graphics and compute with dynamic rendering and shader demote required."
                       : "No Vulkan 1.3 compute-capable physical device found.";
      return false;
    }

    supportsPaths = best.props.limits.maxPerStageDescriptorStorageBuffers >= 15 &&
                    best.props.limits.maxDescriptorSetStorageBuffers >= 15;
    physicalDevice = best.pd;
    queueFamily = best.qFamily;
    timestampPeriodNs = best.props.limits.timestampPeriod;
    timestampMask = ~uint64_t(0) >> (64u - best.validBits);
    outGpuName = best.props.deviceName;

    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enable13.synchronization2 = VK_TRUE;
    enable13.dynamicRendering = graphics;
    // Vulkan 1.3 glslc emits OpDemoteToHelperInvocation for alpha discard.
    enable13.shaderDemoteToHelperInvocation = graphics;
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physicalDevice, &supported);
    hasMultiDrawIndirect = graphics && supported.multiDrawIndirect && supported.drawIndirectFirstInstance;
    maxDraws = std::max(1u, best.props.limits.maxDrawIndirectCount);

    VkPhysicalDeviceFeatures enable10{};
    enable10.multiDrawIndirect = hasMultiDrawIndirect;
    enable10.drawIndirectFirstInstance = hasMultiDrawIndirect;
    enable10.samplerAnisotropy = best.hasAniso ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFeatures2 featChain{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    featChain.features = enable10;
    featChain.pNext = &enable13;

    const float queuePrio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queuePrio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &featChain;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    const char* clockName = VK_KHR_SHADER_CLOCK_EXTENSION_NAME;
    const char* statName = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
    const char* enabledNames[5]{};
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR execFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    VkPhysicalDeviceShaderClockFeaturesKHR clocks{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR};
    if (profileStages) {
      uint32_t count = 0;
      vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr);
      std::vector<VkExtensionProperties> extensions(count);
      if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, extensions.data()) != VK_SUCCESS)
        extensions.clear();
      auto available = [&](const char* name) {
        return std::any_of(extensions.begin(), extensions.end(), [&](const auto& e) {
          return std::strcmp(e.extensionName,name) == 0;
        });
      };
      if (available(clockName)) {
        VkPhysicalDeviceFeatures2 supportedClocks{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        supportedClocks.pNext = &clocks;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &supportedClocks);
        if (clocks.shaderSubgroupClock) {
          shaderClock = true;
          clocks.shaderDeviceClock = VK_FALSE;
          enable13.pNext = &clocks;
          enabledNames[dci.enabledExtensionCount++] = clockName;
        }
      }
      // Collect driver compilation statistics only in a separate diagnostic run.
      char flag[2]{};
      if (GetEnvironmentVariableA("TUFF_DDA_STATS",flag,sizeof(flag))==1 && flag[0]=='1' && available(statName)) {
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features.pNext = &execFeatures;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &features);
        if (execFeatures.pipelineExecutableInfo) {
          executableStats = true;
          execFeatures.pNext = enable13.pNext;
          enable13.pNext = &execFeatures;
          enabledNames[dci.enabledExtensionCount++] = statName;
        }
      }
      dci.ppEnabledExtensionNames = enabledNames;
    }

    VkPhysicalDeviceBufferDeviceAddressFeatures bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accel{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    const char* rtNames[]={VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,VK_KHR_RAY_QUERY_EXTENSION_NAME,
                           VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
    uint32_t extCount=0;
    vkEnumerateDeviceExtensionProperties(physicalDevice,nullptr,&extCount,nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    bool available=vkEnumerateDeviceExtensionProperties(physicalDevice,nullptr,&extCount,exts.data())==VK_SUCCESS;
    for (const char* ext : rtNames)
      available &= std::any_of(exts.begin(),exts.end(),[&](const auto& e){return std::strcmp(e.extensionName,ext)==0;});
    if (available && supportsPaths && best.props.limits.maxPerStageDescriptorStorageBuffers>=16 &&
        best.props.limits.maxDescriptorSetStorageBuffers>=16) {
      VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      f.pNext=&bda; bda.pNext=&accel; accel.pNext=&query;
      vkGetPhysicalDeviceFeatures2(physicalDevice,&f);
      if (bda.bufferDeviceAddress && accel.accelerationStructure && query.rayQuery) {
        bda={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
        accel={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        bda.bufferDeviceAddress=accel.accelerationStructure=VK_TRUE;
        bda.pNext=&accel; accel.pNext=&query;
        query.pNext=enable13.pNext; enable13.pNext=&bda;
        for (auto ext : rtNames) enabledNames[dci.enabledExtensionCount++]=ext;
        dci.ppEnabledExtensionNames=enabledNames;
        supportsRayQuery=true;
      }
    }
    res = vkCreateDevice(physicalDevice, &dci, nullptr, &device);
    if (res!=VK_SUCCESS && supportsRayQuery) {
      supportsRayQuery=false;
      enable13.pNext=query.pNext;
      dci.enabledExtensionCount-=3;
      res=vkCreateDevice(physicalDevice,&dci,nullptr,&device);
    }
    if (res != VK_SUCCESS) {
      error = "vkCreateDevice(headless) failed: " + vkResultStr(res);
      return false;
    }
    vkGetDeviceQueue(device, queueFamily, 0, &queue);

    VmaAllocatorCreateInfo vmaCi{};
    vmaCi.vulkanApiVersion = VK_API_VERSION_1_3;
    vmaCi.physicalDevice = physicalDevice;
    if (supportsRayQuery) vmaCi.flags|=VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    vmaCi.device = device;
    vmaCi.instance = instance;
    res = vmaCreateAllocator(&vmaCi, &allocator);
    if (res != VK_SUCCESS) {
      error = "vmaCreateAllocator(headless) failed: " + vkResultStr(res);
      return false;
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    res = vkCreateCommandPool(device, &cpci, nullptr, &cmdPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateCommandPool failed: " + vkResultStr(res);
      return false;
    }

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    res = vkAllocateCommandBuffers(device, &cbai, &cmd);
    if (res != VK_SUCCESS) {
      error = "vkAllocateCommandBuffers failed: " + vkResultStr(res);
      return false;
    }

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    res = vkCreateFence(device, &fci, nullptr, &fence);
    if (res != VK_SUCCESS) {
      error = "vkCreateFence failed: " + vkResultStr(res);
      return false;
    }

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = profileStages ? 3 : 2;
    res = vkCreateQueryPool(device, &qpci, nullptr, &queryPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateQueryPool failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadTextures(const AssetPack& assets,
                      const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
                      std::string& error) {
    const auto& atlas = assets.blockTextures;
    const uint32_t texW = std::max(1u, atlas.width);
    const uint32_t texH = std::max(1u, atlas.height);
    const uint32_t mipLevels = std::max(1u, std::min<uint32_t>(atlas.mipLevels, static_cast<uint32_t>(atlas.mips.size())));
    const uint32_t layerCount = std::max(1u, atlas.layerCount);

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {texW, texH, 1};
    ici.mipLevels = mipLevels;
    ici.arrayLayers = layerCount;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo iaci{};
    iaci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult res = vmaCreateImage(allocator, &ici, &iaci, &blockTexImage.image, &blockTexImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = blockTexImage.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel = 0;
    ivci.subresourceRange.levelCount = mipLevels;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount = layerCount;
    res = vkCreateImageView(device, &ivci, nullptr, &blockTexImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageCreateInfo lici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    lici.imageType = VK_IMAGE_TYPE_2D;
    lici.format = VK_FORMAT_R8G8B8A8_UNORM;
    lici.extent = {16, 16, 1};
    lici.mipLevels = 1;
    lici.arrayLayers = 1;
    lici.samples = VK_SAMPLE_COUNT_1_BIT;
    lici.tiling = VK_IMAGE_TILING_OPTIMAL;
    lici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    lici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    res = vmaCreateImage(allocator, &lici, &iaci, &lightmapImage.image, &lightmapImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo livci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    livci.image = lightmapImage.image;
    livci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    livci.format = VK_FORMAT_R8G8B8A8_UNORM;
    livci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    livci.subresourceRange.levelCount = 1;
    livci.subresourceRange.layerCount = 1;
    res = vkCreateImageView(device, &livci, nullptr, &lightmapImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<VkDeviceSize> mipOffsets(mipLevels, 0);
    VkDeviceSize totalAtlasBytes = 0;
    for (uint32_t m = 0; m < mipLevels; ++m) {
      mipOffsets[m] = totalAtlasBytes;
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      totalAtlasBytes += VkDeviceSize(mw) * mh * 4u * layerCount;
    }
    const VkDeviceSize lmBytes = VkDeviceSize(16u * 16u * 4u);

    AllocatedBuffer staging{};
    if (!createBuffer(totalAtlasBytes + lmBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    uint8_t* mapped = static_cast<uint8_t*>(staging.info.pMappedData);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      const size_t expectedBytes = size_t(mw) * mh * 4u * layerCount;
      if (m < atlas.mips.size() && atlas.mips[m].size() >= expectedBytes) {
        std::memcpy(mapped + mipOffsets[m], atlas.mips[m].data(), expectedBytes);
      } else {
        std::memset(mapped + mipOffsets[m], 0xFF, expectedBytes);
      }
    }
    std::memcpy(mapped + totalAtlasBytes, lightmapRgba.data(), static_cast<size_t>(lmBytes));
    vmaFlushAllocation(allocator, staging.allocation, 0, totalAtlasBytes + lmBytes);

    if (!beginCmd(error)) {
      vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
      return false;
    }

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    mipLevels, layerCount);

    std::vector<VkBufferImageCopy> regions(mipLevels);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      regions[m].bufferOffset = mipOffsets[m];
      regions[m].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      regions[m].imageSubresource.mipLevel = m;
      regions[m].imageSubresource.baseArrayLayer = 0;
      regions[m].imageSubresource.layerCount = layerCount;
      regions[m].imageOffset = {0, 0, 0};
      regions[m].imageExtent = {mw, mh, 1};
    }
    vkCmdCopyBufferToImage(cmd, staging.buffer, blockTexImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mipLevels, regions.data());

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    mipLevels, layerCount);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    1, 1);

    VkBufferImageCopy lmCopy{};
    lmCopy.bufferOffset = totalAtlasBytes;
    lmCopy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    lmCopy.imageSubresource.layerCount = 1;
    lmCopy.imageExtent = {16, 16, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, lightmapImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &lmCopy);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    1, 1);

    const bool ok = submitAndWait(error);
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    if (!ok) {
      return false;
    }

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(physicalDevice, &devProps);
    VkPhysicalDeviceFeatures2 availFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &availFeat);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.anisotropyEnable = availFeat.features.samplerAnisotropy;
    sci.maxAnisotropy = availFeat.features.samplerAnisotropy ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy) : 1.0f;
    sci.minLod = 0.0f;
    sci.maxLod = static_cast<float>(mipLevels - 1);
    res = vkCreateSampler(device, &sci, nullptr, &blockTexSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkSamplerCreateInfo lsci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    lsci.magFilter = VK_FILTER_LINEAR;
    lsci.minFilter = VK_FILTER_LINEAR;
    lsci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    lsci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    res = vkCreateSampler(device, &lsci, nullptr, &lightmapSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(lightmap) failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool createComputePipeline(const std::filesystem::path& shaderDir, bool hasFluids, std::string& error,
                             LoadProgress progress) {
    const uint32_t bindingCount = supportsRayQuery ? 20 : supportsPaths ? 18 : profileStages ? 12 : 11;
    const VkDescriptorSetLayoutBinding bindings[] = {
        {20, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {21, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {17, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {18, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {19, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = bindingCount + 2;
    dslci.pBindings = bindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &setLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(SnapshotPushConstants);

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed: " + vkResultStr(res);
      return false;
    }

    const auto shader = resolveSnapshotShaderPath(shaderDir);
    if (!buildComputeShader(shader, hasFluids, pipeline, error)) return false;
    progress.set(LoadProgress::SinglePipeline);
    if (!buildComputeShader(shader.parent_path()/"raymarch_single.comp.spv", hasFluids, singlePipeline, error)) return false;
    if (profileStages && !buildComputeShader(shader.parent_path() / (shaderClock ? "dda_clock.spv" : "dda_counts.spv"),
                                             hasFluids, profilePipeline, error)) return false;
    hasSceneFluids = hasFluids;
    bounceShader = shader.parent_path() / "pathtrace_parallel.comp.spv";
    return bindComputeBuffers(bindingCount,error);
  }

  bool buildComputeShader(const std::filesystem::path& spvPath, bool hasFluids,
                          VkPipeline& result, std::string& error) {
    std::vector<uint32_t> code;
    if (!readSpirvWords(spvPath, code, error)) {
      return false;
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult res = vkCreateShaderModule(device, &smci, nullptr, &mod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule failed: " + vkResultStr(res);
      return false;
    }

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.flags = VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;
    if (executableStats) cpci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    // Strip the complete fluid intersection code at pipeline creation for
    // dry schematics, including scenes with the synthetic water palette slot.
    const VkBool32 fluidEnabled = hasFluids ? VK_TRUE : VK_FALSE;
    const VkSpecializationMapEntry map{0u,0u,sizeof(fluidEnabled)};
    const VkSpecializationInfo specialization{1u,&map,sizeof(fluidEnabled),&fluidEnabled};
    cpci.stage.pSpecializationInfo = &specialization;
    cpci.layout = pipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &result);
    vkDestroyShaderModule(device, mod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines failed: " + vkResultStr(res);
      return false;
    }
    if (executableStats) printShaderStats(result,spvPath,hasFluids);
    return true;
  }

  void printShaderStats(VkPipeline handle, const std::filesystem::path& path, bool fluids) const {
    auto stats = reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(
        vkGetDeviceProcAddr(device,"vkGetPipelineExecutableStatisticsKHR"));
    VkPipelineExecutableInfoKHR info{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
    info.pipeline = handle;
    uint32_t n = 0;
    if (!stats || stats(device,&info,&n,nullptr)!=VK_SUCCESS || !n) return;
    std::vector<VkPipelineExecutableStatisticKHR> data(n);
    for (auto& item : data) item.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
    if (stats(device,&info,&n,data.data())!=VK_SUCCESS) return;
    std::cout << path.filename().string() << " fluids=" << fluids << '\n';
    for (uint32_t i=0; i<n; ++i) {
      const auto& item = data[i];
      std::cout << "  " << item.name << " = ";
      switch (item.format) {
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: std::cout << item.value.b32; break;
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: std::cout << item.value.i64; break;
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: std::cout << item.value.u64; break;
        case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: std::cout << item.value.f64; break;
        default: std::cout << '?';
      }
      std::cout << '\n';
    }
  }

  bool bindComputeBuffers(uint32_t bindingCount, std::string& error) {
    const VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bindingCount - (supportsRayQuery ? 4u : 3u)},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = supportsRayQuery ? 5u : 4u;
    dpci.pPoolSizes = poolSizes;
    VkResult res = vkCreateDescriptorPool(device, &dpci, nullptr, &descPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool failed: " + vkResultStr(res);
      return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    res = vkAllocateDescriptorSets(device, &dsai, &descSet);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed: " + vkResultStr(res);
      return false;
    }

    writeComputeDescriptors();
    return true;
  }

  void writeComputeDescriptors() {
    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo depthInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};

    const VkDescriptorBufferInfo profileInfo{profileBuffer.buffer, 0, profileBuffer.size};
    const VkWriteDescriptorSet writes[] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &gridInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &maskInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &voxelInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &blockInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &boxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 10, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depthInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 11, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &profileInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, profileStages ? 12u : 11u, writes, 0, nullptr);
    if (entityDrawSet) {
      const VkDescriptorImageInfo images[] = {
          {VK_NULL_HANDLE, entityColorMsaa.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
          {VK_NULL_HANDLE, entityDepthMsaa.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
      const VkWriteDescriptorSet detailWrites[] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 20, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[0], nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 21, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[1], nullptr, nullptr}};
      vkUpdateDescriptorSets(device, 2, detailWrites, 0, nullptr);
    }
  }

  // Keep draw order and split even a single template with many instances.
  // Bound both geometry and instance count (not merely the indirect command count).
  uint32_t triangleBudget = 1u << 20;
  uint32_t instanceBudget = 16384;
  void splitEntityBatches(EntityRenderScene& scene) {
    std::vector<EntityDrawBatch> batches;
    uint32_t entityEnd = 0, blockEnd = 0;
    for (size_t i=0; i<scene.batches.size(); ++i) {
      auto batch = scene.batches[i];
      const auto& mesh = scene.templates.at(batch.templateId);
      const auto cap = std::min(instanceBudget,
          std::max(1u, triangleBudget / std::max(1u, mesh.indexCount/3u)));
      while (batch.instanceCount) {
        const auto count = std::min(batch.instanceCount, cap);
        batches.push_back({batch.templateId,batch.firstInstance,count});
        batch.firstInstance += count;
        batch.instanceCount -= count;
      }
      if (i < scene.entityBatchCount) entityEnd = uint32_t(batches.size());
      if (i < scene.entityBatchCount + scene.blockBatchCount) blockEnd = uint32_t(batches.size());
    }
    scene.batches.swap(batches);
    scene.entityBatchCount = entityEnd;
    scene.blockBatchCount = blockEnd - entityEnd;
  }

  bool createEntityResourcesAndPipelines(EntityRenderScene& scene,
                                         uint32_t width,
                                         uint32_t bandCapacityRows,
                                         const std::filesystem::path& shaderDir,
                                         std::string& error) {
    splitEntityBatches(scene);
    // 1. Upload shared vertex, index, instance, and Multi-Draw Indirect command buffers
    std::vector<VkDrawIndexedIndirectCommand> indirectCmds;
    indirectCmds.reserve(scene.batches.size());
    for (const auto& batch : scene.batches) {
      const auto& tpl = scene.templates[batch.templateId];
      VkDrawIndexedIndirectCommand ic{};
      ic.indexCount = tpl.indexCount;
      ic.instanceCount = batch.instanceCount;
      ic.firstIndex = tpl.indexOffset;
      ic.vertexOffset = static_cast<int32_t>(tpl.vertexOffset);
      ic.firstInstance = batch.firstInstance;
      indirectCmds.push_back(ic);
    }

    if (!uploadDeviceBuffer(scene.vertices.data(),
                            VkDeviceSize(scene.vertices.size()) * sizeof(EntityVertex),
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
                            entityVertexBuffer, error) ||
        !uploadDeviceBuffer(scene.indices.data(),
                            VkDeviceSize(scene.indices.size()) * sizeof(uint32_t),
                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT,
                            entityIndexBuffer, error) ||
        !uploadDeviceBuffer(scene.instances.data(),
                            VkDeviceSize(scene.instances.size()) * sizeof(EntityInstanceGpu),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                            entityInstanceBuffer, error) ||
        !uploadDeviceBuffer(indirectCmds.data(),
                            VkDeviceSize(indirectCmds.size()) * sizeof(VkDrawIndexedIndirectCommand),
                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                            entityIndirectBuffer, error)) {
      return false;
    }

    // 2. Upload entity texture array with 5-level alpha-weighted mipmaps + 16x anisotropic trilinear sampler
    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(physicalDevice, &devProps);
    VkPhysicalDeviceFeatures2 availFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &availFeat);

    const VkSampleCountFlags msaaMask =
        devProps.limits.framebufferColorSampleCounts & devProps.limits.framebufferDepthSampleCounts &
        devProps.limits.sampledImageColorSampleCounts & devProps.limits.sampledImageDepthSampleCounts;
    const VkSampleCountFlagBits entityMsaaSamples =
        (msaaMask & VK_SAMPLE_COUNT_4_BIT) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_2_BIT;
    rasterSamples = uint32_t(entityMsaaSamples);
    if (!(msaaMask & entityMsaaSamples)) {
      error = "No multisampled color/depth support for entity rendering.";
      return false;
    }

    const uint32_t texW = std::max(1u, scene.texAtlas.width);
    const uint32_t texH = std::max(1u, scene.texAtlas.height);
    const uint32_t layers = std::max(1u, scene.texAtlas.layerCount);
    uint32_t mipLevels = 1u;
    {
      uint32_t d = std::min(texW, texH);
      while (d > 8u && mipLevels < 5u) {
        d >>= 1u;
        ++mipLevels;
      }
    }
    {
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = VK_FORMAT_R8G8B8A8_UNORM;
      ici.extent = {texW, texH, 1};
      ici.mipLevels = mipLevels;
      ici.arrayLayers = layers;
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VmaAllocationCreateInfo aci{};
      aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VkResult res = vmaCreateImage(allocator, &ici, &aci, &entityTexImage.image, &entityTexImage.allocation, nullptr);
      if (res != VK_SUCCESS) {
        error = "vmaCreateImage(entityTex) failed: " + vkResultStr(res);
        return false;
      }
      VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      ivci.image = entityTexImage.image;
      ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
      ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      ivci.subresourceRange.levelCount = mipLevels;
      ivci.subresourceRange.layerCount = layers;
      res = vkCreateImageView(device, &ivci, nullptr, &entityTexImage.view);
      if (res != VK_SUCCESS) {
        error = "vkCreateImageView(entityTex) failed: " + vkResultStr(res);
        return false;
      }

      // Build alpha-weighted mip chain on CPU (mip 0..mipLevels-1) so distant entities never shimmer or darken!
      std::vector<std::vector<uint8_t>> mipData(mipLevels);
      const size_t mip0Bytes = size_t(texW) * texH * 4u * layers;
      mipData[0].resize(mip0Bytes, 0xFFu);
      if (scene.texAtlas.rgbaLayers.size() >= mip0Bytes) {
        std::memcpy(mipData[0].data(), scene.texAtlas.rgbaLayers.data(), mip0Bytes);
      }
      VkDeviceSize totalBytes = mip0Bytes;
      uint32_t prevW = texW, prevH = texH;
      for (uint32_t m = 1u; m < mipLevels; ++m) {
        const uint32_t mw = std::max(1u, prevW >> 1u);
        const uint32_t mh = std::max(1u, prevH >> 1u);
        mipData[m].resize(size_t(mw) * mh * 4u * layers);
        totalBytes += mipData[m].size();
        for (uint32_t lay = 0u; lay < layers; ++lay) {
          const uint8_t* src = mipData[m - 1u].data() + size_t(lay) * prevW * prevH * 4u;
          uint8_t* dst = mipData[m].data() + size_t(lay) * mw * mh * 4u;
          for (uint32_t y = 0u; y < mh; ++y) {
            for (uint32_t x = 0u; x < mw; ++x) {
              uint32_t sr = 0, sg = 0, sb = 0, sa = 0, wSum = 0;
              for (uint32_t oy = 0u; oy < 2u; ++oy) {
                const uint32_t sy = std::min(prevH - 1u, y * 2u + oy);
                for (uint32_t ox = 0u; ox < 2u; ++ox) {
                  const uint32_t sx = std::min(prevW - 1u, x * 2u + ox);
                  const uint8_t* p = src + (size_t(sy) * prevW + sx) * 4u;
                  const uint32_t a = p[3];
                  const uint32_t w = (a > 0u) ? a : 1u;
                  sr += p[0] * w;
                  sg += p[1] * w;
                  sb += p[2] * w;
                  sa += a;
                  wSum += w;
                }
              }
              uint8_t* dp = dst + (size_t(y) * mw + x) * 4u;
              dp[0] = static_cast<uint8_t>((sr + wSum / 2u) / wSum);
              dp[1] = static_cast<uint8_t>((sg + wSum / 2u) / wSum);
              dp[2] = static_cast<uint8_t>((sb + wSum / 2u) / wSum);
              dp[3] = static_cast<uint8_t>((sa + 2u) / 4u);
            }
          }
        }
        prevW = mw;
        prevH = mh;
      }

      AllocatedBuffer staging{};
      if (!createBuffer(totalBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        staging, error)) {
        return false;
      }
      auto* mapped = static_cast<uint8_t*>(staging.info.pMappedData);
      std::vector<VkBufferImageCopy> copies(mipLevels);
      VkDeviceSize off = 0;
      for (uint32_t m = 0u; m < mipLevels; ++m) {
        const uint32_t mw = std::max(1u, texW >> m);
        const uint32_t mh = std::max(1u, texH >> m);
        std::memcpy(mapped + off, mipData[m].data(), mipData[m].size());
        VkBufferImageCopy cpy{};
        cpy.bufferOffset = off;
        cpy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cpy.imageSubresource.mipLevel = m;
        cpy.imageSubresource.layerCount = layers;
        cpy.imageExtent = {mw, mh, 1};
        copies[m] = cpy;
        off += mipData[m].size();
      }
      vmaFlushAllocation(allocator, staging.allocation, 0, totalBytes);

      if (!beginCmd(error)) {
        vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
        return false;
      }
      cmdImageBarrier(cmd, entityTexImage.image,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      mipLevels, layers);
      vkCmdCopyBufferToImage(cmd, staging.buffer, entityTexImage.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             static_cast<uint32_t>(copies.size()), copies.data());
      cmdImageBarrier(cmd, entityTexImage.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                      mipLevels, layers);
      const bool ok = submitAndWait(error);
      vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
      if (!ok) return false;

      VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sci.magFilter = VK_FILTER_LINEAR;
      sci.minFilter = VK_FILTER_LINEAR;
      sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
      sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.anisotropyEnable = availFeat.features.samplerAnisotropy;
      sci.maxAnisotropy = availFeat.features.samplerAnisotropy
                              ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy)
                              : 1.0f;
      sci.minLod = 0.0f;
      sci.maxLod = static_cast<float>(mipLevels - 1u);
      res = vkCreateSampler(device, &sci, nullptr, &entityTexSampler);
      if (res != VK_SUCCESS) {
        error = "vkCreateSampler(entityTex) failed: " + vkResultStr(res);
        return false;
      }
    }

    // A new model only changes the meshes, instances and entity atlas.
    if (entityDrawSet) return true;

    // 3. Create offscreen band 4x MSAA Color + Depth attachments + 1x Resolve image
    auto createAttachment = [&](VkFormat fmt, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                VkImageAspectFlags aspect, AllocatedImage& outImg) -> bool {
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = fmt;
      ici.extent = {width, bandCapacityRows, 1};
      ici.mipLevels = 1;
      ici.arrayLayers = 1;
      ici.samples = samples;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = usage;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VmaAllocationCreateInfo aci{};
      aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VkResult res = vmaCreateImage(allocator, &ici, &aci, &outImg.image, &outImg.allocation, nullptr);
      if (res != VK_SUCCESS) {
        error = "vmaCreateImage(entityAttachment) failed: " + vkResultStr(res);
        return false;
      }
      VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      ivci.image = outImg.image;
      ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      ivci.format = fmt;
      ivci.subresourceRange.aspectMask = aspect;
      ivci.subresourceRange.levelCount = 1;
      ivci.subresourceRange.layerCount = 1;
      res = vkCreateImageView(device, &ivci, nullptr, &outImg.view);
      if (res != VK_SUCCESS) {
        error = "vkCreateImageView(entityAttachment) failed: " + vkResultStr(res);
        return false;
      }
      return true;
    };

    if (!createAttachment(VK_FORMAT_R8G8B8A8_UNORM, entityMsaaSamples,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, entityColorMsaa) ||
        !createAttachment(VK_FORMAT_D32_SFLOAT, entityMsaaSamples,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, entityDepthMsaa) ||
        !createAttachment(VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, entityResolveImg)) {
      return false;
    }

    // 4. Create Descriptor Set Layouts, Pipeline Layouts, and Vulkan 1.3 Dynamic Rendering Pipelines
    auto loadShaderMod = [&](const char* spvName, VkShaderModule& outMod) -> bool {
      std::vector<uint32_t> words;
      if (!readSpirvWords(shaderDir / spvName, words, error)) return false;
      VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      smci.codeSize = words.size() * sizeof(uint32_t);
      smci.pCode = words.data();
      const VkResult res = vkCreateShaderModule(device, &smci, nullptr, &outMod);
      if (res != VK_SUCCESS) {
        error = std::string("vkCreateShaderModule(") + spvName + ") failed: " + vkResultStr(res);
        return false;
      }
      return true;
    };

    // 4a. Seed pipeline
    {
      const VkDescriptorSetLayoutBinding seedB[2] = {
          {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dslci.bindingCount = 2;
      dslci.pBindings = seedB;
      if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &entitySeedSetLayout) != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout(entitySeed) failed";
        return false;
      }
      VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(EntitySeedPC)};
      VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1;
      plci.pSetLayouts = &entitySeedSetLayout;
      plci.pushConstantRangeCount = 1;
      plci.pPushConstantRanges = &pcr;
      if (vkCreatePipelineLayout(device, &plci, nullptr, &entitySeedPipelineLayout) != VK_SUCCESS) {
        error = "vkCreatePipelineLayout(entitySeed) failed";
        return false;
      }
      VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
      if (!loadShaderMod("entity_seed.vert.spv", vs) || !loadShaderMod("entity_seed.frag.spv", fs)) {
        if (vs) vkDestroyShaderModule(device, vs, nullptr);
        if (fs) vkDestroyShaderModule(device, fs, nullptr);
        return false;
      }
      VkPipelineShaderStageCreateInfo stages[2]{};
      stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
      stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

      VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.lineWidth = 1.0f;
      VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = entityMsaaSamples;
      VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      ds.depthTestEnable = VK_TRUE;
      ds.depthWriteEnable = VK_TRUE;
      // Reverse Z. On refinement the original voxel depth passes only at
      // samples not covered by a nearer entity from the first frame.
      ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
      VkPipelineColorBlendAttachmentState cbAtt{};
      cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = 1;
      cb.pAttachments = &cbAtt;
      const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dyn.dynamicStateCount = 2;
      dyn.pDynamicStates = dynStates;

      const VkFormat colorFmt = VK_FORMAT_R8G8B8A8_UNORM;
      VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      rci.colorAttachmentCount = 1;
      rci.pColorAttachmentFormats = &colorFmt;
      rci.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

      VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      gpci.pNext = &rci;
      gpci.stageCount = 2;
      gpci.pStages = stages;
      gpci.pVertexInputState = &vi;
      gpci.pInputAssemblyState = &ia;
      gpci.pViewportState = &vp;
      gpci.pRasterizationState = &rs;
      gpci.pMultisampleState = &ms;
      gpci.pDepthStencilState = &ds;
      gpci.pColorBlendState = &cb;
      gpci.pDynamicState = &dyn;
      gpci.layout = entitySeedPipelineLayout;
      const VkResult res = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &entitySeedPipeline);
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entitySeed) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 4b. Instanced Entity Draw pipeline
    {
      const VkDescriptorSetLayoutBinding drawB[5] = {
          {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
          {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dslci.bindingCount = 5;
      dslci.pBindings = drawB;
      if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &entityDrawSetLayout) != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout(entityDraw) failed";
        return false;
      }
      VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(EntityDrawPC)};
      VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1;
      plci.pSetLayouts = &entityDrawSetLayout;
      plci.pushConstantRangeCount = 1;
      plci.pPushConstantRanges = &pcr;
      if (vkCreatePipelineLayout(device, &plci, nullptr, &entityDrawPipelineLayout) != VK_SUCCESS) {
        error = "vkCreatePipelineLayout(entityDraw) failed";
        return false;
      }
      VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
      if (!loadShaderMod("entity_instanced.vert.spv", vs) || !loadShaderMod("entity_instanced.frag.spv", fs)) {
        if (vs) vkDestroyShaderModule(device, vs, nullptr);
        if (fs) vkDestroyShaderModule(device, fs, nullptr);
        return false;
      }
      VkPipelineShaderStageCreateInfo stages[2]{};
      stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
      stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

      VkVertexInputBindingDescription vBind{};
      vBind.binding = 0;
      vBind.stride = sizeof(EntityVertex);
      vBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      const VkVertexInputAttributeDescription vAttrs[3] = {
          {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(EntityVertex, pos)},
          {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(EntityVertex, normal)},
          {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(EntityVertex, uv)},
      };
      VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      vi.vertexBindingDescriptionCount = 1;
      vi.pVertexBindingDescriptions = &vBind;
      vi.vertexAttributeDescriptionCount = 3;
      vi.pVertexAttributeDescriptions = vAttrs;

      VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rs.lineWidth = 1.0f;
      VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = entityMsaaSamples;
      // The fragment shader supplies a coverage mask and opaque per-sample alpha.
      VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      ds.depthTestEnable = VK_TRUE;
      ds.depthWriteEnable = VK_TRUE;
      ds.depthCompareOp = VK_COMPARE_OP_GREATER; // An entity must be in front of the seed.
      VkPipelineColorBlendAttachmentState cbAtt{};
      cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = 1;
      cb.pAttachments = &cbAtt;
      const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dyn.dynamicStateCount = 2;
      dyn.pDynamicStates = dynStates;

      const VkFormat colorFmt = VK_FORMAT_R8G8B8A8_UNORM;
      VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      rci.colorAttachmentCount = 1;
      rci.pColorAttachmentFormats = &colorFmt;
      rci.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

      VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      gpci.pNext = &rci;
      gpci.stageCount = 2;
      gpci.pStages = stages;
      gpci.pVertexInputState = &vi;
      gpci.pInputAssemblyState = &ia;
      gpci.pViewportState = &vp;
      gpci.pRasterizationState = &rs;
      gpci.pMultisampleState = &ms;
      gpci.pDepthStencilState = &ds;
      gpci.pColorBlendState = &cb;
      gpci.pDynamicState = &dyn;
      gpci.layout = entityDrawPipelineLayout;
      const VkResult res = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &entityDrawPipeline);
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entityDraw) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 5. Allocate & write descriptor sets
    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 2;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(device, &dpci, nullptr, &entityDescPool) != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(entity) failed";
      return false;
    }
    const VkDescriptorSetLayout layouts[2] = {entitySeedSetLayout, entityDrawSetLayout};
    VkDescriptorSet sets[2]{};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = entityDescPool;
    dsai.descriptorSetCount = 2;
    dsai.pSetLayouts = layouts;
    if (vkAllocateDescriptorSets(device, &dsai, sets) != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(entity) failed";
      return false;
    }
    entitySeedSet = sets[0];
    entityDrawSet = sets[1];

    writeEntityDescriptors();
    return true;
  }

  void writeEntityDescriptors() {
    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo pxInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};
    const VkDescriptorBufferInfo depInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo instInfo{entityInstanceBuffer.buffer, 0, entityInstanceBuffer.size};
    const VkDescriptorImageInfo entTexInfo{entityTexSampler, entityTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo blkTexInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    const VkWriteDescriptorSet writes[7] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &pxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &instInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &entTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &blkTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
    };
    vkUpdateDescriptorSets(device, 7, writes, 0, nullptr);
  }

  double queryDeviceLocalUsedMB() const {
    if (!allocator || !physicalDevice) {
      return 0.0;
    }
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);

    double usedBytes = 0.0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
      if ((memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
        usedBytes += static_cast<double>(budgets[i].statistics.allocationBytes);
      }
    }
    return usedBytes / (1024.0 * 1024.0);
  }
};

} // namespace

constexpr uint32_t kMaxBandRows = 1080u;

struct GpuRaymarch::Impl : HeadlessCtx {
  SnapshotPushConstants grid{};
  FrameUniforms previousView{};
  uint32_t previousFlags = 0, previousFirst = 0, previousLast = 0;
  bool historyValid = false, entityCacheValid = false, guidesValid = false;
  bool hasBrickLights = false;
};

GpuRaymarch::GpuRaymarch() = default;
GpuRaymarch::~GpuRaymarch() = default;
void GpuRaymarch::release() { impl_.reset(); }

bool GpuRaymarch::rayTracingReady(bool hardware) const {
  return impl_ && (hardware ? impl_->rtPipeline : impl_->bouncePipeline);
}

bool GpuRaymarch::prepareRayTracing(std::string& error,bool hardware) {
  if (rayTracingReady(hardware)) return true;
  if (!impl_ || !impl_->pipeline) {
    error = "Upload the scene before preparing ray tracing.";
    return false;
  }
  if (!impl_->preparePathBuffers(error)) return false;
  VkPipeline pipeline = VK_NULL_HANDLE;
  if (hardware && impl_->acceleration.empty()) {
    try {
      if (!impl_->buildAcceleration(error)) { impl_->releaseAcceleration(); return false; }
    } catch (...) { impl_->releaseAcceleration(); throw; }
  }
  const auto shader=hardware ? impl_->bounceShader.parent_path()/"path_query_parallel.comp.spv" : impl_->bounceShader;
  if (!impl_->buildComputeShader(shader,impl_->hasSceneFluids,pipeline,error)) return false;
#ifndef TUFF_NO_OIDN
  if (!impl_->denoisePipeline && !impl_->buildComputeShader(impl_->bounceShader.parent_path() / "path_oidn_guides.comp.spv",
                                 false, impl_->denoisePipeline, error)) {
    vkDestroyPipeline(impl_->device,pipeline,nullptr);
    return false;
  }
#endif
  (hardware ? impl_->rtPipeline : impl_->bouncePipeline) = pipeline;
  return true;
}

bool GpuRaymarch::replaceModels(const AssetPack& assets, EntityRenderScene* models, std::string& error) {
  if (!impl_ || !impl_->liveWidth || impl_->pathCapacity || impl_->profileStages) {
    error="Model changes require a live DDA scene";
    return false;
  }
  auto& ctx=*impl_;
  const auto dir=ctx.bounceShader.parent_path();
  // Fluid support is a specialization constant. Upgrade once when the first
  // fluid is introduced, without recreating the device or voxel buffers.
  if (assets.hasFluids && !ctx.hasSceneFluids) {
    VkPipeline multi{}, single{};
    if (!ctx.buildComputeShader(resolveSnapshotShaderPath(dir),true,multi,error)) return false;
    if (!ctx.buildComputeShader(dir/"raymarch_single.comp.spv",true,single,error)) {
      vkDestroyPipeline(ctx.device,multi,nullptr);
      return false;
    }
    vkDestroyPipeline(ctx.device,ctx.pipeline,nullptr);
    vkDestroyPipeline(ctx.device,ctx.singlePipeline,nullptr);
    ctx.pipeline=multi;
    ctx.singlePipeline=single;
    for (auto& handle : ctx.detailDda) {
      if (handle) vkDestroyPipeline(ctx.device,handle,nullptr);
      handle = VK_NULL_HANDLE;
    }
    ctx.hasSceneFluids=true;
  }
  if (models && !ctx.entityDrawSet) {
    AllocatedBuffer depth{};
    if (!ctx.createBuffer(ctx.outPixelBuffer.size*4,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,0,depth,error)) return false;
    std::swap(ctx.entityDepthBuffer,depth);
    ctx.writeComputeDescriptors();
    ctx.destroyBuf(depth);
  }
  // The preceding draw has completed its fence. Keep old descriptor targets
  // alive until every upload succeeds, including the first entity attachment.
  struct Refresh {
    HeadlessCtx& ctx;
    bool meshes;
    BlockAssets blocks{};
    EntityAssets entities{};
    bool committed=false;
    void exchange() {
      std::swap(blocks,static_cast<BlockAssets&>(ctx));
      if (meshes) std::swap(entities,static_cast<EntityAssets&>(ctx));
    }
    ~Refresh() {
      if (!committed) exchange();
      ctx.releaseAssets(blocks);
      ctx.releaseAssets(entities);
    }
  } refresh{ctx,models!=nullptr};
  refresh.exchange();
  std::array<uint8_t,16*16*4> lightmap;
  lightmap.fill(255);
  if (!ctx.uploadTextures(assets,lightmap,error) ||
      !ctx.uploadStorageBuffer(assets.blockInfos.data(),assets.blockInfos.size()*sizeof(BlockRenderInfo),
                               ctx.blockInfoBuffer,error) ||
      !ctx.uploadStorageBuffer(assets.bakedQuads.data(),assets.bakedQuads.size()*sizeof(BakedQuadGpu),
                               ctx.raymarchBoxBuffer,error)) return false;
  if (models) {
    if (!ctx.createEntityResourcesAndPipelines(*models,ctx.liveWidth,ctx.liveRows,dir,error)) return false;
    ctx.liveInstances=false;
    models->clearCpuData();
    ctx.details=std::move(*models);
  }
  ctx.writeComputeDescriptors();
  if (ctx.entityDrawSet) ctx.writeEntityDescriptors();
  refresh.committed=true;
  ctx.historyValid=ctx.entityCacheValid=false;
  return true;
}

bool GpuRaymarch::replaceInstances(const std::vector<EntityInstanceGpu>& instances,
                                    std::vector<EntityDrawBatch> batches, uint32_t fixedBatches, std::string& error) {
  if (!impl_ || !impl_->entityDrawSet || impl_->pathCapacity) {
    error = "Live entity pipeline is not initialized";
    return false;
  }
  auto& ctx = *impl_;
  for (const auto& batch : batches) {
    if (batch.templateId >= ctx.details.templates.size() ||
        uint64_t(batch.firstInstance)+batch.instanceCount > instances.size()) {
      error = "Invalid live entity batch";
      return false;
    }
  }
  // draw() waits on its fence before returning. A mapped buffer keeps the
  // common, movement-only update free of transfer submissions and allocations.
  const VkDeviceSize bytes = instances.size()*sizeof(EntityInstanceGpu);
  auto& buf = ctx.entityInstanceBuffer;
  if (bytes && (!buf.info.pMappedData || buf.size < bytes || !ctx.liveInstances)) {
    AllocatedBuffer next{};
    const VkDeviceSize capacity = std::bit_ceil(std::max<VkDeviceSize>(bytes,4096));
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx.physicalDevice, &props);
    const auto limit = VkDeviceSize(props.limits.maxStorageBufferRange);
    if (bytes>limit) {error="Live entity instances exceed device storage range";return false;}
    if (!ctx.createBuffer(std::min(capacity,limit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VMA_MEMORY_USAGE_AUTO, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                          VMA_ALLOCATION_CREATE_MAPPED_BIT, next, error)) return false;
    VkDescriptorBufferInfo info{next.buffer,0,next.size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=ctx.entityDrawSet;
    write.dstBinding=1;
    write.descriptorCount=1;
    write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo=&info;
    vkUpdateDescriptorSets(ctx.device,1,&write,0,nullptr);
    vmaDestroyBuffer(ctx.allocator,buf.buffer,buf.allocation);
    buf=next;
    ctx.liveInstances=true;
  }
  if (bytes) {
    std::memcpy(buf.info.pMappedData,instances.data(),size_t(bytes));
    if (vmaFlushAllocation(ctx.allocator,buf.allocation,0,bytes)!=VK_SUCCESS) {
      error="Failed to flush live entity transforms";return false;
    }
  }
  ctx.details.batches=std::move(batches);
  ctx.details.entityBatchCount=uint32_t(ctx.details.batches.size())-fixedBatches;
  ctx.details.blockBatchCount=fixedBatches;
  ctx.splitEntityBatches(ctx.details);
  ctx.historyValid=ctx.entityCacheValid=false;
  return true;
}

// Live previews reserve fixed 16-bit pages in device-local storage. draw()
// completes its fence before returning, so only touched slots need a transfer.
bool GpuRaymarch::patchVoxels(const RaymarchWorldData& world,
                               const std::vector<uint32_t>& cells,
                               const std::vector<uint32_t>& slots, std::string& error) {
  if (!impl_ || impl_->pathCapacity || impl_->hasBrickLights) {
    error="Live voxel updates require a DDA scene";
    return false;
  }
  if (cells.empty() && slots.empty()) return true;
  auto& ctx=*impl_;
  if (world.brickMeta.size()*sizeof(RaymarchBrickMeta)>ctx.raymarchMaskBuffer.size ||
      world.brickVoxels.size()*sizeof(uint32_t)>ctx.raymarchVoxelBuffer.size)
    return replaceVoxels(world,error);
  for (auto cell:cells) {
    if (cell>=world.sectionGrid.size() || (VkDeviceSize(cell)+1)*4>ctx.raymarchGridBuffer.size) {
      error="Invalid section grid delta";return false;
    }
  }
  for (auto slot:slots) {
    if (slot>=world.brickMeta.size() || (size_t(slot)+1)*2048>world.brickVoxels.size()) {
      error="Invalid voxel page delta";return false;
    }
  }
  if (!ctx.beginCmd(error)) return false;
  for (auto cell:cells)
    vkCmdUpdateBuffer(ctx.cmd,ctx.raymarchGridBuffer.buffer,VkDeviceSize(cell)*4,
                      4,&world.sectionGrid[cell]);
  for (auto slot:slots) {
    vkCmdUpdateBuffer(ctx.cmd,ctx.raymarchMaskBuffer.buffer,VkDeviceSize(slot)*16,
                      16,&world.brickMeta[slot]);
    vkCmdUpdateBuffer(ctx.cmd,ctx.raymarchVoxelBuffer.buffer,VkDeviceSize(slot)*8192,
                      8192,world.brickVoxels.data()+size_t(slot)*2048);
  }
  for (auto buffer:{ctx.raymarchGridBuffer.buffer,ctx.raymarchMaskBuffer.buffer,
                   ctx.raymarchVoxelBuffer.buffer})
    cmdBufferBarrier(ctx.cmd,buffer,VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                     VK_ACCESS_2_SHADER_READ_BIT);
  ctx.historyValid=ctx.entityCacheValid=false;
  return ctx.submitAndWait(error);
}

bool GpuRaymarch::replaceVoxels(const RaymarchWorldData& world, std::string& error) {
  if (!impl_ || impl_->pathCapacity || impl_->hasBrickLights || !world.brickLights.empty()) {
    error = "Live preview requires an unlit DDA scene";
    return false;
  }
  auto& ctx=*impl_;
  // draw() has completed its fence. Stage all three buffers before replacing
  // the descriptors so an allocation error leaves the previous frame usable.
  AllocatedBuffer fresh[3]{};
  auto upload=[&](int i,const auto& data) {
    return ctx.uploadStorageBuffer(data.data(),data.size()*sizeof(data[0]),fresh[i],error);
  };
  auto release=[&] {
    for (auto& b:fresh) if (b.buffer) vmaDestroyBuffer(ctx.allocator,b.buffer,b.allocation);
  };
  if (!upload(0,world.sectionGrid) || !upload(1,world.brickMeta) || !upload(2,world.brickVoxels)) {
    release();
    return false;
  }
  AllocatedBuffer* old[]{&ctx.raymarchGridBuffer,&ctx.raymarchMaskBuffer,&ctx.raymarchVoxelBuffer};
  for (uint32_t i=0;i<3;++i) {
    VkDescriptorBufferInfo info{fresh[i].buffer,0,fresh[i].size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=ctx.descSet;
    write.dstBinding=i+1;
    write.descriptorCount=1;
    write.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo=&info;
    vkUpdateDescriptorSets(ctx.device,1,&write,0,nullptr);
    std::swap(fresh[i],*old[i]);
  }
  release();
  ctx.grid = {world.minSecX,world.minSecY,world.minSecZ,
              world.dimSecX,world.dimSecY,world.dimSecZ,1024u};
  ctx.historyValid=ctx.entityCacheValid=false;
  return true;
}

bool GpuRaymarch::upload(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    HeadlessSnapshotStats& outStats,
    std::string& outError, EntityRenderScene* details, LoadProgress progress) {
  outStats = {};
  if (cfg.width == 0 || cfg.height == 0) {
    outError = "Invalid snapshot dimensions.";
    return false;
  }
  if (rmWorld.dimSecX == 0 || rmWorld.dimSecY == 0 || rmWorld.dimSecZ == 0 || rmWorld.sectionGrid.empty()) {
    outError = "RaymarchWorldData is empty.";
    return false;
  }

  impl_ = std::make_unique<Impl>();
  auto& ctx = *impl_;
  ctx.profileStages = cfg.profileStages;
  if (cfg.smallerSubmissions) {
    ctx.triangleBudget /= 4;
    ctx.instanceBudget /= 4;
  }
  const bool graphics = details && !details->empty();
  progress.set(LoadProgress::Device);
  if (cfg.livePreview) {
    ctx.liveWidth=cfg.width;
    ctx.liveRows=std::min(cfg.height,kMaxBandRows);
  }
  if (!ctx.initComputeDevice(outStats.gpuName, outError, graphics || cfg.livePreview)) {
    return false;
  }
  VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props.pNext = &id;
  vkGetPhysicalDeviceProperties2(ctx.physicalDevice, &props);
  outStats.hasAdapterLuid = id.deviceLUIDValid == VK_TRUE;
  if (outStats.hasAdapterLuid)
    std::memcpy(outStats.adapterLuid.data(), id.deviceLUID, VK_LUID_SIZE);

  const auto uploadStart = std::chrono::steady_clock::now();

  progress.set(LoadProgress::Textures);
  if (!ctx.uploadTextures(assets, lightmapRgba, outError)) {
    return false;
  }

  progress.set(LoadProgress::Voxels);
  const bool hasBrickLights = !rmWorld.brickLights.empty();
  if (!ctx.uploadStorageBuffer(assets.blockInfos.data(),
                               VkDeviceSize(assets.blockInfos.size()) * sizeof(BlockRenderInfo),
                               ctx.blockInfoBuffer, outError) ||
      !ctx.uploadStorageBuffer(assets.bakedQuads.data(),
                               VkDeviceSize(assets.bakedQuads.size()) * sizeof(BakedQuadGpu),
                               ctx.raymarchBoxBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.sectionGrid.data(),
                               VkDeviceSize(rmWorld.sectionGrid.size()) * sizeof(int32_t),
                               ctx.raymarchGridBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickMeta.data(),
                               VkDeviceSize(rmWorld.brickMeta.size()) * sizeof(RaymarchBrickMeta),
                               ctx.raymarchMaskBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickVoxels.data(),
                               VkDeviceSize(rmWorld.brickVoxels.size()) * sizeof(uint32_t),
                               ctx.raymarchVoxelBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickLights.empty() ? nullptr : rmWorld.brickLights.data(),
                               VkDeviceSize(rmWorld.brickLights.size()) * sizeof(uint32_t),
                               ctx.raymarchLightBuffer, outError)) {
    return false;
  }
  // Immediately release CPU-side raymarch arrays now that all GPU buffers are resident!
  if (ctx.supportsPaths && cfg.allowPathTracing) {
    progress.set(LoadProgress::Lighting);
    ctx.lights = buildEmissiveLightGrid(assets,rmWorld);
    ctx.coarse = buildCoarseSectionMasks(rmWorld);
    // Binding 17: one pair of words per coarse cell, then the Sobol directions.
    static constexpr uint32_t directions[] = {
#include "sobol_directions.inc"
    };
    static_assert(std::size(directions)==114*32);
    const auto cells = ctx.coarse.masks.size();
    ctx.coarse.masks.resize(cells+std::size(directions)/2);
    std::memcpy(ctx.coarse.masks.data()+cells,directions,sizeof directions);
    ctx.pathCapacity = cfg.width * std::min<uint32_t>(cfg.height,kMaxBandRows);
  }
  if (ctx.supportsRayQuery && cfg.allowPathTracing) {
    std::vector<uint32_t>().swap(rmWorld.brickLights);
    ctx.rtWorld=std::move(rmWorld);
    ctx.rtBlocks=assets.blockInfos;
    ctx.rtQuads=assets.bakedQuads;
  }
  rmWorld.clearCpuData();
  ctx.grid = {rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ, 1024u};
  ctx.hasBrickLights = hasBrickLights;

  // Allocate only a single row-band buffer (<= 1080 rows, <= 128 MB even at 32K!) and stream directly to PNG
  const uint32_t bandCapacityRows = std::min<uint32_t>(cfg.height, kMaxBandRows);
  outStats.shaderClock = ctx.shaderClock;
  if (ctx.profileStages) {
    const VkDeviceSize bytes = VkDeviceSize((cfg.width+7)/8) * ((bandCapacityRows+7)/8) * sizeof(DdaGroup);
    if (!ctx.createBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
                          VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                          ctx.profileBuffer, outError)) return false;
  }
  const VkDeviceSize maxBandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 4ull;
  if (!ctx.createBuffer(sizeof(FrameUniforms),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.uniformBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.outPixelBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.readbackBuffer, outError)) {
    return false;
  }

  // The descriptor stays valid with a small unused buffer in block-only scenes.
  if (!ctx.createBuffer(graphics ? maxBandBytes * 4 : 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.entityDepthBuffer, outError)) return false;
  if (graphics) {
    progress.set(LoadProgress::Graphics);
    const auto dir = resolveSnapshotShaderPath(cfg.shaderDir).parent_path();
    if (!ctx.createEntityResourcesAndPipelines(*details, cfg.width, bandCapacityRows, dir, outError))
      return false;
    details->clearCpuData();
    ctx.details = std::move(*details);
  }
  progress.set(LoadProgress::Pipeline);
  if (!ctx.createComputePipeline(cfg.shaderDir, assets.hasFluids, outError, progress)) {
    return false;
  }

  const auto uploadEnd = std::chrono::steady_clock::now();
  outStats.uploadMs = std::chrono::duration<double, std::milli>(uploadEnd - uploadStart).count();
  outStats.rayQueryAvailable=ctx.supportsRayQuery && cfg.allowPathTracing;
  outStats.vramUsedMB = ctx.queryDeviceLocalUsedMB();

  return true;
}

bool GpuRaymarch::draw(const HeadlessSnapshotConfig& cfg, const SnapshotView& view,
                       HeadlessSnapshotStats& outStats, std::string& outError,
                       const uint8_t** pixels) {
  if (!impl_ || !impl_->pipeline || !cfg.width || !cfg.height ||
      (pixels && cfg.height > kMaxBandRows) ||
      VkDeviceSize(cfg.width) * std::min(cfg.height, kMaxBandRows) * 4 > impl_->outPixelBuffer.size) {
    outError = "Invalid render dimensions or uninitialized GPU scene.";
    return false;
  }
  auto& ctx = *impl_;
  const auto* entityScene = &ctx.details;
  const uint32_t firstBatch = cfg.showEntities ? 0u : entityScene->entityBatchCount;
  const uint32_t lastBatch = cfg.showSigns ? uint32_t(entityScene->batches.size())
                                           : entityScene->entityBatchCount + entityScene->blockBatchCount;
  const bool drawDetails = lastBatch > firstBatch;
  const uint32_t fullW = cfg.canvasWidth ? cfg.canvasWidth : cfg.width;
  const uint32_t fullH = cfg.canvasHeight ? cfg.canvasHeight : cfg.height;
  const bool transparent = cfg.overrideSky && !(cfg.backgroundRgba >> 24);
  const uint32_t pcFlags =
      (cfg.enableSunShadow ? 1u : 0u) |
      (ctx.hasBrickLights ? 2u : 0u) |
      (cfg.volumetricTranslucent ? 4u : 0u) |
      (cfg.filterGlass ? 16u : 0u) | (drawDetails ? 32u : 0u) |
      (cfg.overrideSky ? 64u : 0u) | (transparent ? 128u : 0u) |
      (cfg.rayTracing && cfg.owenSobol ? 512u : 0u) |
      (cfg.rayTracing && cfg.ggxVndf ? 1024u : 0u) |
      (cfg.rayTracing && cfg.areaMis ? 2048u : 0u) |
      (cfg.rayTracing && cfg.hardwareRT ? 8192u : 0u);
  const uint32_t clampedSsaa = (cfg.ssaa >= 4u) ? 4u : ((cfg.ssaa == 2u) ? 2u : 1u);

  const uint32_t groupsX = (cfg.width + 7u) / 8u;
  const size_t profileCount = size_t(groupsX) * ((cfg.height+7u)/8u);
  if (cfg.rayTracing) {
    if (cfg.profileGroups) {
      outError = "Counters require the standard DDA pipeline.";
      return false;
    }
    if (cfg.hardwareRT && cfg.slice.enabled) {
      outError="Hardware ray queries require an unsliced scene."; return false;
    }
    if (!prepareRayTracing(outError,cfg.hardwareRT)) return false;
    outStats.rtTriangles=ctx.rtTriangles;
    outStats.rtMeshMs=ctx.rtMeshMs;
    outStats.rtBuildMs=ctx.rtBuildMs;
    outStats.rtResident=ctx.rtResident;
    outStats.rtPeak=ctx.rtPeak;
  }
  if (cfg.profileGroups && (!ctx.profilePipeline || !pixels || clampedSsaa != 1 ||
                            profileCount*sizeof(DdaGroup) > ctx.profileBuffer.size)) {
    outError = "DDA counters require profiling at upload and a single-sample preview.";
    return false;
  }

  const float clampedPitch = std::clamp(view.camera.pitch, -1.569f, 1.569f);
  const float cy = std::cos(view.camera.yaw);
  const float sy = std::sin(view.camera.yaw);
  const float cp = std::cos(clampedPitch);
  const float sp = std::sin(clampedPitch);
  const glm::vec3 fwd = glm::normalize(glm::vec3(cy * cp, sp, sy * cp));
  const glm::vec3 right = glm::normalize(glm::cross(fwd, glm::vec3(0.0f, 1.0f, 0.0f)));
  const glm::vec3 up = glm::cross(right, fwd);
  const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), fwd, glm::vec3(0.0f, 1.0f, 0.0f));

  const float aspect = static_cast<float>(fullW) / static_cast<float>(fullH);
  const float nearPlane = 0.1f;
  const float farPlane = std::max(view.renderDistanceBlocks * 2.5f, 8192.0f);
  glm::mat4 proj(0.0f);
  if (view.orthographic) {
    const float halfH = std::max(1.0f, view.orthoHalfHeight);
    const float halfW = halfH * aspect;
    proj[0][0] = 1.0f / halfW;
    proj[1][1] = -1.0f / halfH; // Vulkan Y-down clip space
    proj[2][2] = 1.0f / (farPlane - nearPlane);
    proj[3][2] = farPlane / (farPlane - nearPlane);
    proj[3][3] = 1.0f;
  } else {
    const float focalLen = 1.0f / std::tan(glm::radians(view.fovDeg) * 0.5f);
    proj[0][0] = focalLen / aspect;
    proj[1][1] = -focalLen; // Vulkan Y-down clip space
    proj[2][2] = nearPlane / (farPlane - nearPlane);
    proj[2][3] = -1.0f;
    proj[3][2] = (farPlane * nearPlane) / (farPlane - nearPlane);
  }
  const glm::mat4 viewProj = proj * viewMat;
  const glm::mat4 invViewProj = glm::inverse(viewProj);

  FrameUniforms ubo{};
  std::memcpy(ubo.viewProj, &viewProj[0][0], sizeof(ubo.viewProj));
  std::memcpy(ubo.invViewProj, &invViewProj[0][0], sizeof(ubo.invViewProj));
  if (view.orthographic) {
    ubo.frustumPlanes[0][0] = fwd.x;
    ubo.frustumPlanes[0][1] = fwd.y;
    ubo.frustumPlanes[0][2] = fwd.z;
    ubo.frustumPlanes[0][3] = 0.0f;
    ubo.frustumPlanes[1][0] = right.x;
    ubo.frustumPlanes[1][1] = right.y;
    ubo.frustumPlanes[1][2] = right.z;
    ubo.frustumPlanes[1][3] = 0.0f;
    ubo.frustumPlanes[2][0] = up.x;
    ubo.frustumPlanes[2][1] = up.y;
    ubo.frustumPlanes[2][2] = up.z;
    ubo.frustumPlanes[2][3] = 0.0f;
    ubo.lodParams[0] = std::max(1.0f, view.orthoHalfHeight);
    ubo.lodParams[1] = aspect;
  } else {
    extractFrustumPlanes(viewProj, ubo.frustumPlanes);
  }

  const int32_t camSecX = static_cast<int32_t>(std::floor(view.camera.x / 16.0));
  const int32_t camSecY = static_cast<int32_t>(std::floor(view.camera.y / 16.0));
  const int32_t camSecZ = static_cast<int32_t>(std::floor(view.camera.z / 16.0));
  ubo.camSec[0] = camSecX;
  ubo.camSec[1] = camSecY;
  ubo.camSec[2] = camSecZ;
  ubo.camSec[3] = 0;

  ubo.camFract[0] = static_cast<float>(view.camera.x - static_cast<double>(camSecX) * 16.0);
  ubo.camFract[1] = static_cast<float>(view.camera.y - static_cast<double>(camSecY) * 16.0);
  ubo.camFract[2] = static_cast<float>(view.camera.z - static_cast<double>(camSecZ) * 16.0);
  ubo.camFract[3] = view.renderDistanceBlocks;

  glm::vec3 sunDir{}, horizonFog{}, zenith{};
  computeSkyAndFogColors(cfg.timeOfDay, sunDir, horizonFog, zenith);
  const float fogStart = std::max(16.0f, view.renderDistanceBlocks * 0.72f);
  const float fogEnd = std::max(fogStart + 16.0f, view.renderDistanceBlocks * 0.98f);

  ubo.fogColor[0] = horizonFog.r;
  ubo.fogColor[1] = horizonFog.g;
  ubo.fogColor[2] = horizonFog.b;
  ubo.fogColor[3] = fogStart;
  ubo.skyZenith[0] = zenith.r;
  ubo.skyZenith[1] = zenith.g;
  ubo.skyZenith[2] = zenith.b;
  ubo.skyZenith[3] = fogEnd;
  ubo.sunDir[0] = sunDir.x;
  ubo.sunDir[1] = sunDir.y;
  ubo.sunDir[2] = sunDir.z;
  ubo.sunDir[3] = cfg.timeOfDay;
  ubo.sliceBounds[0] = static_cast<float>(cfg.slice.minY);
  ubo.sliceBounds[1] = static_cast<float>(cfg.slice.maxY);
  ubo.sliceBounds[2] = cfg.slice.enabled ? 1.0f : 0.0f;
  if (!cfg.slice.enabled && !cfg.rayTracing && cfg.firstLayer>=0) {
    ubo.sliceBounds[0]=float(cfg.firstLayer);
    ubo.sliceBounds[1]=float(cfg.lastLayer);
    ubo.sliceBounds[2]=2.0f;
  }
  ubo.maxDrawsPerPass[0] = cfg.tileX;
  ubo.maxDrawsPerPass[1] = cfg.tileY;
  ubo.maxDrawsPerPass[2] = fullW;
  ubo.maxDrawsPerPass[3] = fullH;
  ubo.maxMeshletsPerBin[0] = cfg.backgroundRgba;
  ubo.maxMeshletsPerBin[1] = ctx.rasterSamples;
  if (cfg.rayTracing) {
    // The compute path only uses planes 0..2 for orthographic cameras.
    auto& grid = ctx.lights;
    auto& planes = ubo.frustumPlanes;
    planes[3][0] = float(grid.macroDimX);
    planes[3][1] = float(grid.macroDimY);
    planes[3][2] = float(grid.macroDimZ);
    planes[3][3] = float(grid.macroShift);
    std::copy_n(ctx.lightInfo,3,planes[4]);
    planes[4][3] = float(std::clamp(cfg.maxBounces,1u,16u));
    planes[5][0] = std::clamp(cfg.exposure,.05f,8.f);
    planes[5][1] = cfg.canvasWidth ? 1.f : 0.f;
    // Preview samples have absolute indices. Changing the number dispatched
    // together must not discard accumulated radiance or centre-ray guides.
    planes[5][2] = cfg.canvasWidth ? float(clampedSsaa) : 1.f;
    planes[5][3] = view.orthographic ? 1.f : 0.f;
    ubo.maxCustomDraws[0] = ctx.coarse.dimX;
    ubo.maxCustomDraws[1] = ctx.coarse.dimY;
    ubo.maxCustomDraws[2] = ctx.coarse.dimZ;
    ubo.maxMeshletsPerBin[2] = std::clamp(cfg.bounceRange, 1u, 256u);
    ubo.maxMeshletsPerBin[3] = uint32_t(std::clamp(cfg.bounceStrength, 0.f, 1.f)*1000.f + .5f);
  }
  if (!cfg.rayTracing && cfg.biomeTint != std::array<uint16_t,3>{}) {
    ubo.maxMeshletsPerBin[2] = cfg.biomeTint[0] | (uint32_t(cfg.biomeTint[1])<<16);
    ubo.maxMeshletsPerBin[3] = 0x10000u | cfg.biomeTint[2];
  }
  if (!cfg.rayTracing) std::copy(cfg.fluidLayers.begin(), cfg.fluidLayers.end(), ubo.maxCustomDraws);
  // The caller requests history, but a resize, export, or change in visibility,
  // lighting or camera invalidates both the voxel accumulation and MSAA cache.
  const bool fineDda = !cfg.rayTracing && !cfg.canvasWidth && !cfg.canvasHeight &&
                       cfg.historySamples!=0 && clampedSsaa==2;
  const bool preview = pixels && (cfg.rayTracing || fineDda ||
                                  (!cfg.canvasWidth && !cfg.canvasHeight && clampedSsaa == 1));
  const bool sameView = preview && ctx.historyValid &&
      ctx.previousFlags == pcFlags && ctx.previousFirst == firstBatch && ctx.previousLast == lastBatch &&
      std::memcmp(&ctx.previousView, &ubo, sizeof(ubo)) == 0;
  const bool history = sameView && cfg.historySamples != 0;
  if (cfg.accumulateOnly && (!pixels || !cfg.rayTracing || cfg.denoiseStrength>0 || cfg.countPathRays)) {
    outError = "Accumulation requires a single unfiltered path tracing tile.";
    return false;
  }
  const bool reuseEntities = drawDetails && sameView && ctx.entityCacheValid;
  ctx.entityCacheValid = false;
#ifndef TUFF_NO_OIDN
  // The normal and albedo planes are centre-ray guides. Once uploaded they
  // stay unchanged until the view, scene or sampling history is reset.
  const bool reuseGuides = history && ctx.guidesValid;
  ctx.guidesValid = false;
#endif
  ctx.historyValid = false;
  ctx.previousView = ubo;
  ctx.previousFlags = pcFlags;
  ctx.previousFirst = firstBatch;
  ctx.previousLast = lastBatch;
  // Only raster-style DDA reads the per-frame subpixel offset here. PT
  // generates its own jitter and interprets lodParams.w as the sun radius.
  if (history && !cfg.rayTracing) {
    ubo.lodParams[2] = cfg.jitterX;
    ubo.lodParams[3] = cfg.jitterY;
    ubo.sliceBounds[3] = static_cast<float>(cfg.historySamples);
  }

  if (cfg.rayTracing) ubo.maxCustomDraws[3] = history ? cfg.historySamples : 0;
  std::memcpy(ctx.uniformBuffer.info.pMappedData, &ubo, sizeof(ubo));
  vmaFlushAllocation(ctx.allocator, ctx.uniformBuffer.allocation, 0, sizeof(ubo));

  // Tile vertically into <= 1080-row bands (prevents Windows 2s TDR AND streams gigapixel 32K/64K PNGs with low VRAM/RAM!)
  StreamingImageWriter imgWriter;
  if (!pixels && !imgWriter.begin(view.outputPath, cfg.width, cfg.height)) {
    outError = "Failed to initialize streaming PNG writer: " + view.outputPath.string();
    return false;
  }

  const uint32_t viewFlags = pcFlags | (view.orthographic ? 8u : 0u);
#ifndef TUFF_NO_OIDN
  if (cfg.profileGroups && ctx.oidnBuffer.buffer) ctx.bindScratch(ctx.profileBuffer);
#endif
  VkPipeline pipeline = cfg.profileGroups ? ctx.profilePipeline : (clampedSsaa==1 ? ctx.singlePipeline : ctx.pipeline);
  // DDA reads the nearest entity sample as the end of each ray. Path tracing
  // still uses its own guide depth followed by the seeded raster pass.
  const bool prepass = drawDetails && !cfg.rayTracing;
  const bool postpass = drawDetails && cfg.rayTracing;
  if (prepass) {
    auto& detail = ctx.detailDda[cfg.profileGroups ? 2 : clampedSsaa==1 ? 0 : 1];
    const auto* name = cfg.profileGroups ? (ctx.shaderClock ? "dda_clock_entities.spv" : "dda_counts_entities.spv")
                      : clampedSsaa==1 ? "dda_entities_single.spv" : "dda_entities_multi.spv";
    if (!detail && !ctx.buildComputeShader(ctx.bounceShader.parent_path()/name,ctx.hasSceneFluids,detail,outError))
      return false;
    pipeline = detail;
  }
  if (cfg.rayTracing) pipeline = cfg.hardwareRT ? ctx.rtPipeline : ctx.bouncePipeline;
  if (cfg.rayTracing && cfg.countPathRays) {
    if (!pixels || drawDetails || cfg.denoiseStrength>0 || clampedSsaa!=1) {
      outError="Ray probes require one unfiltered megakernel sample without entities.";return false;
    }
    auto& probe=ctx.rayProbes[cfg.hardwareRT];
    const auto path=ctx.bounceShader.parent_path()/(cfg.hardwareRT ? "count_query.comp.spv" : "count_dda.comp.spv");
    if (!probe && !ctx.buildComputeShader(path,ctx.hasSceneFluids,probe,outError)) return false;
    pipeline=probe;
  }
  double gpuMs = 0.0;
  double saveMs = 0.0;
  outStats.computeSubmits = outStats.entitySubmits = 0;
  outStats.oidnMs = 0;
  outStats.oidnBackend.clear();
  outStats.peakSubmitMs = 0;
  outStats.ddaMs = outStats.graphicsMs = outStats.readbackMs = 0;
  outStats.entityTriangles = 0;
  outStats.reusedEntities = reuseEntities;
  auto beginWork = [&]() {
    if (!ctx.beginCmd(outError)) return false;
    vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, ctx.profileStages ? 3 : 2);
    vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
    return true;
  };
  auto finishWork = [&](const char* stage, bool graphics, bool readback = false) {
    const uint32_t end = ctx.profileStages && readback ? 2u : 1u;
    vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.queryPool, end);
    if (!ctx.submitAndWait(outError)) {
      outError = std::string(stage) + " " + std::to_string(cfg.width) + "x" +
          std::to_string(cfg.height) + " spp=" + std::to_string(clampedSsaa*clampedSsaa) +
          " pass=" + std::to_string(cfg.historySamples+1) + " " + outError;
      return false;
    }
    uint64_t ts[3]{};
    if (vkGetQueryPoolResults(ctx.device,ctx.queryPool,0,end+1,sizeof(ts),ts,sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
      const double scale = double(ctx.timestampPeriodNs)*1e-6;
      const double ms = double((ts[end]-ts[0]) & ctx.timestampMask)*scale;
      if (ctx.profileStages) {
        (graphics ? outStats.graphicsMs : outStats.ddaMs) += double((ts[1]-ts[0]) & ctx.timestampMask)*scale;
        if (readback) outStats.readbackMs += double((ts[2]-ts[1]) & ctx.timestampMask)*scale;
      }
      gpuMs += ms;
      outStats.peakSubmitMs = std::max(outStats.peakSubmitMs,ms);
    } else if (ctx.profileStages) {
      outError = "GPU profiling timestamp retrieval failed";
      return false;
    }
    return true;
  };

  for (uint32_t yOff = 0u; yOff < cfg.height; yOff += kMaxBandRows) {
    const uint32_t bandRows = std::min<uint32_t>(kMaxBandRows, cfg.height - yOff);
    const uint32_t bandGroupsY = (bandRows + 7u) / 8u;
    const VkDeviceSize bandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandRows) * 4ull;
    auto pc = ctx.grid;
    // Presentation does not participate in the history key. Preserve bit 32
    // even on skipped frames: the first pass still writes the guide depth.
    pc.flags = viewFlags | (cfg.accumulateOnly ? 16384u : 0u) | (fineDda && history ? 4096u : 0u);
    pc.width = cfg.width;
    pc.height = cfg.height;
    pc.ssaa = clampedSsaa;
    pc.pad0 = yOff;
    // DispatchBase preserves the global pixel and history indices. Submit
    // and wait between stripes so a driver cannot merge them into one job.
    const uint32_t sampleBudget = cfg.rayTracing && cfg.benchmarkPathBudget && !cfg.smallerSubmissions
        ? std::min(196608u,cfg.benchmarkPathBudget) : (cfg.rayTracing ? (cfg.smallerSubmissions ? 16u : 64u) : (cfg.smallerSubmissions ? 64u : 512u))*1024u;
#ifndef TUFF_NO_OIDN
    const bool denoise = cfg.rayTracing && cfg.denoiseStrength > 0;
#else
    constexpr bool denoise = false;
#endif
    auto rasterize = [&]() -> bool {
      if (!beginWork()) return false;
      if (postpass) {
        cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
      }
      // Continue the same multisample attachments between bounded draws.
      // No intermediate resolve: every sample retains its color and depth.
      uint32_t first = firstBatch;
      do {
        const bool seed = first==firstBatch;
        const bool load = !seed || reuseEntities;
        uint32_t last = first, instances = 0;
        uint64_t triangles = 0;
        if (!reuseEntities) {
          while (last < lastBatch) {
            const auto& batch = entityScene->batches[last];
            const auto& mesh = entityScene->templates[batch.templateId];
            const uint64_t cost = uint64_t(mesh.indexCount/3)*batch.instanceCount;
            if (last>first && (triangles+cost > ctx.triangleBudget ||
                               instances+batch.instanceCount > ctx.instanceBudget ||
                               last-first >= ctx.maxDraws)) break;
            triangles += cost;
            instances += batch.instanceCount;
            ++last;
          }
        }
        const bool resolve = reuseEntities || last==lastBatch;
        if (!reuseEntities) ++outStats.entitySubmits;
        outStats.entityTriangles += triangles;
        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        constexpr auto depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        cmdImageBarrier(ctx.cmd,ctx.entityColorMsaa.image,load ? colorLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                        colorLayout,colorStage,load ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : 0,
                        colorStage,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
                        1,1,VK_IMAGE_ASPECT_COLOR_BIT);
        cmdImageBarrier(ctx.cmd,ctx.entityDepthMsaa.image,load ? depthLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                        depthLayout,depthStage,load ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0,
                        depthStage,VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,1,1,VK_IMAGE_ASPECT_DEPTH_BIT);
        if (resolve && postpass)
          cmdImageBarrier(ctx.cmd,ctx.entityResolveImg.image,VK_IMAGE_LAYOUT_UNDEFINED,colorLayout,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,0,colorStage,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          1,1,VK_IMAGE_ASPECT_COLOR_BIT);
        VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAtt.imageView = ctx.entityColorMsaa.view;
        colorAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtt.resolveMode = resolve && postpass ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE;
        colorAtt.resolveImageView = resolve && postpass ? ctx.entityResolveImg.view : VK_NULL_HANDLE;
        colorAtt.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtt.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtt.storeOp = (prepass || !resolve || preview) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;

        VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depthAtt.imageView = ctx.entityDepthMsaa.view;
        depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAtt.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAtt.storeOp = (prepass || !resolve || preview) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {cfg.width, bandRows}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &colorAtt;
        ri.pDepthAttachment = &depthAtt;
        vkCmdBeginRendering(ctx.cmd, &ri);

        const VkViewport vp{0.0f, 0.0f, static_cast<float>(cfg.width), static_cast<float>(bandRows), 0.0f, 1.0f};
        const VkRect2D sc{{0, 0}, {cfg.width, bandRows}};
        vkCmdSetViewport(ctx.cmd, 0, 1, &vp);
        vkCmdSetScissor(ctx.cmd, 0, 1, &sc);

        if (seed && postpass) {
          // 1) Seed 4x MSAA color + Reverse-Z opaque depth from voxel DDA pass
          const EntitySeedPC seedPc{cfg.width, bandRows};
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entitySeedPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entitySeedPipelineLayout, 0, 1, &ctx.entitySeedSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entitySeedPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(seedPc), &seedPc);
          vkCmdDraw(ctx.cmd, 3u, 1u, 0u, 0u);
        }
        if (!reuseEntities) {
          // 2) Hardware-instanced draw of this range of entity templates
          const float bandScaleY = static_cast<float>(cfg.height) / static_cast<float>(bandRows);
          const float bandBiasY =
              static_cast<float>(static_cast<int64_t>(cfg.height) - 2ll * static_cast<int64_t>(yOff) - static_cast<int64_t>(bandRows)) /
              static_cast<float>(bandRows);
          const EntityDrawPC drawPc{
              {static_cast<float>(entityScene->originX - view.camera.x),
               static_cast<float>(entityScene->originY - view.camera.y),
               static_cast<float>(entityScene->originZ - view.camera.z)},
              cfg.width,
              bandScaleY,
              bandBiasY,
              bandRows,
              viewFlags,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entityDrawPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entityDrawPipelineLayout, 0, 1, &ctx.entityDrawSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entityDrawPipelineLayout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(drawPc), &drawPc);
          const VkDeviceSize vOff = 0;
          vkCmdBindVertexBuffers(ctx.cmd, 0, 1, &ctx.entityVertexBuffer.buffer, &vOff);
          vkCmdBindIndexBuffer(ctx.cmd, ctx.entityIndexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);
          if (ctx.hasMultiDrawIndirect && !ctx.liveInstances) {
            vkCmdDrawIndexedIndirect(ctx.cmd,ctx.entityIndirectBuffer.buffer,
                                     VkDeviceSize(first)*sizeof(VkDrawIndexedIndirectCommand),
                                     last-first,sizeof(VkDrawIndexedIndirectCommand));
          } else {
            for (uint32_t b=first; b<last; ++b) {
              const auto& batch = entityScene->batches[b];
              const auto& tpl = entityScene->templates[batch.templateId];
              vkCmdDrawIndexed(ctx.cmd,tpl.indexCount,batch.instanceCount,tpl.indexOffset,
                               int32_t(tpl.vertexOffset),batch.firstInstance);
            }
          }
        }
        vkCmdEndRendering(ctx.cmd);
        if (resolve) {
          if (prepass) {
            constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            cmdImageBarrier(ctx.cmd,ctx.entityColorMsaa.image,colorLayout,read,colorStage,
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,1,1,VK_IMAGE_ASPECT_COLOR_BIT);
            cmdImageBarrier(ctx.cmd,ctx.entityDepthMsaa.image,depthLayout,read,depthStage,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,1,1,VK_IMAGE_ASPECT_DEPTH_BIT);
          }
          break;
        }
        if (!finishWork("Entity draw",true) || !beginWork()) return false;
        first = last;
      } while (first<lastBatch);

      return true;
    };
    if (prepass && !reuseEntities) {
      if (!rasterize() || !finishWork("Entity prepass",true)) return false;
    }
    const uint32_t stripeGroups = std::max(1u, sampleBudget / (groupsX*64u*clampedSsaa*clampedSsaa));
    const uint32_t rowsPerBatch=stripeGroups*8;
    for (uint32_t row=0; row<bandRows; row+=rowsPerBatch) {
      if (!beginWork()) return false;
      if (history && row==0) {
        cmdBufferBarrier(ctx.cmd, cfg.rayTracing ? ctx.pathBuffers[0].buffer : ctx.outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
      }
      vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.pipelineLayout,0,1,&ctx.descSet,0,nullptr);
      const uint32_t rows = std::min(rowsPerBatch,bandRows-row);
      vkCmdPushConstants(ctx.cmd,ctx.pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      // Each workgroup contains every sample for its 8/ssaa square of pixels.
      const uint32_t span = 8u/clampedSsaa;
      vkCmdDispatchBase(ctx.cmd,0,row/span,0,(cfg.width+span-1)/span,(rows+span-1)/span,1u);
      ++outStats.computeSubmits;
      if (cfg.profileGroups && row+rows == bandRows)
        cmdBufferBarrier(ctx.cmd,ctx.profileBuffer.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      if ((row+rows<bandRows || postpass || denoise || cfg.accumulateOnly) && !finishWork("DDA",false)) return false;
    }
    if (cfg.accumulateOnly) {
      ctx.historyValid = true;
      *pixels = nullptr;
      outStats.totalGpuRenderMs += gpuMs;
      return true;
    }
#ifndef TUFF_NO_OIDN
    if (denoise) {
      const VkDeviceSize bytes = bandBytes * 6;
      auto& buf = ctx.oidnBuffer;
      if (!buf.buffer) {
        if (!ctx.createBuffer(VkDeviceSize(ctx.pathCapacity)*24,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
            VMA_ALLOCATION_CREATE_MAPPED_BIT,buf,outError)) return false;
      }
      ctx.bindScratch(buf);
      if (!beginWork()) return false;
      cmdBufferBarrier(ctx.cmd,ctx.pathBuffers[0].buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_READ_BIT);
      cmdBufferBarrier(ctx.cmd,ctx.outPixelBuffer.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_WRITE_BIT);
      vkCmdBindPipeline(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.denoisePipeline);
      vkCmdBindDescriptorSets(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.pipelineLayout,0,1,&ctx.descSet,0,nullptr);
      pc.height = bandRows;
      pc.maxSteps = 0; // pack HDR and, on the first filtered frame, guides
      if (reuseGuides) pc.flags |= 32768u;
      vkCmdPushConstants(ctx.cmd,ctx.pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      vkCmdDispatch(ctx.cmd,groupsX,bandGroupsY,1);
      ++outStats.computeSubmits;
      cmdBufferBarrier(ctx.cmd,buf.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      if (!finishWork("OIDN inputs",false)) return false;
      vmaInvalidateAllocation(ctx.allocator,buf.allocation,0,reuseGuides ? bytes/3 : bytes);
      const auto start = std::chrono::steady_clock::now();
      if (!ctx.neural.apply(cfg.width,bandRows,buf.info.pMappedData,reuseGuides,outError)) return false;
      outStats.oidnMs += std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      outStats.oidnBackend = ctx.neural.backend();
      vmaFlushAllocation(ctx.allocator,buf.allocation,0,bytes/3);
      if (!beginWork()) return false;
      cmdBufferBarrier(ctx.cmd,buf.buffer,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_READ_BIT);
      vkCmdBindPipeline(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.denoisePipeline);
      vkCmdBindDescriptorSets(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.pipelineLayout,0,1,&ctx.descSet,0,nullptr);
      pc.maxSteps = std::max(1u,uint32_t(std::clamp(cfg.denoiseStrength,0.f,1.f)*1000.f+.5f));
      vkCmdPushConstants(ctx.cmd,ctx.pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      vkCmdDispatch(ctx.cmd,groupsX,bandGroupsY,1);
      ++outStats.computeSubmits;
      if (drawDetails && !finishWork("Denoise",false)) return false;
    }
#endif
    if (postpass) {
      if (!rasterize()) return false;
      if (ctx.profileStages) vkCmdWriteTimestamp(ctx.cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,ctx.queryPool,1);
      cmdImageBarrier(ctx.cmd, ctx.entityResolveImg.image,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                      1, 1, VK_IMAGE_ASPECT_COLOR_BIT);
      VkBufferImageCopy imgToBuf{};
      imgToBuf.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      imgToBuf.imageSubresource.layerCount = 1;
      imgToBuf.imageExtent = {cfg.width, bandRows, 1};
      vkCmdCopyImageToBuffer(ctx.cmd, ctx.entityResolveImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             ctx.readbackBuffer.buffer, 1, &imgToBuf);
    } else {
      if (ctx.profileStages) vkCmdWriteTimestamp(ctx.cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,ctx.queryPool,1);
      cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
      const VkBufferCopy copyRegion{0, 0, bandBytes};
      vkCmdCopyBuffer(ctx.cmd, ctx.outPixelBuffer.buffer, ctx.readbackBuffer.buffer, 1, &copyRegion);
    }
    cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

    if (!finishWork(postpass ? (reuseEntities ? "Entity cache" : "Entity resolve") : "DDA readback", postpass, true))
      return false;

    if (cfg.profileGroups) {
      vmaInvalidateAllocation(ctx.allocator,ctx.profileBuffer.allocation,0,profileCount*sizeof(DdaGroup));
      const auto* src = static_cast<const DdaGroup*>(ctx.profileBuffer.info.pMappedData);
      cfg.profileGroups->assign(src,src+profileCount);
    }
    vmaInvalidateAllocation(ctx.allocator, ctx.readbackBuffer.allocation, 0, bandBytes);
    if (pixels) {
      ctx.historyValid = preview;
      ctx.entityCacheValid = preview && drawDetails;
      ctx.guidesValid = preview && denoise;
      *pixels = static_cast<const uint8_t*>(ctx.readbackBuffer.info.pMappedData);
      // MSAA averages premultiplied colors. WIC and ImGui take straight RGBA.
      if (postpass && transparent) {
        auto& dst = ctx.straightRgba;
        dst.assign(*pixels, *pixels + bandBytes);
        for (size_t i = 0; i < dst.size(); i += 4) {
          const unsigned a = dst[i + 3];
          if (!a || a == 255) continue;
          for (size_t c=0; c<3; ++c)
            dst[i+c] = uint8_t(std::min(255u,(dst[i+c]*255u+a/2)/a));
        }
        *pixels = dst.data();
      }
      outStats.totalGpuRenderMs += gpuMs;
      return true;
    }
    const auto saveStart = std::chrono::steady_clock::now();
    const bool bandOk = imgWriter.writeBandRgba(
        static_cast<const uint8_t*>(ctx.readbackBuffer.info.pMappedData), bandRows);
    const auto saveEnd = std::chrono::steady_clock::now();
    saveMs += std::chrono::duration<double, std::milli>(saveEnd - saveStart).count();
    if (!bandOk) {
      outError = "Failed to write snapshot PNG band: " + view.outputPath.string();
      return false;
    }
  }

  const auto finStart = std::chrono::steady_clock::now();
  const bool finOk = imgWriter.finish();
  const auto finEnd = std::chrono::steady_clock::now();
  saveMs += std::chrono::duration<double, std::milli>(finEnd - finStart).count();
  if (!finOk) {
    outError = "Failed to finalize snapshot PNG: " + view.outputPath.string();
    return false;
  }

  outStats.totalGpuRenderMs += gpuMs;
  outStats.totalSaveMs += saveMs;

  return true;
}

bool runHeadlessRaymarchSnapshots(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    const std::vector<SnapshotView>& views,
    HeadlessSnapshotStats& outStats,
    std::string& outError) {
  outStats = {};
  if (views.empty()) {
    outError = "No snapshot views provided.";
    return false;
  }
  GpuRaymarch renderer;
  if (!renderer.upload(assets, rmWorld, lightmapRgba, cfg, outStats, outError)) return false;
  const uint32_t clampedSsaa = (cfg.ssaa >= 4u) ? 4u : ((cfg.ssaa == 2u) ? 2u : 1u);
  for (size_t vi = 0; vi < views.size(); ++vi) {
    const SnapshotView& view = views[vi];
    const double beforeGpu = outStats.totalGpuRenderMs;
    const double beforeSave = outStats.totalSaveMs;
    if (!renderer.draw(cfg, view, outStats, outError)) return false;
    const std::string tag = view.label.empty() ? ("View " + std::to_string(vi + 1)) : view.label;
    std::printf("[HeadlessSnapshot] [%s] %ux%u (%ux%u SSAA): GPU %.2f ms, PNG save %.2f ms -> %s\n",
                tag.c_str(), cfg.width, cfg.height, clampedSsaa, clampedSsaa,
                outStats.totalGpuRenderMs - beforeGpu, outStats.totalSaveMs - beforeSave,
                view.outputPath.string().c_str());
  }

  return true;
}

} // namespace tuff::vkc
