#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <stdexcept>
#include <vector>
#include <cstdint>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "assets.hpp"
#include "../icons/resource.h"

namespace viewer {

using Microsoft::WRL::ComPtr;

// Only the final RGBA preview crosses into the ImGui presentation device.
class Display {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> swap;
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11ShaderResourceView> image;
  ComPtr<ID3D11ShaderResourceView> logo;
#ifdef TUFF_LIVE
  struct Sprite { ComPtr<ID3D11ShaderResourceView> image; bool cube=false; };
  std::unordered_map<std::string,Sprite> sprites;
  std::filesystem::path spriteSource;
#endif
  UINT width = 0, height = 0, texWidth = 0, texHeight = 0;
  HWND window;
  bool attached = false, lost = false;
  // A driver reset may invalidate both Vulkan and DXGI, including the SRV.
  std::vector<uint8_t> lastPreview;
  UINT lastWidth = 0, lastHeight = 0;

  void check(HRESULT hr) {
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) lost = true;
    if (FAILED(hr)) throw std::runtime_error("Direct3D 11 display error (" + std::to_string(hr) + ")");
  }

  bool createDevice(D3D_DRIVER_TYPE type) {
    target.Reset();
    logo.Reset();
#ifdef TUFF_LIVE
    sprites.clear();
#endif
    image.Reset();
    texture.Reset();
    if (context) context->ClearState();
    swap.Reset();
    context.Reset();
    device.Reset();
    width = height = texWidth = texHeight = 0;
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    return SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0,
          D3D11_SDK_VERSION, &desc, &swap, &device, nullptr, &context));
  }

  // Reuse the embedded PNG icon for ImGui's custom caption and toolbar.
  void createLogo() {
    auto module = GetModuleHandleW(nullptr);
    auto group = FindResourceW(module, MAKEINTRESOURCEW(IDI_TUFF_VIEWER), RT_GROUP_ICON);
    if (!group) return;
    auto entries = static_cast<BYTE*>(LockResource(LoadResource(module,group)));
    if (!entries) return;
    int id = LookupIconIdFromDirectoryEx(entries,TRUE,64,64,LR_DEFAULTCOLOR);
    auto icon = FindResourceW(module,MAKEINTRESOURCEW(id),RT_ICON);
    if (!icon) return;
    auto png = static_cast<const uint8_t*>(LockResource(LoadResource(module,icon)));
    std::vector<uint8_t> rgba;
    D3D11_TEXTURE2D_DESC desc{};
    if (!png || !tuff::vkc::decodePngNative(png,SizeofResource(module,icon),false,
                                             desc.Width,desc.Height,rgba)) return;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{rgba.data(),desc.Width*4,0};
    ComPtr<ID3D11Texture2D> tex;
    if (SUCCEEDED(device->CreateTexture2D(&desc,&data,&tex)))
      device->CreateShaderResourceView(tex.Get(),nullptr,&logo);
  }

  bool recreate() {
    if (attached) ImGui_ImplDX11_Shutdown();
    attached = false;
    // WARP keeps the ImGui window usable if the display driver is still resetting.
    if (!createDevice(D3D_DRIVER_TYPE_HARDWARE) && !createDevice(D3D_DRIVER_TYPE_WARP))
      return false;
    attached = ImGui_ImplDX11_Init(device.Get(), context.Get());
    if (!attached) return false;
    createLogo();
    if (!lastPreview.empty()) {
      try {
        updateTexture(lastPreview.data(),lastWidth,lastHeight);
      } catch (const std::runtime_error&) {
        return false;
      }
    }
    lost = false;
    return true;
  }

 public:
  explicit Display(HWND hwnd) : window(hwnd) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    if (!ImGui_ImplWin32_Init(window) || !recreate())
      throw std::runtime_error("ImGui initialization failed");
  }

  ~Display() {
    if (attached) ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
  }

  void upload(const uint8_t* rgba, UINT w, UINT h) {
    lastPreview.assign(rgba,rgba+size_t(w)*h*4);
    lastWidth = w;
    lastHeight = h;
    try {
      updateTexture(rgba,w,h);
    } catch (const std::runtime_error&) {
      if (!lost && SUCCEEDED(device->GetDeviceRemovedReason())) throw;
      lost = true; // Defer ImGui backend replacement until after EndFrame.
    }
  }

 private:
  void updateTexture(const uint8_t* rgba, UINT w, UINT h) {
    if (texWidth != w || texHeight != h) {
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = w;
      desc.Height = h;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      check(device->CreateTexture2D(&desc, nullptr, texture.ReleaseAndGetAddressOf()));
      check(device->CreateShaderResourceView(texture.Get(), nullptr, image.ReleaseAndGetAddressOf()));
      texWidth = w;
      texHeight = h;
    }
    context->UpdateSubresource(texture.Get(), 0, nullptr, rgba, w * 4, 0);
  }

 public:
  ImTextureID preview() const { return reinterpret_cast<ImTextureID>(image.Get()); }
