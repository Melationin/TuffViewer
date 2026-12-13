#pragma once

#include <windows.h>
#include <objidl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>
#include "model_baker.hpp"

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

fs::path findJar(const fs::path& directory);
inline bool isLowRes(const fs::path& jar) { return jar.filename() == L"fallback-4x4.zip"; }
fs::path moduleDirectory(HMODULE module);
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

// The loading screen and the upload worker share a read-only cache lookup.
Image lookup(const fs::path& path, const fs::path& jar);
void publishOpened(const fs::path& path, const Image& entry, const uint8_t* rgba);
} // namespace thumb
