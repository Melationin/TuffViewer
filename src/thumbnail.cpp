#include "thumbnail.hpp"

#include <bcrypt.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <wrl/client.h>
#include <fstream>
#include <cmath>
#include <stdexcept>
#include "cpu_snapshot.hpp"
#include "viewer_camera.hpp"
#include "streaming_litematic.hpp"

namespace thumb {
using Microsoft::WRL::ComPtr;

int formatIndex(const fs::path& path) {
  for (int i = 0; i < int(std::size(extensions)); ++i)
    if (!_wcsicmp(path.extension().c_str(), extensions[i])) return i;
  throw std::runtime_error("Expected a .litematic, .schem or .nbt file");
}

namespace {
fs::path cacheRoot() {
  // The isolated Windows thumbnail surrogate runs at low integrity.
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppDataLow, KF_FLAG_CREATE, nullptr, &base)))
    throw std::runtime_error("Cannot locate LocalAppDataLow");
  fs::path root(base);
  CoTaskMemFree(base);
  // Keep the existing cache when only the automatic scan budget changes.
  return root / "TuffViewer" / "Thumbnails" / "v3-256-16spp-10-20";
}

std::wstring jarIdentity(const fs::path& jar) {
  if (jar.empty()) return L"fallback";
  return fs::absolute(jar).lexically_normal().make_preferred().wstring() + L"|" + std::to_wstring(fs::file_size(jar)) +
         L"|" + std::to_wstring(fs::last_write_time(jar).time_since_epoch().count());
}

struct Temporary {
  fs::path path;
  Temporary(const fs::path& root, const wchar_t* suffix) {
    GUID id{};
    wchar_t name[40];
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name)))
      throw std::runtime_error("Cannot create temporary name");
    path = root / (std::wstring(name) + suffix);
  }
  ~Temporary() {
    std::error_code ec;
    if (!path.empty()) fs::remove(path, ec);
  }
};

ComPtr<IStream> openFile(const fs::path& path) {
  ComPtr<IStream> stream;
  if (FAILED(SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
                                    FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream)))
    throw std::runtime_error("Cannot read projection");
  return stream;
}

struct Digest {
  bool oversized = false;
  BCRYPT_ALG_HANDLE algorithm{};
  BCRYPT_HASH_HANDLE hash{};
  ~Digest() {
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  }
  static void check(NTSTATUS status) {
    if (status < 0) throw std::runtime_error("SHA-256 failed");
  }
  void init(const std::wstring& key) {
    check(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0));
    check(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0));
    check(BCryptHashData(hash, (PUCHAR)key.c_str(), ULONG((key.size()+1)*sizeof(wchar_t)), 0));
  }
  std::wstring compute(IStream* input, const std::wstring& key, const fs::path& spool = {}) {
    init(key);
    STATSTG info{};
    oversized = SUCCEEDED(input->Stat(&info, STATFLAG_NONAME)) && info.cbSize.QuadPart > fileLimit;
    if (oversized) {
      // Cache-only for large files. A Shell stream may have no filename.
      // Bound the lookup to three windows instead of copying or inflating it.
      constexpr ULONG chunk = 64*1024;
      std::vector<BYTE> bytes(chunk);
      const LONGLONG last = LONGLONG(info.cbSize.QuadPart) - chunk;
      check(BCryptHashData(hash, reinterpret_cast<PUCHAR>(&info.cbSize), sizeof(info.cbSize), 0));
      check(BCryptHashData(hash, reinterpret_cast<PUCHAR>(&info.mtime), sizeof(info.mtime), 0));
      for (LONGLONG offset : {0LL, last/2, last}) {
        LARGE_INTEGER pos{};
        pos.QuadPart = offset;
        ULONG n = 0;
        if (FAILED(input->Seek(pos, STREAM_SEEK_SET, nullptr)) ||
            FAILED(input->Read(bytes.data(), chunk, &n)) || n != chunk)
          throw std::runtime_error("Cannot identify large projection");
        check(BCryptHashData(hash, bytes.data(), n, 0));
      }
    } else {
      hashAndSpool(input, spool);
    }
    return finish();
  }
  std::wstring finish() {
    BYTE bytes[32];
    check(BCryptFinishHash(hash, bytes, sizeof(bytes), 0));
    std::wstring name;
    for (BYTE b : bytes) {
      name += L"0123456789abcdef"[b >> 4];
      name += L"0123456789abcdef"[b & 15];
    }
    return name + L".png";
  }

  void hashAndSpool(IStream* input, const fs::path& spool) {
    std::ofstream out;
    if (!spool.empty()) {
      out.exceptions(std::ios::badbit | std::ios::failbit);
      out.open(spool, std::ios::binary);
    }
    std::vector<BYTE> buffer(256 * 1024);
    size_t remaining = fileLimit;
    for (;;) {
      ULONG n = 0;
      HRESULT hr = input->Read(buffer.data(), ULONG(std::min(remaining+1, buffer.size())), &n);
      if (FAILED(hr)) throw std::runtime_error("Failed reading projection stream");
      if (n > remaining) throw std::runtime_error("Skipped: input exceeds 10 MiB");
      remaining -= n;
      if (!n) break;
      check(BCryptHashData(hash, buffer.data(), n, 0));
      if (out.is_open()) out.write(reinterpret_cast<const char*>(buffer.data()), n);
      if (hr == S_FALSE) break;
    }
    if (out.is_open()) out.close();
  }
};

