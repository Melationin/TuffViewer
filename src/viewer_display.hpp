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
