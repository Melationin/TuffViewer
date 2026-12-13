#include "thumbnail.hpp"

#include <propsys.h>
#include <thumbcache.h>
#include <wrl/client.h>
#include <atomic>
#include <new>

namespace {
HMODULE module;
std::atomic<long> active{};
std::atomic<ULONGLONG> keepUntil{};
thumb::Session session;

// Shell expects a top-down, premultiplied BGRA DIB. Area-filter in premultiplied
// space to keep thin geometry and avoid dark fringes at small icon sizes.
HBITMAP bitmap(const std::vector<uint8_t>& src, UINT side) {
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = LONG(side);
  bi.bmiHeader.biHeight = -LONG(side);
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  void* pixels = nullptr;
  HBITMAP result = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
  if (!result) return nullptr;
  auto dst = static_cast<BYTE*>(pixels);
  constexpr UINT n = thumb::size;
  for (UINT y = 0; y < side; ++y) for (UINT x = 0; x < side; ++x) {
    uint64_t r = 0, g = 0, b = 0, a = 0;
    for (UINT sy = y*n/side; sy*side < (y+1)*n; ++sy) {
      UINT dy = std::min((sy+1)*side, (y+1)*n) - std::max(sy*side, y*n);
      for (UINT sx = x*n/side; sx*side < (x+1)*n; ++sx) {
        UINT dx = std::min((sx+1)*side, (x+1)*n) - std::max(sx*side, x*n);
        auto p = src.data() + 4*(sy*n+sx);
        uint64_t weight = dx*dy*p[3];
        a += weight;
        r += weight*p[0];
        g += weight*p[1];
        b += weight*p[2];
      }
    }
    constexpr UINT area = n*n, scale = area*255;
    *dst++ = BYTE((b+scale/2)/scale);
    *dst++ = BYTE((g+scale/2)/scale);
    *dst++ = BYTE((r+scale/2)/scale);
    *dst++ = BYTE((a+area/2)/area);
  }
  return result;
}

struct Provider final : IThumbnailProvider, IInitializeWithStream {
  std::atomic<ULONG> refs{1};
  std::atomic_flag busy{};
  struct Reset { std::atomic_flag& flag; ~Reset() { flag.clear(); } };
  int format;
  Microsoft::WRL::ComPtr<IStream> stream;
  std::vector<uint8_t> rgba;
  explicit Provider(int index) : format(index) { ++active; }
  ~Provider() { --active; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id == IID_IUnknown || id == __uuidof(IThumbnailProvider))
      *out = static_cast<IThumbnailProvider*>(this);
    else if (id == __uuidof(IInitializeWithStream))
      *out = static_cast<IInitializeWithStream*>(this);
    else return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Initialize(IStream* input, DWORD) override {
    if (!input) return E_INVALIDARG;
    if (busy.test_and_set()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    Reset reset{busy};
    if (stream) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    stream = input;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetThumbnail(UINT cx, HBITMAP* out, WTS_ALPHATYPE* alpha) override {
    if (!out || !alpha) return E_POINTER;
    *out = nullptr;
    *alpha = WTSAT_UNKNOWN;
    if (!cx) return E_INVALIDARG;
    if (busy.test_and_set()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    Reset reset{busy};
    if (!stream) return E_UNEXPECTED;
    try {
      if (rgba.empty()) {
        // The isolated surrogate reuses a single resource cache across files.
        auto jar = thumb::findJar(thumb::moduleDirectory(module));
        rgba = session.stream(stream.Get(), format, jar).rgba;
        keepUntil = GetTickCount64() + 60000;
      }
      *out = bitmap(rgba, std::min(cx, thumb::size));
      if (!*out) return E_OUTOFMEMORY;
      *alpha = WTSAT_ARGB;
      return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
  }
};

struct Factory final : IClassFactory {
  std::atomic<ULONG> refs{1};
  int format;
  explicit Factory(int index) : format(index) { ++active; }
  ~Factory() { --active; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != IID_IUnknown && id != IID_IClassFactory) return E_NOINTERFACE;
    *out = static_cast<IClassFactory*>(this);
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    auto p = new (std::nothrow) Provider(format);
    if (!p) return E_OUTOFMEMORY;
    HRESULT hr = p->QueryInterface(id, out);
    p->Release();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
    active += lock ? 1 : -1;
    return S_OK;
  }
};
} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) module = instance;
  return TRUE;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow() {
  return active == 0 && GetTickCount64() >= keepUntil ? S_OK : S_FALSE;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID id, REFIID iid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  for (int i = 0; i < int(std::size(thumb::classes)); ++i) {
    if (id != thumb::classes[i]) continue;
    auto factory = new (std::nothrow) Factory(i);
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(iid, out);
    factory->Release();
    return hr;
  }
  return CLASS_E_CLASSNOTAVAILABLE;
}