std::vector<uint8_t> readPng(const fs::path& file) {
  std::ifstream in(file, std::ios::binary | std::ios::ate);
  auto length = in.tellg();
  if (length < 33 || length > 1024*1024) return {};
  std::vector<uint8_t> bytes(static_cast<size_t>(length)), pixels;
  // Only accept our fixed-size PNGs, even if another process changed the cache.
  constexpr uint8_t header[] = {137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,1,0,0,0,1,0};
  static_assert(size == 256);
  uint32_t w, h;
  if (!in.seekg(0).read(reinterpret_cast<char*>(bytes.data()), length) ||
      !std::equal(std::begin(header), std::end(header), bytes.begin()) ||
      !tuff::vkc::decodePngNative(bytes.data(), bytes.size(), false, w, h, pixels) ||
      w != size || h != size) return {};
  return pixels;
}

void prune(const fs::path& root) {
  std::error_code ec;
  std::vector<std::pair<fs::file_time_type, fs::path>> files;
  for (fs::directory_iterator i(root,ec), end; !ec && i != end; i.increment(ec)) {
    const auto& path = i->path();
    if (path.extension() != L".png" || path.stem().native().size() != 64) continue;
    auto time = i->last_write_time(ec);
    if (!ec) files.emplace_back(time, path);
  }
  if (files.size() <= 512) return;
  std::sort(files.begin(), files.end());
  for (size_t i = 0; i < files.size()-480; ++i) fs::remove(files[i].second, ec);
}
void publish(const fs::path& png, const uint8_t* rgba) {
  size_t i = 3;
  while (i < size*size*4 && !rgba[i]) i += 4;
  if (i >= size*size*4) throw std::runtime_error("No visible blocks for thumbnail");
  const auto root = png.parent_path();
  fs::create_directories(root);
  Temporary pending(root, L".png");
  if (!tuff::vkc::saveRgbaImage(pending.path, rgba, size, size))
    throw std::runtime_error("Cannot write thumbnail PNG");
  if (!MoveFileExW(pending.path.c_str(), png.c_str(), MOVEFILE_REPLACE_EXISTING))
    throw std::runtime_error("Cannot publish thumbnail");
  pending.path.clear();
  prune(root);
}

// Only a manual open may seed the system cache. In particular, never call
// IThumbnailCache from inside the Shell provider's GetThumbnail callback.
void refreshShell(const fs::path& path, bool newlyWritten) {
  struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
  } apartment;
  if (FAILED(apartment.hr) && apartment.hr != RPC_E_CHANGED_MODE) return;
  const auto absolute = fs::absolute(path);
  const auto ext = path.extension();
  wchar_t provider[64]{};
  DWORD length = ARRAYSIZE(provider);
  CLSID id{};
  if (FAILED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_SHELLEXTENSION, ext.c_str(),
          L"{E357FCCD-A995-4576-B01F-234630154E96}", provider, &length)) ||
      FAILED(CLSIDFromString(provider, &id)) || id != classes[formatIndex(path)]) return;

  // Explorer may have a negative entry from a previous size-limited scan.
  // Use the installed Tuff provider to load the PNG just published. Avoid
  // waiting on a surrogate that may still have the previous version loaded.
  ComPtr<IThumbnailCache> cache;
  ComPtr<IShellItem> item;
  ComPtr<ISharedBitmap> bitmap;
  if (SUCCEEDED(CoCreateInstance(__uuidof(LocalThumbnailCache), nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&cache))) &&
      SUCCEEDED(SHCreateItemFromParsingName(absolute.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
    if (!newlyWritten && SUCCEEDED(cache->GetThumbnail(item.Get(), size, WTS_INCACHEONLY,
                                                      &bitmap, nullptr, nullptr))) return;
    bitmap.Reset();
    cache->GetThumbnail(item.Get(), size, WTS_FLAGS(WTS_FORCEEXTRACTION | WTS_EXTRACTINPROC),
                        &bitmap, nullptr, nullptr);
  }
  SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, absolute.c_str(), nullptr);
}
} // namespace

