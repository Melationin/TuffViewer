#pragma once

#include <windows.h>
#include <objidl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>
#include "material_source.hpp"
#include "model_baker.hpp"
#include "load_progress.hpp"

namespace thumb {
namespace fs = std::filesystem;
inline constexpr UINT size = 256;
inline constexpr uint32_t threads = 4;
inline constexpr size_t fileLimit = 10u * 1024 * 1024;
inline constexpr size_t decodedLimit = 50u * 1024 * 1024;
inline constexpr const wchar_t* extensions[] = {L".litematic", L".schem", L".nbt"};
// Separate classes preserve the format even for anonymous Shell streams.
inline constexpr CLSID classes[] = {
  {0x77268921,0xe578,0x443c,{0xb9,0x54,0xf0,0x84,0xbc,0xd4,0x24,0xcd}},
  {0x77268922,0xe578,0x443c,{0xb9,0x54,0xf0,0x84,0xbc,0xd4,0x24,0xcd}},
  {0x77268923,0xe578,0x443c,{0xb9,0x54,0xf0,0x84,0xbc,0xd4,0x24,0xcd}},
};

using tuff::vkc::findJar;
inline bool isLowRes(const fs::path& jar) { return jar.filename() == L"fallback-4x4.zip"; }
using tuff::vkc::moduleDirectory;
int formatIndex(const fs::path& path);

struct Image {
  fs::path png;
  std::vector<uint8_t> rgba;
  bool hit = false, reused = false;
  fs::file_time_type modified{};
};

// Only the resource caches survive between requests.
class Session {
 public:
  Image file(const fs::path& path, const fs::path& jar, bool refresh = false, bool scan = false);
  Image stream(IStream* input, int format, const fs::path& jar);
 private:
  std::mutex renderLock;
  std::unique_ptr<tuff::vkc::ModelBaker> baker;
  std::wstring resourceKey;
  Image request(IStream* input, int format, const fs::path& path, const fs::path& jar, bool refresh, bool scan);
};

// Sample the exact same byte ranges as Explorer during the loader's only read.
struct OpenKey final : tuff::vkc::SourceObserver {
  static constexpr uint64_t chunk=64*1024;
  fs::path path,jar;
  uint64_t length=0,offset=0;
  FILETIME stamp{};
  std::vector<uint8_t> bytes;
  OpenKey(const fs::path&,const fs::path&);
  void consume(const uint8_t*,size_t) noexcept override;
  void saveFrame(std::vector<uint8_t> pixels,unsigned w,unsigned h) const;
};

Image lookup(const fs::path& path, const fs::path& jar);
} // namespace thumb
