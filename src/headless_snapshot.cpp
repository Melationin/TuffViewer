#include <bit>
#include "headless_snapshot.hpp"
#include "dda_renderer/api.hpp"
#include "render_timer.hpp"
#include "medium_masks.hpp"
#include "section_skips.hpp"
#include "model_bounds.hpp"
#include "display_bvh.hpp"
#include <span>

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
#include "entity_bvh.hpp"
#include <optional>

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
  uint32_t reverseEnd;
};
static_assert(sizeof(EntityDrawPC) == 36);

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

// Create a replacement in isolation: failed exports must leave the preview usable.
struct FrameTargets {
  VkDevice device;
  VmaAllocator allocator;
  uint32_t width, height;
  AllocatedBuffer outPixelBuffer, readbackBuffer, entityDepthBuffer, profileBuffer;
  AllocatedImage entityColorMsaa, entityDepthMsaa, entityResolveImg, glassDepthStencil;

  FrameTargets(VkDevice dev, VmaAllocator alloc, uint32_t w, uint32_t h)
      : device(dev), allocator(alloc), width(w), height(h) {}
  FrameTargets(const FrameTargets&) = delete;
  FrameTargets& operator=(const FrameTargets&) = delete;
  ~FrameTargets() {
    for (auto* image : {&entityColorMsaa, &entityDepthMsaa, &entityResolveImg, &glassDepthStencil}) {
      if (image->view) vkDestroyImageView(device, image->view, nullptr);
      if (image->image) vmaDestroyImage(allocator, image->image, image->allocation);
    }
    for (auto* buf : {&outPixelBuffer, &readbackBuffer, &entityDepthBuffer, &profileBuffer})
      if (buf->buffer) vmaDestroyBuffer(allocator, buf->buffer, buf->allocation);
  }
};

struct HeadlessCtx {
  VkPhysicalDeviceLimits limits{};
  std::unique_ptr<FrameTargets> frame;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  float timestampPeriodNs = 1.0f;
  uint64_t timestampMask = ~uint64_t(0);
  bool stageTimestamps = false;
  bool profileStages = false, shaderClock = false, executableStats = false;
  VkPipeline detailDda[3]{}; // single, multisample and counter variants, built on demand
  VkPipeline profilePipeline = VK_NULL_HANDLE, singlePipeline = VK_NULL_HANDLE;
  VkPipeline rayProbes[2]{};
  VkPipeline bouncePipeline = VK_NULL_HANDLE, denoisePipeline = VK_NULL_HANDLE;
  bool hasSceneFluids = false, supportsPaths = false;
  uint32_t displayBasePlusOne = 0;
  bool skipEmpty = false, hasAxisModels = false;
  EmissivePalette lightPalette{};
  bool lightGridReady = false;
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

  AllocatedImage blockTexImage;
  VkSampler blockTexSampler = VK_NULL_HANDLE;
  AllocatedImage lightmapImage;
  VkSampler lightmapSampler = VK_NULL_HANDLE;

  AllocatedBuffer blockInfoBuffer;
  AllocatedBuffer raymarchBoxBuffer;
  AllocatedBuffer raymarchGridBuffer;
  AllocatedBuffer raymarchMaskBuffer;
  AllocatedBuffer raymarchVoxelBuffer;
  AllocatedBuffer raymarchLightBuffer;
  AllocatedBuffer uniformBuffer;
#ifndef TUFF_NO_OIDN
  NeuralFilter neural;
  AllocatedBuffer oidnBuffer;
#endif

  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSet = VK_NULL_HANDLE;

  // Instanced Entity Graphics Pass resources (allocated only when entities exist in DDA mode)
  bool sampleShading=false;
  uint32_t entityBvhInstances=0;
  bool entityHardwareRT=false;
  AllocatedBuffer entityTreeBuffer;
  VkPipeline entityRayOpaque{}, entityRayAlpha{};
  AllocatedBuffer entityVertexBuffer;
  AllocatedBuffer entityIndexBuffer;
  AllocatedBuffer entityInstanceBuffer;
  AllocatedBuffer entityIndirectBuffer;
  AllocatedImage entityTexImage;
  VkSampler entityTexSampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout entitySeedSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entitySeedPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entitySeedPipeline = VK_NULL_HANDLE;
  VkDescriptorSetLayout entityDrawSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entityDrawPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entityDrawPipeline = VK_NULL_HANDLE;
  VkPipeline entityBlendPipeline = VK_NULL_HANDLE;
  VkPipeline glassSeed{}, glassBackground{}, glassDraw{}, glassSeal{};
  uint32_t stencilLayers = 0;
  VkDescriptorPool entityDescPool = VK_NULL_HANDLE;
  VkDescriptorSet entitySeedSet = VK_NULL_HANDLE;
  VkDescriptorSet entityDrawSet = VK_NULL_HANDLE;
  EntityRenderScene details;
  uint32_t rasterSamples = 1;
  std::vector<uint8_t> straightRgba;
  bool hasMultiDrawIndirect = false;
  uint32_t maxDraws = 1;

  #include "rt_acceleration.inl"

  ~HeadlessCtx() {
    if (device != VK_NULL_HANDLE) {
      vkDeviceWaitIdle(device);
    }
    auto destroyBuf = [&](AllocatedBuffer& b) {
      if (b.buffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, b.buffer, b.allocation);
      }
      b = {};
    };
    auto destroyImg = [&](AllocatedImage& img) {
      if (img.view != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
        vkDestroyImageView(device, img.view, nullptr);
      }
      if (img.image != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, img.image, img.allocation);
      }
      img = {};
    };

    if (device != VK_NULL_HANDLE) {
      if (entityDescPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, entityDescPool, nullptr);
      for (auto pipeline : {glassSeed, glassBackground, glassDraw, glassSeal})
        if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
      if (entityBlendPipeline) vkDestroyPipeline(device, entityBlendPipeline, nullptr);
      if (entityRayOpaque) vkDestroyPipeline(device,entityRayOpaque,nullptr);
      if (entityRayAlpha) vkDestroyPipeline(device,entityRayAlpha,nullptr);
      if (entityDrawPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entityDrawPipeline, nullptr);
      if (entityDrawPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entityDrawPipelineLayout, nullptr);
      if (entityDrawSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entityDrawSetLayout, nullptr);
      if (entitySeedPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entitySeedPipeline, nullptr);
      if (entitySeedPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entitySeedPipelineLayout, nullptr);
      if (entitySeedSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entitySeedSetLayout, nullptr);
      if (entityTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, entityTexSampler, nullptr);
      if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
      for (auto handle : detailDda) if (handle) vkDestroyPipeline(device,handle,nullptr);
      if (singlePipeline) vkDestroyPipeline(device,singlePipeline,nullptr);
      if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
      if (profilePipeline) vkDestroyPipeline(device, profilePipeline, nullptr);
      if (denoisePipeline) vkDestroyPipeline(device, denoisePipeline, nullptr);
      for (auto p : rayProbes) if (p) vkDestroyPipeline(device,p,nullptr);
      releaseStructures(displayAcceleration);
      releaseStructures(entityAcceleration);
      releaseAcceleration();
      if(rtPipeline) vkDestroyPipeline(device,rtPipeline,nullptr);
      if (bouncePipeline) vkDestroyPipeline(device, bouncePipeline, nullptr);
      if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
      if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
      if (blockTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, blockTexSampler, nullptr);
      if (lightmapSampler != VK_NULL_HANDLE) vkDestroySampler(device, lightmapSampler, nullptr);
      if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
      if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
      if (cmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmdPool, nullptr);
    }

    frame.reset();
    destroyImg(entityTexImage);
    destroyBuf(entityIndirectBuffer);
    destroyBuf(entityInstanceBuffer);
    destroyBuf(entityIndexBuffer);
    destroyBuf(entityTreeBuffer);
    destroyBuf(entityVertexBuffer);
    destroyImg(blockTexImage);
    destroyImg(lightmapImage);
#ifndef TUFF_NO_OIDN
    destroyBuf(oidnBuffer);
