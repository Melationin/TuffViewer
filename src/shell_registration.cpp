#include "thumbnail.hpp"
#include "../icons/resource.h"
#include <shlobj.h>
#include <iostream>
#include <system_error>

namespace {
using std::wstring;
const wstring classes = L"Software\\Classes\\";
const wstring handler = L"\\ShellEx\\{E357FCCD-A995-4576-B01F-234630154E96}";
const wstring capabilities = L"Software\\TuffViewer\\Capabilities";

void check(LSTATUS rc) {
  if (rc != ERROR_SUCCESS) throw std::system_error(rc, std::system_category());
}

wstring read(HKEY root, const wstring& key, const wchar_t* name = L"") {
  DWORD bytes = 0;
  auto rc = RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes);
  if (rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND) return {};
  check(rc);
  wstring value(bytes / sizeof(wchar_t), L'\0');
  check(RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes));
  value.resize(wcslen(value.c_str()));
  return value;
}

void removeEmpty(wstring key) {
  // Only prune empty keys. Never recursively delete extension or application keys.
  while (key != L"Software" && key != L"Software\\Classes" && key != L"Software\\Classes\\CLSID" &&
         key != L"Software\\Classes\\Applications" && key != L"Software\\RegisteredApplications") {
    HKEY handle{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &handle) != ERROR_SUCCESS) break;
    DWORD children = 0, values = 0;
    auto rc = RegQueryInfoKeyW(handle,nullptr,nullptr,nullptr,&children,nullptr,nullptr,
                               &values,nullptr,nullptr,nullptr,nullptr);
    RegCloseKey(handle);
    if (rc != ERROR_SUCCESS || children || values ||
        RegDeleteKeyW(HKEY_CURRENT_USER,key.c_str()) != ERROR_SUCCESS) break;
    size_t slash = key.rfind(L'\\');
    if (slash == wstring::npos) break;
    key.resize(slash);
  }
}
} // namespace

// Install is opt-in. The viewer and the thumbnail provider never write associations.
int shellRegistration(bool install, bool dryRun, bool associate, bool thumbnails, bool configure) {
  const auto dir = thumb::moduleDirectory(nullptr);
  const auto viewer = dir / L"tuff_viewer.exe";
  const auto dll = dir / L"TuffThumbnail.dll";
  if (install && (!thumb::fs::is_regular_file(viewer) || !thumb::fs::is_regular_file(dll)))
    throw std::runtime_error("Keep TuffThumb.exe, tuff_viewer.exe and TuffThumbnail.dll together.");
  const wstring command = L"\"" + viewer.wstring() + L"\" --open \"%1\"";
  const wstring application = classes + L"Applications\\tuff_viewer.exe";
  // Negative indices identify the icon resource directly, regardless of order.
  const wstring iconPath = L"\"" + viewer.wstring() + L"\",-";
  const wstring appIcon = iconPath + std::to_wstring(IDI_TUFF_VIEWER);
  const wstring fileIcon = iconPath + std::to_wstring(IDI_TUFF_PROJECTION);
  const wstring verb = L"\\shell\\open\\command";
  const auto current = read(HKEY_CURRENT_USER, application+verb);
  if (install && !configure && !current.empty() && current != command)
    throw std::runtime_error("Another copy is registered. Run its uninstaller first.");

  bool writing = false;
  auto entry = [&](const wstring& key, const wstring& name, const wstring& value) {
    if (dryRun) {
      std::cout << (writing ? "Set " : "Remove ") << tuff::vkc::utf8FromWide(key + L" [" + name + L"] " + value) << '\n';
      return;
    }
    if (writing) {
      check(RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name.c_str(), REG_SZ,
                            value.c_str(), DWORD((value.size()+1)*sizeof(wchar_t))));
    } else if (read(HKEY_CURRENT_USER, key, name.c_str()) == value) {
      auto rc = RegDeleteKeyValueW(HKEY_CURRENT_USER, key.c_str(), name.c_str());
      if (rc != ERROR_FILE_NOT_FOUND && rc != ERROR_PATH_NOT_FOUND) check(rc);
      removeEmpty(key);
    }
  };

  // The installer can select either feature independently. An old directory's
  // uninstaller must never remove the associations of a newer installation.
  const bool writeFiles = install && associate;
  const bool writeThumbs = install && thumbnails;
  if (writeFiles || current == command) {
    writing = writeFiles;
    entry(application+verb, L"", command);
    entry(application+L"\\DefaultIcon", L"", appIcon);
    entry(capabilities, L"ApplicationIcon", appIcon);
    entry(application, L"FriendlyAppName", L"Tuff 投影查看器");
    entry(capabilities, L"ApplicationName", L"Tuff 投影查看器");
    entry(capabilities, L"ApplicationDescription", L"预览 Minecraft 投影和结构文件");
    entry(L"Software\\RegisteredApplications", L"Tuff Viewer", capabilities);
  }

  for (int i = 0; i < int(std::size(thumb::extensions)); ++i) {
    const wstring ext = thumb::extensions[i];
    const wstring prog = L"TuffViewer" + ext;
    wchar_t clsid[40]{};
    StringFromGUID2(thumb::classes[i], clsid, ARRAYSIZE(clsid));
    const auto server = classes + L"CLSID\\" + clsid + L"\\InprocServer32";
    if (writeThumbs || read(HKEY_CURRENT_USER,server)==dll.wstring()) {
      writing = writeThumbs;
      entry(server, L"", dll.wstring());
      entry(server, L"ThreadingModel", L"Both");
      entry(classes+prog+handler, L"", clsid);
      const auto other = read(HKEY_CLASSES_ROOT, ext+handler);
      if (!writing || other.empty() || other == clsid)
        entry(classes+ext+handler, L"", clsid);
      else
        std::cout << tuff::vkc::utf8FromWide(ext) << " already has a thumbnail handler.\n";
    }
    if (writeFiles || read(HKEY_CURRENT_USER,classes+prog+verb)==command) {
      writing = writeFiles;
      entry(classes+prog, L"", L"Tuff 投影 " + ext);
      entry(classes+prog+L"\\DefaultIcon", L"", fileIcon);
      entry(classes+prog+verb, L"", command);
      entry(classes+ext+L"\\OpenWithProgids", prog, L"");
      entry(application+L"\\SupportedTypes", ext, L"");
      entry(capabilities+L"\\FileAssociations", ext, prog);
      const auto existing = read(HKEY_CLASSES_ROOT, ext);
      const auto chosen = read(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\"+ext+L"\\UserChoice", L"ProgId");
      if (!writing || (chosen.empty() && (existing.empty() || existing == prog)))
        entry(classes+ext, L"", prog);
      else if (chosen != prog)
        std::cout << tuff::vkc::utf8FromWide(ext) << " keeps its current default app.\n";
    }
  }
  if (!dryRun) {
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (configure) return 0;
    std::cout << (install ?
      "已为当前用户安装投影预览。已有默认应用的文件可右键选择「打开方式」→「Tuff 投影查看器」→「始终」。\n" :
      "已移除当前用户的投影预览关联。缓存和投影文件已保留。\n");
  }
  return 0;
}
