#include "thumbnail.hpp"
#include <propsys.h>
#include <thumbcache.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <iostream>

using Microsoft::WRL::ComPtr;

void require(bool ok, const char* msg) {
  if (!ok) throw std::runtime_error(msg);
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 3 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
  auto dll = LoadLibraryW(argv[1]);
  int status = 0;
  try {
    auto factoryFor = reinterpret_cast<decltype(&DllGetClassObject)>(GetProcAddress(dll, "DllGetClassObject"));
    require(dll && factoryFor, "cannot load provider");
    auto jar = thumb::findJar(thumb::moduleDirectory(dll));
    for (int i = 2; i < argc; ++i) {
      int fmt = thumb::formatIndex(argv[i]);
      ComPtr<IClassFactory> factory;
      require(SUCCEEDED(factoryFor(thumb::classes[fmt], IID_PPV_ARGS(&factory))), "factory");
      ComPtr<IInitializeWithStream> init;
      require(SUCCEEDED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&init))), "create");
      ComPtr<IStream> stream;
      require(SUCCEEDED(SHCreateStreamOnFileEx(argv[i], STGM_READ | STGM_SHARE_DENY_WRITE,
                                                FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream)), "stream");
      require(SUCCEEDED(init->Initialize(stream.Get(), STGM_READ)), "initialize");
      require(FAILED(init->Initialize(stream.Get(), STGM_READ)), "double initialize");
      ComPtr<IThumbnailProvider> provider;
      require(SUCCEEDED(init.As(&provider)), "provider");
      for (UINT cx : {256u, 32u, 97u, 512u}) {
        HBITMAP image{};
        WTS_ALPHATYPE alpha{};
        require(SUCCEEDED(provider->GetThumbnail(cx, &image, &alpha)), "thumbnail");
        DIBSECTION ds{};
        int n = int(std::min(cx, thumb::size));
        require(alpha == WTSAT_ARGB && GetObjectW(image, sizeof(ds), &ds) == sizeof(ds)
                && ds.dsBm.bmWidth == n && std::abs(ds.dsBmih.biHeight) == n, "bitmap format");
        auto p = static_cast<const BYTE*>(ds.dsBm.bmBits);
        int covered = 0, partial = 0;
        auto rgba = thumb::lookup(argv[i], jar).rgba;
        require(rgba.size() == 4*thumb::size*thumb::size, "viewer cache missing");
        for (int k = 0; k < n*n; ++k, p += 4) {
          covered += p[3] != 0;
          partial += p[3] != 0 && p[3] != 255;
          for (int c=0; c<3; ++c) {
            require(p[c] <= p[3], "not premultiplied");
            if (n == thumb::size)
              require(p[3] == rgba[k*4+3] && p[c] == (rgba[k*4+2-c]*p[3]+127)/255, "cache mismatch");
          }
        }
        require(covered && covered < n*n && partial, "invalid coverage");
        DeleteObject(image);
      }
      std::cout << "ok " << tuff::vkc::utf8FromWide(argv[i]) << "\n";
    }
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    status = 1;
  }
  if (dll) FreeLibrary(dll);
  CoUninitialize();
  return status;
}