Image lookup(const fs::path& path, const fs::path& jar) {
  Image entry;
  auto file = openFile(path);
  entry.modified = fs::last_write_time(path);
  entry.png = cacheRoot() / Digest{}.compute(file.Get(), jarIdentity(jar) + extensions[formatIndex(path)]);
  entry.rgba = readPng(entry.png);
  entry.hit = !entry.rgba.empty();
  return entry;
}

OpenKey::OpenKey(const fs::path& file,const fs::path& resources)
    : path(fs::absolute(file)),jar(resources) {
  WIN32_FILE_ATTRIBUTE_DATA info{};
  if (!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info))
    throw std::runtime_error("Cannot stat thumbnail source");
  length=uint64_t(info.nFileSizeHigh)<<32 | info.nFileSizeLow;
  stamp=info.ftLastWriteTime;
  bytes.reserve(size_t(length>fileLimit ? 3*chunk : length));
}

void OpenKey::consume(const uint8_t* data,size_t n) noexcept {
  if (offset>length || n>length-offset) {offset=length+1;return;}
  const auto end=offset+n;
  if (length<=fileLimit) {
    bytes.insert(bytes.end(),data,data+n);
  } else {
    const auto last=length-chunk;
    for (uint64_t start:{uint64_t(0),last/2,last}) {
      const auto lo=std::max(offset,start),hi=std::min(end,start+chunk);
      if (lo<hi) bytes.insert(bytes.end(),data+(lo-offset),data+(hi-offset));
    }
  }
  offset=end;
}

void OpenKey::saveFrame(std::vector<uint8_t> pixels,unsigned w,unsigned h) const {
  if (!w || !h || pixels.size()!=size_t(w)*h*4 || length!=offset) return;
  Digest digest;
  digest.init(jarIdentity(jar)+extensions[formatIndex(path)]);
  if (length>fileLimit) {
    Digest::check(BCryptHashData(digest.hash,(PUCHAR)&length,sizeof(length),0));
    Digest::check(BCryptHashData(digest.hash,(PUCHAR)&stamp,sizeof(stamp),0));
  }
  Digest::check(BCryptHashData(digest.hash,(PUCHAR)bytes.data(),ULONG(bytes.size()),0));
  const auto png=cacheRoot()/digest.finish();
  if (!readPng(png).empty()) return;
  // Aspect fit, averaging premultiplied samples to avoid dark transparent edges.
  const unsigned rw=std::max(1u,unsigned(std::lround(double(size)*w/std::max(w,h))));
  const unsigned rh=std::max(1u,unsigned(std::lround(double(size)*h/std::max(w,h))));
  std::vector<uint8_t> out(size*size*4);
  for (unsigned y=0;y<rh;++y) for (unsigned x=0;x<rw;++x) {
    const unsigned x0=x*w/rw,y0=y*h/rh;
    const unsigned x1=std::max(x0+1,(x+1)*w/rw),y1=std::max(y0+1,(y+1)*h/rh);
    uint64_t rgb[3]{},alpha=0;
    for (unsigned j=y0;j<y1;++j) for (unsigned i=x0;i<x1;++i) {
      const auto* p=pixels.data()+4*(size_t(j)*w+i);
      for (unsigned c=0;c<3;++c) rgb[c]+=unsigned(p[c])*p[3];
      alpha+=p[3];
    }
    if (!alpha) continue;
    auto* q=out.data()+4*((y+(size-rh)/2)*size+x+(size-rw)/2);
    for (unsigned c=0;c<3;++c) q[c]=uint8_t((rgb[c]+alpha/2)/alpha);
    const auto count=(x1-x0)*(y1-y0);
    q[3]=uint8_t((alpha+count/2)/count);
  }
  WIN32_FILE_ATTRIBUTE_DATA info{};
  if (!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info) ||
      CompareFileTime(&info.ftLastWriteTime,&stamp)!=0) return;
  publish(png,out.data());
  // Let Explorer request the published cache entry. Forcing extraction here
  // would reopen the projection inside the viewer.
  SHChangeNotify(SHCNE_UPDATEITEM,SHCNF_PATHW|SHCNF_FLUSHNOWAIT,path.c_str(),nullptr);
}