#ifdef TUFF_LIVE
  // The selected client archive also supplies inventory artwork. Decode only
  // the visible cells and release all cached SRVs on a D3D device reset.
  ImTextureID inventoryIcon(const tuff::vkc::JarArchive& jar,const std::string& id,bool& cube) {
    if(spriteSource!=jar.jarPath()) {sprites.clear();spriteSource=jar.jarPath();}
    auto [it,fresh]=sprites.try_emplace(id);
    auto& icon=it->second;
    if(fresh) {
      std::vector<uint8_t> bytes,rgba;
      auto read=[&](const std::string& path) {
        return jar.readEntry("assets/minecraft/textures/"+path+".png",bytes) &&
          tuff::vkc::decodePngToRgba(bytes.data(),bytes.size(),true,32,32,rgba);
      };
      auto load=[&] {
        if(read("item/"+id)) return true;
        icon.cube=true;
        if(id=="chest" || id=="trapped_chest" || id=="ender_chest") {
          icon.cube=false;
          std::string name=id=="chest"?"normal":id=="trapped_chest"?"trapped":"ender";
          if(!read("entity/chest/"+name)) return false;
          auto sheet=rgba;
          for(int y=0;y<32;++y) for(int x=0;x<32;++x) {
            int u=7+x*7/32,v=y<12?7+y*2/12:17+(y-12)*5/20;
            std::copy_n(&sheet[(v*32+u)*4],4,&rgba[(y*32+x)*4]);
            if(x>=14 && x<=17 && y>=9 && y<=16)
              std::fill_n(&rgba[(y*32+x)*4],4,230);
          }
          return true;
        }
        std::string base=id;
        if(id=="sticky_piston") base="piston_top_sticky";
        if(id=="piston") base="piston_top";
        if(id=="grass_block") base="grass_block_side";
        if(id=="repeater" || id=="comparator" || id=="lever" || id.ends_with("rail")) icon.cube=false;
        if(id.ends_with("_button")) base.resize(id.size()-7);
        for(auto suffix:{"","_front","_front_horizontal","_side","_top","_planks"})
          if(read("block/"+base+suffix)) return true;
        for(std::string suffix:{"_stairs","_slab","_wall","_fence_gate","_fence","_pressure_plate"}) {
          if(!base.ends_with(suffix)) continue;
          auto material=base.substr(0,base.size()-suffix.size());
          for(auto ending:{"","s","_planks"}) if(read("block/"+material+ending)) return true;
        }
        return false;
      };
      if(load()) {
        // The 4x4 pack averages coverage; restore the item silhouette.
        if(!icon.cube) for(size_t i=3;i<rgba.size();i+=4)
          rgba[i]=uint8_t(std::min(255,int(rgba[i])*3));
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width=desc.Height=32;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Usage=D3D11_USAGE_IMMUTABLE;
        desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{rgba.data(),128,0};
        ComPtr<ID3D11Texture2D> texture;
        if(SUCCEEDED(device->CreateTexture2D(&desc,&data,&texture)))
          device->CreateShaderResourceView(texture.Get(),nullptr,&icon.image);
      }
    }
    cube=icon.cube;
    return reinterpret_cast<ImTextureID>(icon.image.Get());
  }
#endif
  ImTextureID appIcon() const { return reinterpret_cast<ImTextureID>(logo.Get()); }

  bool begin() {
    if ((lost || !device || FAILED(device->GetDeviceRemovedReason())) && !recreate()) {
      lost = true;
      return false;
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    return true;
  }

  bool present(bool vsync) {
    ImGui::Render();
    if (lost || FAILED(device->GetDeviceRemovedReason())) return false;
    try {
      renderWindow(vsync);
      return true;
    } catch (const std::runtime_error&) {
      if (!lost && SUCCEEDED(device->GetDeviceRemovedReason())) throw;
      lost = true;
      return false;
    }
  }

 private:
  void renderWindow(bool vsync) {
    const auto size = ImGui::GetIO().DisplaySize;
    if (size.x < 1 || size.y < 1) return;
    if (width != UINT(size.x) || height != UINT(size.y)) {
      width = UINT(size.x);
      height = UINT(size.y);
      context->OMSetRenderTargets(0, nullptr, nullptr);
      target.Reset();
      check(swap->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0));
      ComPtr<ID3D11Texture2D> back;
      check(swap->GetBuffer(0, IID_PPV_ARGS(&back)));
      check(device->CreateRenderTargetView(back.Get(), nullptr, &target));
    }
    context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    const float clear[] = {0.057f, 0.067f, 0.082f, 1.0f};
    context->ClearRenderTargetView(target.Get(), clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    check(swap->Present(vsync ? 1 : 0, 0));
  }
};

} // namespace viewer
