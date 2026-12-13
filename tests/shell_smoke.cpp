// Integration test for an installed copy. Queries the real Shell cache and
// association resolver without opening an Explorer window or launching the viewer.
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <wrl/client.h>
#include <filesystem>
#include <cstdio>
#include "../icons/resource.h"

int wmain(int argc, wchar_t** argv) {
  if (argc < 2 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
  int failures = 0;
  const bool direct = !wcscmp(argv[1],L"--direct");
  const bool cached = !wcscmp(argv[1],L"--cached");
  for (int i=(direct||cached) ? 2 : 1; i<argc; ++i) {
    auto file = std::filesystem::absolute(argv[i]);
    wchar_t command[32768]{};
    DWORD count = ARRAYSIZE(command);
    HRESULT hr = AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, file.extension().c_str(),
                                   L"open", command, &count);
    std::wprintf(L"%ls  association %08lx  %ls\n",file.filename().c_str(),hr,command);
    std::fflush(stdout);
    if (FAILED(hr) || !wcsstr(command, L"tuff_viewer.exe")) ++failures;
    wchar_t iconPath[32768]{};
    count = ARRAYSIZE(iconPath);
    hr = AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_DEFAULTICON, file.extension().c_str(),
                           nullptr, iconPath, &count);
    std::wprintf(L"icon %08lx  %ls\n",hr,iconPath);
    int iconId = PathParseIconLocationW(iconPath);
    HICON large{}, small{};
    if (FAILED(hr) || iconId != -IDI_TUFF_PROJECTION ||
        !ExtractIconExW(iconPath,iconId,&large,&small,1) || !large || !small) ++failures;
    if (large) DestroyIcon(large);
    if (small) DestroyIcon(small);
    HBITMAP bitmap{};
    if (direct) {
      Microsoft::WRL::ComPtr<IShellItem> item;
      Microsoft::WRL::ComPtr<IThumbnailProvider> provider;
      hr = SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&item));
      if (SUCCEEDED(hr)) hr = item->BindToHandler(nullptr,BHID_ThumbnailHandler,IID_PPV_ARGS(&provider));
      WTS_ALPHATYPE alpha{};
      if (SUCCEEDED(hr)) hr = provider->GetThumbnail(256, &bitmap, &alpha);
    } else {
      Microsoft::WRL::ComPtr<IShellItemImageFactory> factory;
      hr = SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&factory));
      auto flags = SIIGBF(SIIGBF_THUMBNAILONLY | (cached ? SIIGBF_INCACHEONLY : 0));
      if (SUCCEEDED(hr)) hr = factory->GetImage({256,256}, flags, &bitmap);
    }
    BITMAP details{};
    if (bitmap) GetObjectW(bitmap,sizeof(details),&details);
    std::wprintf(L"thumbnail %08lx  %ld x %ld  %u bpp\n",hr,details.bmWidth,details.bmHeight,details.bmBitsPixel);
    if (FAILED(hr) || !details.bmWidth || !details.bmHeight || details.bmBitsPixel!=32) ++failures;
    if (bitmap) DeleteObject(bitmap);
  }
  CoUninitialize();
  return failures ? 1 : 0;
}