Image Session::file(const fs::path& path, const fs::path& jar, bool refresh, bool scan) {
  auto result = request(openFile(path).Get(), formatIndex(path), path, jar, refresh, scan);
  if (!scan) refreshShell(path, !result.hit);
  return result;
}

Image Session::stream(IStream* input, int format, const fs::path& jar) {
  return request(input, format, {}, jar, false, true);
}

Image Session::request(IStream* input, int format, const fs::path& path, const fs::path& jar,
                       bool refresh, bool scan) {
  const auto root = cacheRoot();
  fs::create_directories(root);
  const auto resources = jarIdentity(jar);
  Temporary source(root, extensions[format]);
  // Shell streams can be unnamed and non-seekable. Spool only compressed bytes.
  Image result;
  Digest digest;
  result.png = root / digest.compute(input, resources + extensions[format], path.empty() ? source.path : fs::path{});
  if (!refresh) {
    result.rgba = readPng(result.png);
    if (!result.rgba.empty()) {
      result.hit = true;
      return result;
    }
  }
  if (scan && digest.oversized) throw std::runtime_error("Skipped: input exceeds 10 MiB");

  // Only serialize rendering, never a Shell IStream call. A marshalled Read
  // can dispatch a nested request on the same apartment.
  static thread_local bool rendering = false;
  if (rendering) throw std::runtime_error("Nested thumbnail generation");
  std::lock_guard guard(renderLock);
  struct Reset { bool& flag; ~Reset() { flag = false; } } reset{rendering};
  rendering = true;
  const auto& sourcePath = path.empty() ? source.path : path;
  if (scan && !tuff::vkc::projectionFitsBudget(sourcePath, decodedLimit))
    throw std::runtime_error("Skipped: decoded data exceeds " + std::to_string(decodedLimit >> 20) + " MiB");
  if (baker && resources == resourceKey) {
    baker->resetForNewWorld();
    result.reused = true;
  } else {
    auto fresh = std::make_unique<tuff::vkc::ModelBaker>();
    if (!fresh->init(jar, {}) || (!jar.empty() && !fresh->jar().isOpen()))
      throw std::runtime_error("Unable to initialize resource JAR");
    baker = std::move(fresh);
    resourceKey = resources;
  }

  dda::RenderOptions options;
  options.schematicPath = sourcePath;
  options.clientJarPath = jar;
  dda::Scene scene;
  dda::RenderResult stats;
  std::string error;
  // One reader inflates concurrently with at most three block decoders.
  if (!dda::loadScene(options, scene, stats, error, false, baker.get(), threads-1))
    throw std::runtime_error(error);

  // The viewer renders signs in a separate entity pass. Omit their placeholder
  // block models here, preserving water in waterlogged cells.
  for (size_t i = 0; i < scene.assets.blockInfos.size(); ++i) {
    if (!baker->blockNameOf(uint16_t(i)).ends_with("_sign")) continue;
    auto& block = scene.assets.blockInfos[i];
    block = (block.meta & tuff::vkc::kBlockFlagWaterlogged) ?
      scene.assets.blockInfos[size_t(tuff::vkc::RenderBlockId::Water)] : tuff::vkc::BlockRenderInfo{};
  }
  viewer::Camera camera;
  tuff::vkc::HeadlessSnapshotConfig config;
  config.overrideSky = true;
  config.backgroundRgba = 0;
  std::array<uint8_t, 16*16*4> light;
  light.fill(255);
  tuff::vkc::CpuSnapshotStats timing;
  tuff::vkc::CpuSceneCache cache(scene.world,scene.assets,nullptr,threads);
  auto render = [&](const auto& view, int w, int h) {
    config.width = w;
    config.height = h;
    if (!tuff::vkc::drawCpuFrame(scene.assets,scene.world,light,config,view,cache,
                                 timing,error,result.rgba,threads))
      throw std::runtime_error(error);
    return result.rgba.data();
  };
  config.ssaa = 1;
  camera.fitVisible(scene.bounds, 1., render);
  config.ssaa = 4; // 4 x 4 = 16 independent subpixel rays
  render(camera.view(scene.bounds), size, size);
  publish(result.png, result.rgba.data());
  return result;
}
} // namespace thumb
