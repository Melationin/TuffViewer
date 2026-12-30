#include "material_source.hpp"

#include <stdexcept>
#include "assets.hpp"

namespace tuff::vkc {
namespace fs = std::filesystem;

fs::path moduleDirectory(HMODULE module) {
  wchar_t path[32768];
  DWORD n = GetModuleFileNameW(module, path, ARRAYSIZE(path));
  if (!n || n >= ARRAYSIZE(path)) throw std::runtime_error("Cannot locate program directory");
  return fs::path(path).parent_path();
}

fs::path findJar(const fs::path& dir) {
  std::error_code ec;
  const auto fallback = dir / "fallback-4x4.zip";
  const auto installed = dir / "materials";
  if (fs::is_regular_file(installed / "use-4x4",ec) && fs::is_regular_file(fallback,ec))
    return fallback;
  // Explorer can request hundreds of files from the same apartment.
  auto valid = [&](const fs::path& file) {
    if (!fs::is_regular_file(file,ec)) return false;
    static thread_local fs::path cached;
    static thread_local fs::file_time_type stamp{};
    const auto time = fs::last_write_time(file,ec);
    if (!ec && file == cached && time == stamp) return true;
    tuff::vkc::JarArchive zip;
    if (!zip.open(file) || !zip.hasEntry("assets/minecraft/textures/block/stone.png") ||
        !zip.hasEntry("assets/minecraft/blockstates/stone.json")) return false;
    cached=file;
    stamp=time;
    return true;
  };
  if (valid(installed / "client.jar")) return installed / "client.jar";
  for (const auto& file : fs::directory_iterator(dir, ec)) {
    if (!_wcsicmp(file.path().extension().c_str(),L".jar") && valid(file.path())) return file.path();
  }
  wchar_t appData[MAX_PATH]{};
  DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, ARRAYSIZE(appData));
  if (n && n < ARRAYSIZE(appData)) {
    for (const auto& entry : fs::directory_iterator(fs::path(appData)/".minecraft"/"versions", ec)) {
      auto jar = entry.path() / (entry.path().filename().wstring() + L".jar");
      if (valid(jar)) return jar;
    }
  }
  return fs::is_regular_file(fallback,ec) ? fallback : fs::path{};
}

} // namespace tuff::vkc
