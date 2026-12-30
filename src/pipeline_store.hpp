#pragma once
#include "zlib_compat.hpp"
#include <windows.h>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace tuff::vkc {

// One cache per logical device. Vulkan matches the individual shaders and
// pipeline states. Only pass intact, compatible driver data back to Vulkan.
class PipelineStore {
  using Bytes = std::vector<uint8_t>;
  static constexpr size_t limit = 64u << 20;
  struct Record {
    uint32_t version, driver, size, crc;
  };
  VkPipelineCacheHeaderVersionOne expected{};
  VkPipelineCache cache{};
  std::filesystem::path file;
  uint32_t driver = 0;
  bool dirty = false;
  bool trace = false;

  static uint32_t checksum(const Bytes& bytes) {
#ifdef TUFF_USE_ZLIB_NG
    return zng_crc32(0, bytes.data(), bytes.size());
#else
    return uint32_t(crc32(0, bytes.data(), uInt(bytes.size())));
#endif
  }

  void log(const char* action, size_t size = 0) const noexcept {
    if (trace) std::fprintf(stderr, "[PipelineCache] %s %zu bytes\n", action, size);
  }

  Bytes read() const {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto length = in.tellg();
    Record r{};
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(&r), sizeof(r)) || r.version != 1 ||
        r.driver != driver || r.size < sizeof(expected) || r.size > limit ||
        length != std::streamoff(sizeof(r) + r.size)) return {};
    Bytes bytes(r.size);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), r.size) ||
        std::memcmp(bytes.data(), &expected, sizeof(expected)) || checksum(bytes) != r.crc) return {};
    return bytes;
  }

  static VkPipelineCache create(VkDevice device, const Bytes& data) {
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    VkPipelineCache handle{};
    return vkCreatePipelineCache(device, &ci, nullptr, &handle) == VK_SUCCESS ? handle : VK_NULL_HANDLE;
  }

  void save(VkDevice device) {
    std::filesystem::create_directories(file.parent_path());
    // Serialize read/merge/replace across the viewer and offline processes.
    // A busy or read-only directory must never block rendering.
    struct Guard {
      HANDLE h;
      ~Guard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    } lock{CreateFileW((file.wstring()+L".lock").c_str(), GENERIC_WRITE | DELETE, 0,
                       nullptr, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr)};
    if (lock.h == INVALID_HANDLE_VALUE) { log("busy or read-only"); return; }
    const auto disk = read();
    if (!disk.empty() && checksum(disk) != loadedCrc) {
      if (auto other = create(device, disk)) {
        const auto status = vkMergePipelineCaches(device, cache, 1, &other);
        vkDestroyPipelineCache(device, other, nullptr);
        if (status != VK_SUCCESS) return;
      }
    }
    size_t size = 0;
    if (vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS ||
        size <= sizeof(expected) || size > limit) return;
    Bytes bytes(size);
    if (vkGetPipelineCacheData(device, cache, &size, bytes.data()) != VK_SUCCESS ||
        size != bytes.size() || std::memcmp(bytes.data(), &expected, sizeof(expected))) return;
    if (bytes == disk) { log("unchanged", size); return; }
    Record r{1, driver, uint32_t(size), checksum(bytes)};
    const auto temp = file.wstring()+L".tmp";
    std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&r), sizeof(r));
    out.write(reinterpret_cast<const char*>(bytes.data()), size);
    out.close();
    if (!out || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(temp.c_str());
      log("write failed");
      return;
    }
    loadedCrc = r.crc;
    log("saved", size);
  }

  uint32_t loadedCrc = 0;
public:
  void open(VkDevice device, const VkPhysicalDeviceProperties& p) noexcept {
    try {
      trace = std::getenv("TUFF_PIPELINE_CACHE_LOG") != nullptr;
      const auto* dir = _wgetenv(L"TUFF_PIPELINE_CACHE_DIR");
      std::filesystem::path root;
      if (dir && *dir) root = dir;
      else if (auto base = _wgetenv(L"LOCALAPPDATA"))
        root = std::filesystem::path(base) / L"TuffViewer" / L"PipelineCache";
      if (!root.is_absolute()) return;
      driver = p.driverVersion;
      expected = {sizeof(expected), VK_PIPELINE_CACHE_HEADER_VERSION_ONE, p.vendorID, p.deviceID, {}};
      std::memcpy(expected.pipelineCacheUUID, p.pipelineCacheUUID, VK_UUID_SIZE);
      std::string key = std::to_string(p.vendorID)+"-"+std::to_string(p.deviceID)+"-"+
                        std::to_string(driver)+"-"+std::to_string(sizeof(void*)*8)+"-";
      constexpr char hex[] = "0123456789abcdef";
      for (auto b : p.pipelineCacheUUID) { key += hex[b >> 4]; key += hex[b & 15]; }
      file = root / (key + ".bin");
      const auto bytes = read();
      cache = create(device, bytes);
      if (!cache && !bytes.empty()) cache = create(device, {});
      else if (cache && !bytes.empty()) {
        loadedCrc = checksum(bytes);
        log("loaded", bytes.size());
        return;
      }
      log(cache ? "empty" : "disabled");
    } catch (...) { log("unavailable"); }
  }

  VkPipelineCache forBuild() noexcept {
    dirty = true;
    return cache;
  }

  void flush(VkDevice device) noexcept {
    if (!cache || !dirty) return;
    dirty = false;
    try { save(device); } catch (...) { log("save skipped"); }
  }

  void close(VkDevice device) noexcept {
    flush(device);
    if (cache) vkDestroyPipelineCache(device, cache, nullptr);
    cache = VK_NULL_HANDLE;
  }
};
} // namespace tuff::vkc
