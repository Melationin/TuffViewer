#pragma once

#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>
#include <cstring>
#include "headless_snapshot.hpp"

namespace viewer {

struct ViewerStats {
  Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
  double windowStart = 0;
  unsigned frames = 0, renders = 0;
  double uiFps = 0, renderFps = 0;
  double ram = 0, localUsage = 0, localBudget = 0;
  bool hasBudget = false;
  double renderMs = 0;

  void bind(const tuff::vkc::HeadlessSnapshotStats& scene, double now) {
    *this = {};
    windowStart = now;
    // The Win32 presentation device may be on a different GPU on laptops.
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    if (scene.hasAdapterLuid && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      LUID luid{};
      std::memcpy(&luid, scene.adapterLuid.data(), sizeof(luid));
      factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    }
    sampleMemory();
  }

  void sampleMemory() {
    constexpr double mib = 1024.0 * 1024.0;
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
      ram = counters.WorkingSetSize / mib;
    DXGI_QUERY_VIDEO_MEMORY_INFO mem{};
    hasBudget = adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(
        0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mem));
    if (hasBudget) {
      localUsage = mem.CurrentUsage / mib;
      localBudget = mem.Budget / mib;
    }
  }

  void tick(double now) {
    ++frames;
    const double elapsed = now - windowStart;
    if (elapsed < .5) return;
    uiFps = frames / elapsed;
    renderFps = renders / elapsed;
    windowStart = now;
    frames = renders = 0;
    sampleMemory();
  }
};

} // namespace viewer