#endif
    for (auto& buf : pathBuffers) destroyBuf(buf);
    destroyBuf(uniformBuffer);
    destroyBuf(raymarchLightBuffer);
    destroyBuf(raymarchVoxelBuffer);
    destroyBuf(raymarchMaskBuffer);
    destroyBuf(raymarchGridBuffer);
    destroyBuf(raymarchBoxBuffer);
    destroyBuf(blockInfoBuffer);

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
                          std::string& error,
                          std::span<const std::byte> tail = {}) {
    const VkDeviceSize total = byteSize + tail.size_bytes();
    const VkDeviceSize allocBytes = std::max<VkDeviceSize>(total, 64ull);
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
      auto* dst = static_cast<uint8_t*>(staging.info.pMappedData);
      VkDeviceSize written = 0;
      if (srcBytes != nullptr && offset < byteSize) {
        const VkDeviceSize copyLen = std::min<VkDeviceSize>(chunkBytes, byteSize - offset);
        std::memcpy(dst, srcBytes + offset, static_cast<size_t>(copyLen));
        written = copyLen;
      }
      // Append the hierarchy directly in staging, including split chunks.
      // This avoids duplicating or changing the CPU grid used by RT.
      if (written < chunkBytes && offset + written >= byteSize && offset + written < total) {
        const auto n = std::min(chunkBytes-written, total-offset-written);
        std::memcpy(dst+written, tail.data()+(offset+written-byteSize), n);
        written += n;
      }
      if (written < chunkBytes) std::memset(dst+written, 0, chunkBytes-written);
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

  bool uploadStorageBuffer(const void* data, VkDeviceSize byteSize, AllocatedBuffer& outBuf, std::string& error,
                           std::span<const std::byte> tail = {}) {
    return uploadDeviceBuffer(data, byteSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                              outBuf, error, tail);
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

  void prepareLightGrid() {
    // Keep the result across allocation retries and switches between PT backends.
    if (lightGridReady) return;
    lights = buildEmissiveLightGrid(lightPalette,rtWorld);
    coarse = buildCoarseSectionMasks(rtWorld);
    // Binding 17: one pair of words per coarse cell, then the Sobol directions.
    static constexpr uint32_t directions[] = {
#include "sobol_directions.inc"
    };
    static_assert(std::size(directions)==114*32);
    const auto cells = coarse.masks.size();
    coarse.masks.resize(cells+std::size(directions)/2);
    std::memcpy(coarse.masks.data()+cells,directions,sizeof directions);
    lightGridReady = true;
    lightPalette = {};
    if (!supportsRayQuery) rtWorld.clearCpuData();
  }

  bool preparePathBuffers(std::string& error) {
    if (!supportsPaths || !pathCapacity) {
      error = "Path tracing requires 15 compute storage buffer bindings.";
      return false;
    }
    if (pathBuffers[0].buffer) return true;
    prepareLightGrid();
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
      if (!f13.synchronization2 || (graphics && !f13.dynamicRendering)) {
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
      error = "No Vulkan 1.3 compute-capable physical device found.";
      return false;
    }

    supportsPaths = best.props.limits.maxPerStageDescriptorStorageBuffers >= 15 &&
                    best.props.limits.maxDescriptorSetStorageBuffers >= 15;
    limits = best.props.limits;
    physicalDevice = best.pd;
    queueFamily = best.qFamily;
    timestampPeriodNs = best.props.limits.timestampPeriod;
    timestampMask = ~uint64_t(0) >> (64u - best.validBits);
    outGpuName = best.props.deviceName;

    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enable13.synchronization2 = VK_TRUE;
    enable13.dynamicRendering = graphics;
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physicalDevice, &supported);
    hasMultiDrawIndirect = graphics && supported.multiDrawIndirect && supported.drawIndirectFirstInstance;
    maxDraws = std::max(1u, best.props.limits.maxDrawIndirectCount);

    VkPhysicalDeviceFeatures enable10{};
    sampleShading=graphics && supported.sampleRateShading;
    enable10.sampleRateShading=sampleShading;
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
    qpci.queryCount = stageTimestamps ? 3 : 2;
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
        {22, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = bindingCount + 2 + !displayAcceleration.empty();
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
    if (!buildSceneShader(shader, hasFluids, pipeline, error)) return false;
    progress.set(LoadProgress::SinglePipeline);
    if (!buildSceneShader(shader.parent_path()/"raymarch_single.comp.spv", hasFluids, singlePipeline, error)) return false;
    if (profileStages && !buildComputeShader(shader.parent_path() / (shaderClock ? "dda_clock.spv" : "dda_counts.spv"),
                                             hasFluids, profilePipeline, error)) return false;
    hasSceneFluids = hasFluids;
    bounceShader = shader.parent_path() / "pathtrace_parallel.comp.spv";
    return bindComputeBuffers(bindingCount,error);
  }

  // Only scene shaders have a grouped variant. If the driver rejects a
  // variant, the identical packed tree remains usable by the software path.
  std::vector<VkPipeline> displayQueryPipelines;
  bool usesDisplayQuery(VkPipeline handle) const {
    return std::find(displayQueryPipelines.begin(),displayQueryPipelines.end(),handle)!=displayQueryPipelines.end();
  }
  bool buildSceneShader(const std::filesystem::path& path, bool fluids, VkPipeline& result, std::string& error) {
    if (!displayAcceleration.empty()) {
      auto variant=path.parent_path()/("display_"+path.filename().string());
      if (buildComputeShader(variant,fluids,result,error)) {
        displayQueryPipelines.push_back(result);
        std::printf("[DisplayBVH] Ray Query active: %s\n",variant.filename().string().c_str());
        return true;
      }
      std::fprintf(stderr,"[DisplayBVH] Software fallback: %s\n",error.c_str());
      error.clear();
    }
    return buildComputeShader(path,fluids,result,error);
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
    const VkBool32 features[] = {hasFluids ? VK_TRUE : VK_FALSE, skipEmpty ? VK_TRUE : VK_FALSE,
                                 hasAxisModels ? VK_TRUE : VK_FALSE, displayBasePlusOne ? VK_TRUE : VK_FALSE};
    const VkSpecializationMapEntry map[] = {{0u,0u,4u},{1u,4u,4u},{2u,8u,4u},{3u,12u,4u}};
    const VkSpecializationInfo specialization{4u,map,sizeof(features),features};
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
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, displayAcceleration.empty() ? 1u : 2u},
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

    bindComputeDescriptors();
    if (!displayAcceleration.empty()) {
      VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
      as.accelerationStructureCount=1;
      as.pAccelerationStructures=&displayAcceleration.back().handle;
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,&as,descSet,22,0,1,VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
      vkUpdateDescriptorSets(device,1,&w,0,nullptr);
    }
    return true;
  }

  void bindComputeDescriptors() {
    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo depthInfo{frame->entityDepthBuffer.buffer, 0, frame->entityDepthBuffer.size};
    const VkDescriptorBufferInfo outInfo{frame->outPixelBuffer.buffer, 0, frame->outPixelBuffer.size};

    const VkDescriptorBufferInfo profileInfo{frame->profileBuffer.buffer, 0, frame->profileBuffer.size};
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
          {VK_NULL_HANDLE, frame->entityColorMsaa.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
          {VK_NULL_HANDLE, frame->entityDepthMsaa.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
      const VkWriteDescriptorSet detailWrites[] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 20, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[0], nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 21, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[1], nullptr, nullptr}};
      vkUpdateDescriptorSets(device, 2, detailWrites, 0, nullptr);
    }
  }

  bool createAttachments(FrameTargets& dst, std::string& error) {
    const auto width = dst.width, height = dst.height;
    auto createAttachment = [&](VkFormat fmt, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                VkImageAspectFlags aspect, AllocatedImage& outImg) -> bool {
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = fmt;
      ici.extent = {width, height, 1};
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

    if (stencilLayers && !createAttachment(VK_FORMAT_D32_SFLOAT_S8_UINT, VkSampleCountFlagBits(rasterSamples),
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        dst.glassDepthStencil)) {
      std::fprintf(stderr, "Using standard alpha blending: %s\n", error.c_str());
      error.clear();
      stencilLayers=0;
    }
    return createAttachment(VK_FORMAT_R8G8B8A8_UNORM, VkSampleCountFlagBits(rasterSamples),
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, dst.entityColorMsaa) &&
        createAttachment(VK_FORMAT_D32_SFLOAT, VkSampleCountFlagBits(rasterSamples),
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, dst.entityDepthMsaa) &&
        createAttachment(VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, dst.entityResolveImg);
  }

  bool allocateFrame(uint32_t w, uint32_t h, bool graphics, std::string& error) {
    const VkDeviceSize pixels = VkDeviceSize(w)*h;
    const VkDeviceSize profileBytes = ((VkDeviceSize(w)+7)/8)*((VkDeviceSize(h)+7)/8)*sizeof(DdaGroup);
    if (pixels > limits.maxStorageBufferRange/(graphics ? 16 : 4) ||
        (profileStages && profileBytes > limits.maxStorageBufferRange) ||
        (graphics && (w > limits.maxFramebufferWidth || h > limits.maxFramebufferHeight ||
                      w > limits.maxImageDimension2D || h > limits.maxImageDimension2D))) {
      error = "Full frame exceeds Vulkan device limits. Reduce the image dimensions.";
      return false;
    }
    auto next = std::make_unique<FrameTargets>(device, allocator, w, h);
    constexpr auto mapped = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (!createBuffer(pixels*4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, next->outPixelBuffer, error) ||
        !createBuffer(pixels*4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_AUTO,
                      mapped, next->readbackBuffer, error) ||
        !createBuffer(graphics ? pixels*16 : 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, next->entityDepthBuffer, error) ||
        (profileStages && !createBuffer(profileBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VMA_MEMORY_USAGE_AUTO, mapped, next->profileBuffer, error)) ||
        (graphics && !createAttachments(*next, error))) return false;

    // All previous submissions have finished. Rebind before releasing the old images.
    frame.swap(next);
    if (entitySeedSet) bindEntityDescriptors();
    if (descSet) bindComputeDescriptors();
    return true;
  }

  bool growPathHistory(uint32_t pixels, std::string& error) {
    if (pixels <= pathCapacity) return true;
    if (pathBuffers[0].buffer) {
      AllocatedBuffer history{};
      if (!createBuffer(VkDeviceSize(pixels)*32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, history, error)) return false;
      VkDescriptorBufferInfo info{history.buffer,0,history.size};
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 12, 0, 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &info, nullptr};
      vkUpdateDescriptorSets(device,1,&write,0,nullptr);
      vmaDestroyBuffer(allocator,pathBuffers[0].buffer,pathBuffers[0].allocation);
      pathBuffers[0] = history;
    }
    pathCapacity = pixels;
    return true;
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
                                         uint32_t height,
                                         const std::filesystem::path& shaderDir,
                                         std::string& error) {
    if (scene.instances.byteSize() > limits.maxStorageBufferRange) {
      error = "Entity instance buffer exceeds Vulkan storage buffer limits.";
      return false;
    }
    if (scene.useEntityBvh && (scene.entityBatchCount || !scene.alphaParts.empty())) {
      try {
        if (!sampleShading) throw std::runtime_error("Per-sample shading unavailable");
        const bool request=scene.entityHardwareRT && supportsRayQuery;
        std::optional<EntityBvh> built;
        if (request) {
          try {
            built.emplace(scene,limits.maxStorageBufferRange,true);
            if (!buildEntityAcceleration(scene,*built,error)) throw std::runtime_error(error);
          } catch (const std::exception& e) {
            releaseStructures(entityAcceleration);
            std::fprintf(stderr,"[EntityBVH] Software fallback: %s\n",e.what());
            error.clear();
          }
        }
        if (!built) built.emplace(scene,limits.maxStorageBufferRange);
        const auto& tree=*built;
        if (uploadDeviceBuffer(tree.data.data(),tree.data.size()*16,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,VK_ACCESS_2_SHADER_READ_BIT,
                               entityTreeBuffer,error)) {
          entityBvhInstances=tree.instances;
          std::printf("[EntityBVH] %u instances, %zu models, %zu bytes\n",tree.instances,
                      tree.models.size(),tree.data.size()*16);
        } else {
          releaseStructures(entityAcceleration);
          std::fprintf(stderr,"[EntityBVH] Raster fallback: %s\n",error.c_str());
          error.clear();
        }
      } catch (const std::exception& e) {
        std::fprintf(stderr,"[EntityBVH] Raster fallback: %s\n",e.what());
      }
    }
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
                            scene.instances.byteSize(),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT, entityInstanceBuffer, error) ||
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

    VkImageFormatProperties props{};
    if (scene.stencilLayers && (devProps.limits.framebufferStencilSampleCounts & entityMsaaSamples) &&
        vkGetPhysicalDeviceImageFormatProperties(physicalDevice, VK_FORMAT_D32_SFLOAT_S8_UINT,
            VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            0, &props)==VK_SUCCESS && (props.sampleCounts & entityMsaaSamples))
      stencilLayers=scene.stencilLayers;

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

    if (!allocateFrame(width, height, true, error)) return false;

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

    // Premultiplied front-to-back: add each source scaled by remaining visibility.
    auto behind = [](VkPipelineColorBlendAttachmentState& a) {
      a.colorWriteMask=0xf;
      a.blendEnable=VK_TRUE;
      a.srcColorBlendFactor=a.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      a.dstColorBlendFactor=a.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE;
      a.colorBlendOp=a.alphaBlendOp=VK_BLEND_OP_ADD;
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
      if (res==VK_SUCCESS && stencilLayers) {
        // Seed only the opaque depth. Blend the saved background exactly once, last.
        rci.depthAttachmentFormat=rci.stencilAttachmentFormat=VK_FORMAT_D32_SFLOAT_S8_UINT;
        cbAtt.colorWriteMask=0;
        if (vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&gpci,nullptr,&glassSeed)!=VK_SUCCESS)
          stencilLayers=0;
        ds.depthTestEnable=ds.depthWriteEnable=VK_FALSE;
        behind(cbAtt);
        if (stencilLayers && vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&gpci,nullptr,&glassBackground)!=VK_SUCCESS)
          stencilLayers=0;
        // Stamp only saturated samples at the near plane for hierarchical depth rejection.
        gpci.stageCount=1; // no fragment shader or colour writes
        cbAtt={};
        ds.depthTestEnable=ds.depthWriteEnable=ds.stencilTestEnable=VK_TRUE;
        ds.depthCompareOp=VK_COMPARE_OP_ALWAYS;
        ds.front={VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,
                  VK_COMPARE_OP_EQUAL,0xff,0,stencilLayers};
        ds.back=ds.front;
        if (stencilLayers && vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&gpci,nullptr,&glassSeal)!=VK_SUCCESS)
          glassSeal=VK_NULL_HANDLE;
      }
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entitySeed) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 4b. Instanced Entity Draw pipeline
    {
      const VkDescriptorSetLayoutBinding drawB[8] = {
          {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {7, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dslci.bindingCount = entityAcceleration.empty() ? 7 : 8;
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
      VkResult res = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &entityDrawPipeline);
      if (res==VK_SUCCESS && !scene.alphaParts.empty()) {
        // Reuse the exact vertex layout, texture sets and MSAA attachments.
        // Seeded depth rejects hidden layers, but glass never occludes glass.
        ds.depthWriteEnable=VK_FALSE;
        cbAtt.blendEnable=VK_TRUE;
        cbAtt.srcColorBlendFactor=VK_BLEND_FACTOR_SRC_ALPHA;
        cbAtt.dstColorBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cbAtt.colorBlendOp=VK_BLEND_OP_ADD;
        cbAtt.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE;
        cbAtt.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cbAtt.alphaBlendOp=VK_BLEND_OP_ADD;
        res=vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&gpci,nullptr,&entityBlendPipeline);
      }
      if (res==VK_SUCCESS && entityBvhInstances) {
        auto createRayPipelines=[&](const char* shader) {
          VkShaderModule screen{}, trace{};
          bool ok=loadShaderMod("entity_seed.vert.spv",screen) && loadShaderMod(shader,trace);
          if (ok) {
            auto ray=gpci;
            auto rayStages=std::array{stages[0],stages[1]};
            rayStages[0].module=screen;
            rayStages[1].module=trace;
            // The opaque prepass must not read a depth guide that DDA has
            // yet to produce. Specialize away all transparent traversal there.
            const VkSpecializationMapEntry entry{0,0,sizeof(VkBool32)};
            VkBool32 translucent=VK_TRUE;
            const VkSpecializationInfo spec{1,&entry,sizeof(translucent),&translucent};
            rayStages[1].pSpecializationInfo=&spec;
            ray.pStages=rayStages.data();
            VkPipelineVertexInputStateCreateInfo empty{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            ray.pVertexInputState=&empty;
            auto samples=ms;
            samples.sampleShadingEnable=VK_TRUE;
            samples.minSampleShading=1.f;
            ray.pMultisampleState=&samples;
            // Both ray pipelines output the same per-sample colour and reverse
            // depth as the mesh passes, including tiles and orthographic views.
            if (!scene.alphaParts.empty())
              ok=vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&ray,nullptr,&entityRayAlpha)==VK_SUCCESS;
            translucent=VK_FALSE;
            auto depth=ds;
            depth.depthWriteEnable=VK_TRUE;
            ray.pDepthStencilState=&depth;
            auto opaque=cbAtt;
            opaque.blendEnable=VK_FALSE;
            auto color=cb;
            color.pAttachments=&opaque;
            ray.pColorBlendState=&color;
            if (ok && scene.entityBatchCount)
              ok=vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&ray,nullptr,&entityRayOpaque)==VK_SUCCESS;
          }
          if (screen) vkDestroyShaderModule(device,screen,nullptr);
          if (trace) vkDestroyShaderModule(device,trace,nullptr);
          if (!ok) {
            if (entityRayAlpha) vkDestroyPipeline(device,entityRayAlpha,nullptr);
            if (entityRayOpaque) vkDestroyPipeline(device,entityRayOpaque,nullptr);
            entityRayAlpha=entityRayOpaque=VK_NULL_HANDLE;
          }
          return ok;
        };
        if (!entityAcceleration.empty()) {
          entityHardwareRT=createRayPipelines("entity_query.frag.spv");
          if (entityHardwareRT) std::puts("[EntityBVH] Vulkan Ray Query active");
          else {
            std::fprintf(stderr,"[EntityBVH] Software fallback: hardware pipeline unavailable %s\n",error.c_str());
            error.clear();
          }
        }
        if (!entityHardwareRT && !createRayPipelines("entity_bvh.frag.spv")) {
          std::fprintf(stderr,"[EntityBVH] Raster fallback: pipeline creation failed %s\n",error.c_str());
          entityBvhInstances=0;
          error.clear();
        }
      }
      if (res==VK_SUCCESS && stencilLayers) {
        VkShaderModule early{};
        if (loadShaderMod("entity_glass.frag.spv",early)) {
          stages[1].module=early;
          rci.depthAttachmentFormat=rci.stencilAttachmentFormat=VK_FORMAT_D32_SFLOAT_S8_UINT;
          rs.cullMode=VK_CULL_MODE_BACK_BIT;
          ds.stencilTestEnable=VK_TRUE;
          // reference > stored. Increment only on depth AND stencil pass.
          ds.front={VK_STENCIL_OP_KEEP,VK_STENCIL_OP_INCREMENT_AND_CLAMP,VK_STENCIL_OP_KEEP,
                    VK_COMPARE_OP_GREATER,0xff,0xff,stencilLayers};
          ds.back=ds.front;
          behind(cbAtt);
          if (vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&gpci,nullptr,&glassDraw)!=VK_SUCCESS)
            stencilLayers=0;
          vkDestroyShaderModule(device,early,nullptr);
        } else {
          std::fprintf(stderr, "Using standard alpha blending: %s\n", error.c_str());
          error.clear();
          stencilLayers=0;
        }
        if (stencilLayers) std::printf("[Raster] Early stencil cutoff: %u layers/sample\n",stencilLayers);
      }
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entityDraw) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 5. Allocate & write descriptor sets
    const VkDescriptorPoolSize poolSizes[4] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 2;
    dpci.poolSizeCount = entityAcceleration.empty() ? 3 : 4;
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

    bindEntityDescriptors();
    return true;
  }

  void bindEntityDescriptors() {
    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo pxInfo{frame->outPixelBuffer.buffer, 0, frame->outPixelBuffer.size};
    const VkDescriptorBufferInfo depInfo{frame->entityDepthBuffer.buffer, 0, frame->entityDepthBuffer.size};
    const VkDescriptorBufferInfo instInfo{entityInstanceBuffer.buffer, 0, entityInstanceBuffer.size};
    const VkDescriptorImageInfo entTexInfo{entityTexSampler, entityTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo blkTexInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    const VkDescriptorBufferInfo treeInfo=entityBvhInstances ?
        VkDescriptorBufferInfo{entityTreeBuffer.buffer,0,entityTreeBuffer.size} : instInfo;
    const VkWriteDescriptorSet writes[] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &treeInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &pxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &instInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &entTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &blkTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
    };
    vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);
    if (!entityAcceleration.empty()) {
      VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
      as.accelerationStructureCount=1;
      as.pAccelerationStructures=&entityAcceleration.back().handle;
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,&as,entityDrawSet,7,0,1,
                                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
      vkUpdateDescriptorSets(device,1,&write,0,nullptr);
    }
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

