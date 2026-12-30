#pragma once

#include <windows.h>
#include <filesystem>

namespace tuff::vkc {

std::filesystem::path moduleDirectory(HMODULE module);
std::filesystem::path findJar(const std::filesystem::path& directory);

} // namespace tuff::vkc
