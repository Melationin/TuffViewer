// Device handles and immutable capabilities shared by all projections.
// Each scene keeps its own command pool, fence, descriptors and GPU allocations.
struct DeviceHandles {
  VkPhysicalDeviceLimits limits{};
  VkInstance instance{};
  VkPhysicalDevice physicalDevice{};
  VkDevice device{};
  VkQueue queue{};
  VmaAllocator allocator{};
  uint32_t queueFamily = 0, maxDraws = 1;
  float timestampPeriodNs = 1.f;
  uint64_t timestampMask = ~uint64_t(0);
  bool profileStages = false, shaderClock = false, executableStats = false;
  bool supportsPaths = false, supportsRayQuery = false;
  bool rayQueryCapable = false; // Physical support, independent of the logical device.
  bool sampleShading = false, hasMultiDrawIndirect = false;
};

struct RenderDevice final : DeviceHandles {
  std::string outGpuName;
  std::mutex queueMutex, buildMutex;
  std::atomic_bool retired{false};
  PipelineStore pipelines;
  const bool trace = std::getenv("TUFF_PIPELINE_CACHE_LOG") != nullptr;
  // Intern the full SPIR-V so custom shader directories and hot replacements
  // cannot alias a pipeline compiled from different code.
  std::map<std::vector<uint32_t>, VkShaderModule> modules;
  enum class Pass { Compute, Seed, GlassSeed, Background, Seal, Draw, Blend, RayAlpha, RayOpaque, Glass };
  struct Key {
    Pass pass;
    VkShaderModule first, second;
    uint32_t samples, stencil;
    bool acceleration;
    auto operator<=>(const Key&) const = default;
  };
  std::map<Key,VkPipeline> library;

  ~RenderDevice() {
    if (device) {
      vkDeviceWaitIdle(device);
      for (auto& [key,handle] : library) if (handle) vkDestroyPipeline(device,handle,nullptr);
      for (auto& [code,handle] : modules) if (handle) vkDestroyShaderModule(device,handle,nullptr);
      pipelines.close(device);
      if (allocator && trace) {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(allocator,&stats);
        std::fprintf(stderr,"[RenderDevice] live scene allocations at shutdown: %u\n",
                     stats.total.statistics.allocationCount);
      }
      if (allocator) vmaDestroyAllocator(allocator);
      vkDestroyDevice(device,nullptr);
    }
    if (instance) vkDestroyInstance(instance,nullptr);
  }

  VkResult module(std::vector<uint32_t> code, VkShaderModule& result) {
    std::lock_guard lock(buildMutex);
    auto [it,inserted] = modules.try_emplace(std::move(code),VK_NULL_HANDLE);
    if (inserted) {
      VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      ci.codeSize = it->first.size()*sizeof(uint32_t);
      ci.pCode = it->first.data();
      auto status = vkCreateShaderModule(device,&ci,nullptr,&it->second);
      if (status!=VK_SUCCESS) {
        if (status==VK_ERROR_DEVICE_LOST) retired=true;
        modules.erase(it);
        return status;
      }
    }
    result = it->second;
    return VK_SUCCESS;
  }

  template<class Create>
  VkResult obtain(Key key, VkPipeline& result, Create create) {
    std::lock_guard lock(buildMutex);
    auto [it,inserted] = library.try_emplace(key,VK_NULL_HANDLE);
    if (inserted) {
      auto status = create(pipelines.forBuild(),&it->second);
      if (status!=VK_SUCCESS) {
        if (status==VK_ERROR_DEVICE_LOST) retired=true;
        if (it->second) vkDestroyPipeline(device,it->second,nullptr);
        library.erase(it);
        return status;
      }
    }
    if (trace) std::fprintf(stderr,"[RenderDevice] %s pass=%d total=%zu\n",
                            inserted ? "build" : "reuse",int(key.pass),library.size());
    result = it->second;
    return VK_SUCCESS;
  }

  void flush() {
    std::lock_guard lock(buildMutex);
    pipelines.flush(device);
  }

  static std::shared_ptr<RenderDevice> acquire(bool profiling, bool requestRT, std::string& error,
                                                bool existingOnly = false) {
    static std::mutex mutex;
    static std::shared_ptr<RenderDevice> devices[2][2];
    std::unique_lock lock(mutex,std::defer_lock);
    if (existingOnly) {
      if (!lock.try_lock()) return {};
    } else lock.lock();
    auto& current = devices[profiling][requestRT];
    if (!current || current->retired) {
      if (existingOnly) return {};
      current.reset();
      auto next = std::make_shared<RenderDevice>();
      next->profileStages = profiling;
      if (!next->initialize(requestRT,error)) return {};
      if (next->trace) std::fprintf(stderr,"[RenderDevice] created %s\n",next->outGpuName.c_str());
      if (next->trace) std::fprintf(stderr,"[RenderDevice] Ray Query capable=%d enabled=%d\n",
                                   next->rayQueryCapable,next->supportsRayQuery);
      current = std::move(next);
    }
    return current;
  }

  bool initialize(bool requestRT, std::string& error) {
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
      if (!f13.synchronization2 || !f13.dynamicRendering) {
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
            (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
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
      error = "Vulkan 1.3 requires a combined graphics/compute queue, dynamic rendering, synchronization2 and timestamps.";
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
    enable13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physicalDevice, &supported);
    hasMultiDrawIndirect = supported.multiDrawIndirect && supported.drawIndirectFirstInstance;
    maxDraws = std::max(1u, best.props.limits.maxDrawIndirectCount);

    VkPhysicalDeviceFeatures enable10{};
    sampleShading=supported.sampleRateShading;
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
      rayQueryCapable = bda.bufferDeviceAddress && accel.accelerationStructure && query.rayQuery;
      if (requestRT && rayQueryCapable) {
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
      rayQueryCapable = supportsRayQuery = false;
      enable13.pNext=query.pNext;
      dci.enabledExtensionCount-=3;
      res=vkCreateDevice(physicalDevice,&dci,nullptr,&device);
    }
    if (res != VK_SUCCESS) {
      error = "vkCreateDevice(headless) failed: " + vkResultStr(res);
      return false;
    }
    pipelines.open(device, best.props);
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
    return true;
  }
};