struct GpuRaymarch::Impl : HeadlessCtx {
  SnapshotPushConstants grid{};
  uint32_t mediumBasePlusOne = 0;
  FrameUniforms previousView{};
  uint32_t previousFlags = 0, previousFirst = 0, previousLast = 0;
  bool historyValid = false, entityCacheValid = false, guidesValid = false;
  bool hasBrickLights = false;
};

GpuRaymarch::GpuRaymarch() = default;
GpuRaymarch::~GpuRaymarch() = default;
void GpuRaymarch::release() { impl_.reset(); }

bool GpuRaymarch::lightGridReady() const {
  return impl_ && impl_->lightGridReady;
}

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
  if (!impl_->buildSceneShader(shader,impl_->hasSceneFluids,pipeline,error)) return false;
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

bool GpuRaymarch::upload(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    HeadlessSnapshotStats& outStats,
    std::string& outError, EntityRenderScene* details, LoadProgress progress, dda::RenderTimings* timings) {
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
  tuff::render::StageClock timer;
  ctx.profileStages = cfg.profileStages;
  ctx.stageTimestamps = cfg.profileStages || timings;
  if (cfg.smallerSubmissions) {
    ctx.triangleBudget /= 4;
    ctx.instanceBudget /= 4;
  }
  const bool graphics = details && !details->empty();
  progress.set(LoadProgress::Device);
  if (!ctx.initComputeDevice(outStats.gpuName, outError, graphics)) {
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

  if (timings) timings->deviceMs=timer.lap();
  progress.set(LoadProgress::Textures);
  if (!ctx.uploadTextures(assets, lightmapRgba, outError)) {
    return false;
  }

  if (timings) timings->texturesMs=timer.lap();
  progress.set(LoadProgress::Voxels);
  const bool hasBrickLights = !rmWorld.brickLights.empty();
  {
    // DDA and PT use corners 0, 1 and 3. Retain the full original mesh for
    // CPU traversal, instanced blocks and hardware acceleration structures.
    std::vector<BakedQuadGpu> planes;
    for (const auto& block : assets.blockInfos) {
      if (!(block.meta & kBlockFlagAxisModel) || !block.bakedQuadCount) continue;
      if (planes.empty()) planes = assets.bakedQuads;
      for (uint32_t i = 0; i < block.bakedQuadCount; ++i)
        packAxisPlane(planes[block.bakedQuadOffset + i]);
    }
    ctx.hasAxisModels = !planes.empty();
    const auto& quads = ctx.hasAxisModels ? planes : assets.bakedQuads;
    if (!ctx.uploadStorageBuffer(quads.data(), VkDeviceSize(quads.size()) * sizeof(BakedQuadGpu),
                                 ctx.raymarchBoxBuffer, outError)) return false;
  }
  const auto& grid = rmWorld.sectionGrid;
  {
    auto skips = buildSectionSkips(rmWorld);
    ctx.skipEmpty = (grid.size() + skips.size()) * sizeof(int32_t) <= ctx.limits.maxStorageBufferRange
                    && useSectionSkips(skips);
    if (!ctx.skipEmpty) skips.clear();
    if (!ctx.uploadStorageBuffer(grid.data(), VkDeviceSize(grid.size()) * sizeof(int32_t),
                                 ctx.raymarchGridBuffer, outError, std::as_bytes(std::span(skips)))) return false;
  }
  {
    const auto& meta = rmWorld.brickMeta;
    std::vector<MediumMasks> masks;
    if ((meta.size() + grid.size()) * sizeof(RaymarchBrickMeta) <= ctx.limits.maxStorageBufferRange)
      masks = buildMediumMasks(rmWorld, assets.blockInfos);
    ctx.mediumBasePlusOne = masks.empty() ? 0u : uint32_t(meta.size() + 1);
    if (!ctx.uploadStorageBuffer(meta.data(), VkDeviceSize(meta.size()) * sizeof(RaymarchBrickMeta),
                                 ctx.raymarchMaskBuffer, outError, std::as_bytes(std::span(masks)))) return false;
  }
  std::vector<uint32_t> displayData;
  if (details && !details->displays.empty()) {
    displayData=buildDisplayBvh(details->displays);
    if (details->entityHardwareRT && ctx.supportsRayQuery) {
      const auto originalSize=displayData.size();
      const auto capacity=ctx.limits.maxStorageBufferRange/sizeof(uint32_t);
      try {
        if (rmWorld.brickVoxels.size()>=capacity ||
            !ctx.buildDisplayAcceleration(displayData,capacity-rmWorld.brickVoxels.size(),outError))
          throw std::runtime_error(outError);
      } catch (const std::exception& ex) {
        std::fprintf(stderr,"[DisplayBVH] Software fallback: %s\n",ex.what());
        ctx.releaseStructures(ctx.displayAcceleration);
        displayData.resize(originalSize);
        displayData[0]=0;
        outError.clear();
      }
    }
    if ((rmWorld.brickVoxels.size()+displayData.size())*4>ctx.limits.maxStorageBufferRange) {
      outError="Translucent displays exceed the GPU storage buffer limit.";
      return false;
    }
    ctx.displayBasePlusOne=uint32_t(rmWorld.brickVoxels.size()+1);
    std::vector<TranslucentDisplay>().swap(details->displays);
  }
  if (!ctx.uploadStorageBuffer(assets.blockInfos.data(),
                               VkDeviceSize(assets.blockInfos.size()) * sizeof(BlockRenderInfo),
                               ctx.blockInfoBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickVoxels.data(),
                               VkDeviceSize(rmWorld.brickVoxels.size()) * sizeof(uint32_t),
                               ctx.raymarchVoxelBuffer, outError, std::as_bytes(std::span(displayData))) ||
      !ctx.uploadStorageBuffer(rmWorld.brickLights.empty() ? nullptr : rmWorld.brickLights.data(),
                               VkDeviceSize(rmWorld.brickLights.size()) * sizeof(uint32_t),
                               ctx.raymarchLightBuffer, outError)) {
    return false;
  }
  ctx.grid = {rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ, 1024u};
  if (ctx.supportsPaths && cfg.allowPathTracing) {
    progress.set(LoadProgress::Lighting);
    ctx.lightPalette = prepareEmissivePalette(assets);
    ctx.pathCapacity = uint32_t(std::min<uint64_t>(uint64_t(cfg.width)*cfg.height, ctx.limits.maxStorageBufferRange/32));
    // Software PT and hardware acceleration share one packed voxel grid.
    // Per-voxel light samples already live on the GPU and aren't needed here.
    std::vector<uint32_t>().swap(rmWorld.brickLights);
    ctx.rtWorld = std::move(rmWorld);
    if (ctx.supportsRayQuery) {
      ctx.rtBlocks = assets.blockInfos;
      ctx.rtQuads = assets.bakedQuads;
    }
  }
  rmWorld.clearCpuData();
  ctx.hasBrickLights = hasBrickLights;

  outStats.shaderClock = ctx.shaderClock;
  if (!ctx.createBuffer(sizeof(FrameUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.uniformBuffer, outError)) return false;
  if (!graphics && !ctx.allocateFrame(cfg.width, cfg.height, false, outError)) return false;
  if (timings) timings->voxelsMs=timer.lap();
  if (graphics) {
    progress.set(LoadProgress::Graphics);
    const auto dir = resolveSnapshotShaderPath(cfg.shaderDir).parent_path();
    if (!ctx.createEntityResourcesAndPipelines(*details, cfg.width, cfg.height, dir, outError))
      return false;
    details->clearCpuData();
    ctx.details = std::move(*details);
  }
  if (timings && graphics) timings->graphicsMs=timer.lap();
  progress.set(LoadProgress::Pipeline);
  if (!ctx.createComputePipeline(cfg.shaderDir, assets.hasFluids, outError, progress)) {
    return false;
  }

  if (timings) timings->pipelinesMs=timer.lap();
  const auto uploadEnd = std::chrono::steady_clock::now();
  outStats.uploadMs = std::chrono::duration<double, std::milli>(uploadEnd - uploadStart).count();
  outStats.rayQueryAvailable=ctx.supportsRayQuery && cfg.allowPathTracing;
  outStats.displayRayGroups=ctx.usesDisplayQuery(ctx.singlePipeline) ? ctx.displayGroups : 0;
  outStats.entityHardwareRT=ctx.entityHardwareRT || outStats.displayRayGroups;
  outStats.entityBvhInstances=ctx.entityBvhInstances;
  outStats.vramUsedMB = ctx.queryDeviceLocalUsedMB();

  return true;
}

bool GpuRaymarch::draw(const HeadlessSnapshotConfig& cfg, const SnapshotView& view,
                       HeadlessSnapshotStats& outStats, std::string& outError,
                       const uint8_t** pixels) {
  if (!pixels || !impl_ || !impl_->pipeline || !cfg.width || !cfg.height) {
    outError = "Invalid render dimensions or uninitialized GPU scene.";
    return false;
  }
  auto& ctx = *impl_;
  const VkDeviceSize pixelCount = VkDeviceSize(cfg.width)*cfg.height;
  if (cfg.rayTracing && pixelCount > ctx.limits.maxStorageBufferRange/32) {
    outError = "Full-frame path history exceeds Vulkan storage limits. Reduce the image dimensions.";
    return false;
  }
  if (cfg.width > ctx.frame->width || cfg.height > ctx.frame->height) {
    if (!ctx.allocateFrame(cfg.width,cfg.height,ctx.entityDrawSet != VK_NULL_HANDLE,outError)) return false;
    ctx.historyValid = ctx.entityCacheValid = ctx.guidesValid = false;
  }
  const auto* entityScene = &ctx.details;
  const uint32_t firstBatch = cfg.showEntities ? 0u : entityScene->entityBatchCount;
  const uint32_t lastBatch = cfg.showSigns ? uint32_t(entityScene->batches.size())
                                           : entityScene->entityBatchCount + entityScene->blockBatchCount;
  const bool drawAlpha=cfg.showEntities && !entityScene->alphaParts.empty();
  const bool traceEntities=cfg.showEntities && ctx.entityBvhInstances;
  const bool drawOpaque=lastBatch>firstBatch;
  const bool drawDetails=drawOpaque || drawAlpha;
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
      (cfg.rayTracing && cfg.hardwareRT ? 8192u : 0u) |
      (drawAlpha && !cfg.rayTracing ? 65536u : 0u);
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
    if (pixelCount > ctx.pathCapacity && ctx.pathCapacity) {
      if (!ctx.growPathHistory(uint32_t(pixelCount),outError)) return false;
      ctx.historyValid = ctx.guidesValid = false;
    }
    if (!prepareRayTracing(outError,cfg.hardwareRT)) return false;
    outStats.rtTriangles=ctx.rtTriangles;
    outStats.rtMeshMs=ctx.rtMeshMs;
    outStats.rtBuildMs=ctx.rtBuildMs;
    outStats.rtResident=ctx.rtResident;
    outStats.rtPeak=ctx.rtPeak;
  }
  if (cfg.profileGroups && (!ctx.profilePipeline || clampedSsaa != 1 ||
                            profileCount*sizeof(DdaGroup) > ctx.frame->profileBuffer.size)) {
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
  ubo.camSec[3] = cfg.showEntities ? int32_t(ctx.displayBasePlusOne) : 0;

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
  if (!cfg.rayTracing) {
    // DDA reuses two path-tracing slots. Include them in the history key.
    ubo.maxMeshletsPerBin[3] = ctx.mediumBasePlusOne;
    if (cfg.volumetricTranslucent)
      ubo.maxMeshletsPerBin[2] = std::bit_cast<uint32_t>(cfg.mediumAbsorption());
  }
  // The caller requests history, but a resize, export, or change in visibility,
  // lighting or camera invalidates both the voxel accumulation and MSAA cache.
  const bool fineDda = !cfg.rayTracing && !cfg.canvasWidth && !cfg.canvasHeight &&
                       cfg.historySamples!=0 && clampedSsaa==2;
  const bool preview = (cfg.rayTracing || fineDda ||
                                  (!cfg.canvasWidth && !cfg.canvasHeight && clampedSsaa == 1));
  const bool sameView = preview && ctx.historyValid &&
      ctx.previousFlags == pcFlags && ctx.previousFirst == firstBatch && ctx.previousLast == lastBatch &&
      std::memcmp(&ctx.previousView, &ubo, sizeof(ubo)) == 0;
  const bool history = sameView && cfg.historySamples != 0;
  if (cfg.accumulateOnly && (!cfg.rayTracing || cfg.denoiseStrength>0 || cfg.countPathRays)) {
    outError = "Accumulation requires a single unfiltered path tracing tile.";
    return false;
  }
  // A composited attachment cannot be reused as an opaque depth prepass.
  const bool reuseEntities = drawOpaque && !drawAlpha && sameView && ctx.entityCacheValid;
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

  const uint32_t viewFlags = pcFlags | (view.orthographic ? 8u : 0u);
#ifndef TUFF_NO_OIDN
  if (cfg.profileGroups && ctx.oidnBuffer.buffer) ctx.bindScratch(ctx.frame->profileBuffer);
#endif
  VkPipeline pipeline = cfg.profileGroups ? ctx.profilePipeline : (clampedSsaa==1 ? ctx.singlePipeline : ctx.pipeline);
  // DDA reads the nearest entity sample as the end of each ray. Path tracing
  // still uses its own guide depth followed by the seeded raster pass.
  const bool prepass = drawOpaque && !cfg.rayTracing;
  const bool postpass = drawAlpha || (drawOpaque && cfg.rayTracing);
  if (prepass) {
    auto& detail = ctx.detailDda[cfg.profileGroups ? 2 : clampedSsaa==1 ? 0 : 1];
    const auto* name = cfg.profileGroups ? (ctx.shaderClock ? "dda_clock_entities.spv" : "dda_counts_entities.spv")
                      : clampedSsaa==1 ? "dda_entities_single.spv" : "dda_entities_multi.spv";
    if (!detail) {
      const auto path=ctx.bounceShader.parent_path()/name;
      if (cfg.profileGroups ? !ctx.buildComputeShader(path,ctx.hasSceneFluids,detail,outError)
                            : !ctx.buildSceneShader(path,ctx.hasSceneFluids,detail,outError)) return false;
    }
    pipeline = detail;
  }
  if (cfg.rayTracing) pipeline = cfg.hardwareRT ? ctx.rtPipeline : ctx.bouncePipeline;
  if (cfg.rayTracing && cfg.countPathRays) {
    if (drawDetails || cfg.denoiseStrength>0 || clampedSsaa!=1) {
      outError="Ray probes require one unfiltered megakernel sample without entities.";return false;
    }
    auto& probe=ctx.rayProbes[cfg.hardwareRT];
    const auto path=ctx.bounceShader.parent_path()/(cfg.hardwareRT ? "count_query.comp.spv" : "count_dda.comp.spv");
    if (!probe && !ctx.buildComputeShader(path,ctx.hasSceneFluids,probe,outError)) return false;
    pipeline=probe;
  }
  double gpuMs = 0.0;
  outStats.computeSubmits = outStats.entitySubmits = 0;
  outStats.oidnMs = 0;
  outStats.oidnBackend.clear();
  outStats.peakSubmitMs = 0;
  outStats.ddaMs = outStats.graphicsMs = outStats.readbackMs = 0;
  outStats.entityTriangles = 0;
  outStats.displayRayGroups=cfg.showEntities && ctx.usesDisplayQuery(pipeline) ? ctx.displayGroups : 0;
  outStats.entityHardwareRT=(traceEntities && ctx.entityHardwareRT) || outStats.displayRayGroups;
  outStats.entityBvhInstances = traceEntities ? ctx.entityBvhInstances : 0;
  outStats.reusedEntities = reuseEntities;
  // Start each stage at its conservative budget. Only combine adjacent work
  // after a completed submission gives us a timing for this frame and GPU.
  // Recovery and fixed-budget probes keep the original fence boundaries.
  double lastSubmitMs = 0;
  auto nextScale = [&](uint32_t scale, uint32_t limit) {
    if (cfg.smallerSubmissions || cfg.benchmarkPathBudget || cfg.countPathRays ||
        !(lastSubmitMs > 0)) return 1u;
    if (lastSubmitMs < 6.) return std::min(limit, scale * 2);
    if (lastSubmitMs > 16.) return std::max(1u, scale / 2);
    return scale;
  };
  auto beginWork = [&]() {
    if (cfg.cancel && cfg.cancel->load(std::memory_order_relaxed)) {
      outError.clear();
      return false;
    }
    if (!ctx.beginCmd(outError)) return false;
    vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, ctx.stageTimestamps ? 3 : 2);
    vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
    return true;
  };
  auto finishWork = [&](const char* stage, bool graphics, bool readback = false) {
    const uint32_t end = ctx.stageTimestamps && readback ? 2u : 1u;
    vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.queryPool, end);
    if (!ctx.submitAndWait(outError)) {
      outError = std::string(stage) + " " + std::to_string(cfg.width) + "x" +
          std::to_string(cfg.height) + " spp=" + std::to_string(clampedSsaa*clampedSsaa) +
          " pass=" + std::to_string(cfg.historySamples+1) + " " + outError;
      return false;
    }
    lastSubmitMs = 0;
    uint64_t ts[3]{};
    if (vkGetQueryPoolResults(ctx.device,ctx.queryPool,0,end+1,sizeof(ts),ts,sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
      const double scale = double(ctx.timestampPeriodNs)*1e-6;
      const double ms = double((ts[end]-ts[0]) & ctx.timestampMask)*scale;
      if (ctx.stageTimestamps) {
        (graphics ? outStats.graphicsMs : outStats.ddaMs) += double((ts[1]-ts[0]) & ctx.timestampMask)*scale;
        if (readback) outStats.readbackMs += double((ts[2]-ts[1]) & ctx.timestampMask)*scale;
      }
      lastSubmitMs = ms;
      gpuMs += ms;
      outStats.peakSubmitMs = std::max(outStats.peakSubmitMs,ms);
    } else if (ctx.stageTimestamps) {
      outError = "GPU profiling timestamp retrieval failed";
      return false;
    }
    return true;
  };

  {
    const uint32_t groupsY = (cfg.height + 7u) / 8u;
    const VkDeviceSize frameBytes = pixelCount * 4;
    auto pc = ctx.grid;
    // Presentation does not participate in the history key. Preserve bit 32
    // even on skipped frames: the first pass still writes the guide depth.
    pc.flags = viewFlags | (cfg.accumulateOnly ? 16384u : 0u) | (fineDda && history ? 4096u : 0u);
    pc.width = cfg.width;
    pc.height = cfg.height;
    pc.ssaa = clampedSsaa;
    pc.pad0 = 0;
    // DispatchBase preserves global pixel and history indices. Path tracing
    // retains its own sample budget because per-ray cost varies widely.
    const uint32_t sampleBudget = cfg.rayTracing && cfg.benchmarkPathBudget && !cfg.smallerSubmissions
        ? std::min(196608u,cfg.benchmarkPathBudget) : (cfg.rayTracing ? (cfg.smallerSubmissions ? 16u : 64u) : (cfg.smallerSubmissions ? 64u : 512u))*1024u;
#ifndef TUFF_NO_OIDN
    const bool denoise = cfg.rayTracing && cfg.denoiseStrength > 0;
#else
    constexpr bool denoise = false;
#endif
    // Sort only translucent instances. Preserve the original immutable
    // placement buffer, coalescing adjacent instances into instanced draws.
    const bool frontToBack=drawAlpha && !cfg.slice.enabled && !traceEntities && ctx.stencilLayers && (!cfg.rayTracing || !drawOpaque);
    uint32_t reverseEnd=0;
    std::vector<EntityDrawBatch> alphaBatches;
    if (drawAlpha && !traceEntities) {
      struct Key { double depth; uint32_t index; };
      std::vector<Key> order;
      order.reserve(entityScene->alphaParts.size());
      const auto& n=entityScene->alphaPlaneNormal;
      const glm::dvec3 plane(n[0],n[1],n[2]), forward(fwd);
      const bool parallel=glm::dot(plane,plane)>.5;
      const glm::dvec3 camera(view.camera.x-entityScene->originX,
                              view.camera.y-entityScene->originY,
                              view.camera.z-entityScene->originZ);
      const double eye=glm::dot(plane,camera);
      const double sign=glm::dot(plane,forward)>=0. ? 1. : -1.;
      for (uint32_t i=0;i<entityScene->alphaParts.size();++i) {
        const auto& p=entityScene->alphaParts[i];
        const glm::dvec3 center(p.x,p.y,p.z);
        double d=glm::dot(forward,center);
        if (parallel) {
          // Either side can be visible when the eye is between two sheets.
          const double planeOffset=glm::dot(plane,center);
          d=view.orthographic ? sign*planeOffset : std::abs(planeOffset-eye);
        }
        if (std::isfinite(d)) order.push_back({d,i});
      }
      std::stable_sort(order.begin(),order.end(),[](const Key& a,const Key& b){return a.depth>b.depth;});
      if (frontToBack) std::reverse(order.begin(),order.end());
      // Keep descending runs instanced without rewriting the scene's placement buffer.
      if (order.size()>1 && order.front().index>order.back().index)
        reverseEnd=entityScene->firstAlpha+uint32_t(entityScene->alphaParts.size());
      for (auto key:order) {
        const auto id=entityScene->alphaParts[key.index].templateId;
        const uint32_t actual=entityScene->firstAlpha+key.index;
        const uint32_t instance=reverseEnd ? reverseEnd-1u-actual : actual;
        if (!alphaBatches.empty()) {
          auto& prev=alphaBatches.back();
          if (prev.templateId==id && prev.firstInstance+prev.instanceCount==instance &&
              prev.instanceCount<512u) {
            ++prev.instanceCount;
            continue;
          }
        }
        alphaBatches.push_back({id,instance,1u});
      }
    }
    auto rasterize = [&](bool seeded) -> bool {
      const bool stencil=seeded && frontToBack;
      auto& depthImage=stencil ? ctx.frame->glassDepthStencil : ctx.frame->entityDepthMsaa;
      if (!beginWork()) return false;
      if (seeded) {
        cmdBufferBarrier(ctx.cmd, ctx.frame->outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        cmdBufferBarrier(ctx.cmd, ctx.frame->entityDepthBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
      }
      // Continue the same multisample attachments between bounded draws.
      // No intermediate resolve: every sample retains its color and depth.
      const uint32_t beginBatch=(seeded && !cfg.rayTracing) ? lastBatch : firstBatch;
      // Each ray draw replaces its entire instance range. Keep fixed block
      // details and signs in their original raster batches.
      const uint32_t alphaCount=traceEntities ? uint32_t(drawAlpha) : uint32_t(alphaBatches.size());
      const uint32_t endBatch=lastBatch+(seeded ? alphaCount : 0u);
      auto batchAt=[&](uint32_t i)->const EntityDrawBatch& {
        return i<lastBatch ? entityScene->batches[i] : alphaBatches[i-lastBatch];
      };
      uint32_t first = beginBatch, rayY=0;
      uint32_t drawScale = 1;
      do {
        const bool seed = first==beginBatch && !rayY;
        const bool blend = first>=lastBatch;
        const bool load = !seed || reuseEntities;
        uint32_t last = first, instances = 0;
        uint64_t triangles = 0;
        const bool rayDraw=traceEntities && (blend || first<entityScene->entityBatchCount);
        uint32_t rayEnd=0;
        if (!reuseEntities && rayDraw) {
          // Limit long ray submissions by sample count. Scissors restrict
          // traversal only; the seed and final resolve still cover the tile.
          const auto budget=cfg.smallerSubmissions ? 65536u : 524288u;
          const auto rows=std::max(1u,budget/(cfg.width*ctx.rasterSamples));
          rayEnd=std::min(cfg.height,rayY+rows*drawScale);
          if (rayEnd==cfg.height) last=blend ? endBatch : entityScene->entityBatchCount;
        } else if (!reuseEntities) {
          while (last < endBatch && (last>=lastBatch)==blend) {
            const auto& batch = batchAt(last);
            const auto& mesh = entityScene->templates[batch.templateId];
            const uint64_t cost = uint64_t(mesh.indexCount/3)*batch.instanceCount;
            if (last>first && (triangles+cost > ctx.triangleBudget * drawScale ||
                               instances+batch.instanceCount > (blend ? 512u : ctx.instanceBudget) * drawScale ||
                               last-first >= ctx.maxDraws)) break;
            triangles += cost;
            instances += batch.instanceCount;
            ++last;
          }
        }
        const bool resolve = reuseEntities || last==endBatch;
        if (!reuseEntities) ++outStats.entitySubmits;
        outStats.entityTriangles += triangles;
        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        constexpr auto depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        cmdImageBarrier(ctx.cmd,ctx.frame->entityColorMsaa.image,load ? colorLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                        colorLayout,colorStage,load ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : 0,
                        colorStage,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
                        1,1,VK_IMAGE_ASPECT_COLOR_BIT);
        cmdImageBarrier(ctx.cmd,depthImage.image,load ? depthLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                        depthLayout,depthStage,load ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0,
                        depthStage,VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,1,1,
                        stencil ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
        if (resolve && seeded)
          cmdImageBarrier(ctx.cmd,ctx.frame->entityResolveImg.image,VK_IMAGE_LAYOUT_UNDEFINED,colorLayout,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,0,colorStage,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          1,1,VK_IMAGE_ASPECT_COLOR_BIT);
        VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAtt.imageView = ctx.frame->entityColorMsaa.view;
        colorAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtt.resolveMode = resolve && seeded ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE;
        colorAtt.resolveImageView = resolve && seeded ? ctx.frame->entityResolveImg.view : VK_NULL_HANDLE;
        colorAtt.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtt.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtt.storeOp = (!seeded || !resolve || preview) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;

        VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depthAtt.imageView = depthImage.view;
        depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAtt.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAtt.storeOp = (!seeded || !resolve || preview) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {cfg.width, cfg.height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &colorAtt;
        ri.pDepthAttachment = &depthAtt;
        if (stencil) ri.pStencilAttachment = &depthAtt;
        vkCmdBeginRendering(ctx.cmd, &ri);

        const VkViewport vp{0.0f, 0.0f, static_cast<float>(cfg.width), static_cast<float>(cfg.height), 0.0f, 1.0f};
        const VkRect2D sc{{0, 0}, {cfg.width, cfg.height}};
        vkCmdSetViewport(ctx.cmd, 0, 1, &vp);
        vkCmdSetScissor(ctx.cmd, 0, 1, &sc);

        auto drawSeed = [&](VkPipeline pipeline) {
          const EntitySeedPC seedPc{cfg.width, cfg.height};
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entitySeedPipelineLayout, 0, 1, &ctx.entitySeedSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entitySeedPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(seedPc), &seedPc);
          vkCmdDraw(ctx.cmd, 3u, 1u, 0u, 0u);
        };
        if (seed && seeded) drawSeed(stencil ? ctx.glassSeed : ctx.entitySeedPipeline);
        if (!reuseEntities) {
          // 2) Hardware-instanced draw of this range of entity templates
          const EntityDrawPC drawPc{
              {static_cast<float>(entityScene->originX - view.camera.x),
               static_cast<float>(entityScene->originY - view.camera.y),
               static_cast<float>(entityScene->originZ - view.camera.z)},
              cfg.width,
              1.0f,
              0.0f,
              cfg.height,
              viewFlags,
              blend ? reverseEnd : 0u,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            rayDraw ? (blend ? ctx.entityRayAlpha : ctx.entityRayOpaque) : stencil ? ctx.glassDraw :
                            (blend ? ctx.entityBlendPipeline : ctx.entityDrawPipeline));
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entityDrawPipelineLayout, 0, 1, &ctx.entityDrawSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entityDrawPipelineLayout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(drawPc), &drawPc);
          const VkDeviceSize vOff = 0;
          vkCmdBindVertexBuffers(ctx.cmd, 0, 1, &ctx.entityVertexBuffer.buffer, &vOff);
          vkCmdBindIndexBuffer(ctx.cmd, ctx.entityIndexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);
          if (rayDraw) {
            const VkRect2D stripe{{0,int32_t(rayY)},{cfg.width,rayEnd-rayY}};
            vkCmdSetScissor(ctx.cmd,0,1,&stripe);
            vkCmdDraw(ctx.cmd,3,1,0,0);
            rayY=rayEnd==cfg.height ? 0u : rayEnd;
          } else if (!blend && ctx.hasMultiDrawIndirect) {
            vkCmdDrawIndexedIndirect(ctx.cmd,ctx.entityIndirectBuffer.buffer,
                                     VkDeviceSize(first)*sizeof(VkDrawIndexedIndirectCommand),
                                     last-first,sizeof(VkDrawIndexedIndirectCommand));
          } else {
            for (uint32_t b=first; b<last; ++b) {
              const auto& batch = batchAt(b);
              const auto& tpl = entityScene->templates[batch.templateId];
              vkCmdDrawIndexed(ctx.cmd,tpl.indexCount,batch.instanceCount,tpl.indexOffset,
                               int32_t(tpl.vertexOffset),batch.firstInstance);
            }
          }
        }
        if (stencil && !resolve && ctx.glassSeal) {
          VkViewport nearPlane=vp;
          nearPlane.minDepth=1.f;
          vkCmdSetViewport(ctx.cmd,0,1,&nearPlane);
          vkCmdBindPipeline(ctx.cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,ctx.glassSeal);
          vkCmdDraw(ctx.cmd,3,1,0,0);
        }
        if (stencil && resolve) drawSeed(ctx.glassBackground);
        vkCmdEndRendering(ctx.cmd);
        if (resolve) {
          if (!seeded) {
            constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            cmdImageBarrier(ctx.cmd,ctx.frame->entityColorMsaa.image,colorLayout,read,colorStage,
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,1,1,VK_IMAGE_ASPECT_COLOR_BIT);
            cmdImageBarrier(ctx.cmd,ctx.frame->entityDepthMsaa.image,depthLayout,read,depthStage,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,1,1,VK_IMAGE_ASPECT_DEPTH_BIT);
          }
          break;
        }
        if (!finishWork("Entity draw",true) || !beginWork()) return false;
        drawScale = rayDraw && !rayY ? 1u :
            nextScale(drawScale, rayDraw ? 8u : last>=lastBatch && !stencil ? 2u : 16u);
        first = last;
      } while (first<endBatch);

      return true;
    };
    if (prepass && !reuseEntities) {
      if (!rasterize(false) || !finishWork("Entity prepass",true)) return false;
    }
    const uint32_t stripeGroups = std::max(1u, sampleBudget / (groupsX*64u*clampedSsaa*clampedSsaa));
    const uint32_t rowsPerBatch=stripeGroups*8;
    uint32_t computeScale = 1;
    for (uint32_t row = 0; row < cfg.height;) {
      if (!beginWork()) return false;
      if (history && row==0) {
        cmdBufferBarrier(ctx.cmd, cfg.rayTracing ? ctx.pathBuffers[0].buffer : ctx.frame->outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
      }
      vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.pipelineLayout,0,1,&ctx.descSet,0,nullptr);
      const uint32_t rows = std::min(rowsPerBatch * computeScale, cfg.height-row);
      vkCmdPushConstants(ctx.cmd,ctx.pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      // Each workgroup contains every sample for its 8/ssaa square of pixels.
      const uint32_t span = 8u/clampedSsaa;
      vkCmdDispatchBase(ctx.cmd,0,row/span,0,(cfg.width+span-1)/span,(rows+span-1)/span,1u);
      ++outStats.computeSubmits;
      if (cfg.profileGroups && row+rows == cfg.height)
        cmdBufferBarrier(ctx.cmd,ctx.frame->profileBuffer.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      row += rows;
      if ((row < cfg.height || postpass || denoise || cfg.accumulateOnly) && !finishWork("DDA",false)) return false;
      if (!cfg.rayTracing && row < cfg.height) computeScale = nextScale(computeScale, 8);
    }
    if (cfg.accumulateOnly) {
      ctx.historyValid = true;
      *pixels = nullptr;
      outStats.totalGpuRenderMs += gpuMs;
      return true;
    }
#ifndef TUFF_NO_OIDN
    if (denoise) {
      const VkDeviceSize bytes = frameBytes * 6;
      auto& buf = ctx.oidnBuffer;
      if (buf.size < bytes) {
        AllocatedBuffer replacement{};
        if (!ctx.createBuffer(bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
            VMA_ALLOCATION_CREATE_MAPPED_BIT,replacement,outError)) return false;
        if (buf.buffer) vmaDestroyBuffer(ctx.allocator,buf.buffer,buf.allocation);
        buf = replacement;
      }
      ctx.bindScratch(buf);
      if (!beginWork()) return false;
      cmdBufferBarrier(ctx.cmd,ctx.pathBuffers[0].buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_READ_BIT);
      cmdBufferBarrier(ctx.cmd,ctx.frame->outPixelBuffer.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_WRITE_BIT);
      vkCmdBindPipeline(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.denoisePipeline);
      vkCmdBindDescriptorSets(ctx.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,ctx.pipelineLayout,0,1,&ctx.descSet,0,nullptr);
      pc.height = cfg.height;
      pc.maxSteps = 0; // pack HDR and, on the first filtered frame, guides
      if (reuseGuides) pc.flags |= 32768u;
      vkCmdPushConstants(ctx.cmd,ctx.pipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      vkCmdDispatch(ctx.cmd,groupsX,groupsY,1);
      ++outStats.computeSubmits;
      cmdBufferBarrier(ctx.cmd,buf.buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      if (!finishWork("OIDN inputs",false)) return false;
      vmaInvalidateAllocation(ctx.allocator,buf.allocation,0,reuseGuides ? bytes/3 : bytes);
      const auto start = std::chrono::steady_clock::now();
      if (!ctx.neural.apply(cfg.width,cfg.height,buf.info.pMappedData,reuseGuides,outError)) return false;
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
      vkCmdDispatch(ctx.cmd,groupsX,groupsY,1);
      ++outStats.computeSubmits;
      if (drawDetails && !finishWork("Denoise",false)) return false;
    }
#endif
    if (postpass) {
      if (!rasterize(true)) return false;
      if (ctx.stageTimestamps) vkCmdWriteTimestamp(ctx.cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,ctx.queryPool,1);
      cmdImageBarrier(ctx.cmd, ctx.frame->entityResolveImg.image,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                      1, 1, VK_IMAGE_ASPECT_COLOR_BIT);
      VkBufferImageCopy imgToBuf{};
      imgToBuf.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      imgToBuf.imageSubresource.layerCount = 1;
      imgToBuf.imageExtent = {cfg.width, cfg.height, 1};
      vkCmdCopyImageToBuffer(ctx.cmd, ctx.frame->entityResolveImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             ctx.frame->readbackBuffer.buffer, 1, &imgToBuf);
    } else {
      if (ctx.stageTimestamps) vkCmdWriteTimestamp(ctx.cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,ctx.queryPool,1);
      cmdBufferBarrier(ctx.cmd, ctx.frame->outPixelBuffer.buffer,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
      const VkBufferCopy copyRegion{0, 0, frameBytes};
      vkCmdCopyBuffer(ctx.cmd, ctx.frame->outPixelBuffer.buffer, ctx.frame->readbackBuffer.buffer, 1, &copyRegion);
    }
    cmdBufferBarrier(ctx.cmd, ctx.frame->readbackBuffer.buffer,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

    if (!finishWork(postpass ? (reuseEntities ? "Entity cache" : "Entity resolve") : "DDA readback", postpass, true))
      return false;

    if (cfg.profileGroups) {
      vmaInvalidateAllocation(ctx.allocator,ctx.frame->profileBuffer.allocation,0,profileCount*sizeof(DdaGroup));
      const auto* src = static_cast<const DdaGroup*>(ctx.frame->profileBuffer.info.pMappedData);
      cfg.profileGroups->assign(src,src+profileCount);
    }
    vmaInvalidateAllocation(ctx.allocator, ctx.frame->readbackBuffer.allocation, 0, frameBytes);
    ctx.historyValid = preview;
    ctx.entityCacheValid = preview && drawOpaque && !drawAlpha;
    ctx.guidesValid = preview && denoise;
    *pixels = static_cast<const uint8_t*>(ctx.frame->readbackBuffer.info.pMappedData);
    // MSAA averages premultiplied colors. WIC and ImGui take straight RGBA.
    if (postpass && transparent) {
      auto& dst = ctx.straightRgba;
      dst.assign(*pixels, *pixels + frameBytes);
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
}

} // namespace tuff::vkc
