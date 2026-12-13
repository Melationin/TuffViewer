// Private installer helper. It is never copied into the portable distribution.
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <stdexcept>
#include <memory>
#include "assets.hpp"
#include "json_lite.hpp"

namespace fs = std::filesystem;
namespace json = tuff::vkc::json;
using Handle = std::unique_ptr<void,decltype(&WinHttpCloseHandle)>;

static void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

static const json::Value& field(const json::Value& value,const char* name) {
  const auto* p = value.find(name);
  require(p != nullptr,"Incomplete Mojang metadata");
  return *p;
}

static std::string sha1(std::string& data) {
  BCRYPT_ALG_HANDLE alg{};
  require(BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA1_ALGORITHM,nullptr,0)==0,"SHA1 provider");
  BYTE bytes[20];
  auto result=BCryptHash(alg,nullptr,0,reinterpret_cast<BYTE*>(data.data()),ULONG(data.size()),bytes,20);
  BCryptCloseAlgorithmProvider(alg,0);
  require(result==0,"SHA1 failed");
  std::string hex;
  for (BYTE b : bytes) {
    hex += "0123456789abcdef"[b>>4];
    hex += "0123456789abcdef"[b&15];
  }
  return hex;
}

static std::string get(HINTERNET session, const std::string& url, bool client=false, size_t size=0) {
  const char* host = client ? "piston-data.mojang.com" : "piston-meta.mojang.com";
  std::string prefix = std::string("https://")+host+"/";
  require(url.starts_with(prefix),"Unexpected download host");
  std::wstring path(url.begin()+prefix.size()-1,url.end());
  Handle connection(WinHttpConnect(session,client ? L"piston-data.mojang.com" : L"piston-meta.mojang.com",
                                   INTERNET_DEFAULT_HTTPS_PORT,0),WinHttpCloseHandle);
  require(bool(connection),"Cannot connect");
  Handle req(WinHttpOpenRequest(connection.get(),L"GET",path.c_str(),nullptr,nullptr,nullptr,
                                WINHTTP_FLAG_SECURE),WinHttpCloseHandle);
  DWORD redirects=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  require(req && WinHttpSetOption(req.get(),WINHTTP_OPTION_REDIRECT_POLICY,&redirects,sizeof(redirects)) &&
          WinHttpSendRequest(req.get(),nullptr,0,nullptr,0,0,0) && WinHttpReceiveResponse(req.get(),nullptr),
          "HTTPS request failed");
  DWORD status=0, n=sizeof(status);
  require(WinHttpQueryHeaders(req.get(),WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
          nullptr,&status,&n,nullptr) && status==200,"Unexpected HTTP response");
  std::string data;
  data.reserve(size);
  int step=-1;
  char buffer[64*1024];
  for (;;) {
    DWORD count=0;
    require(WinHttpReadData(req.get(),buffer,sizeof(buffer),&count),"Interrupted download");
    if (!count) break;
    require(data.size()+count <= (size ? size : 16*1024*1024),"Response too large");
    data.append(buffer,count);
    if (client && int(data.size()*10/size)>step) {
      step=int(data.size()*10/size);
      std::printf("Minecraft Java  %d%%\n",step*10);
      std::fflush(stdout);
    }
  }
  require(!size || size==data.size(),"Incomplete download");
  return data;
}

static void download(const fs::path& dest) {
  Handle session(WinHttpOpen(L"TuffViewer-Setup/0.1",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                             nullptr,nullptr,0),WinHttpCloseHandle);
  require(session && WinHttpSetTimeouts(session.get(),6000,8000,10000,20000),"Network unavailable");
  json::Value manifest;
  require(json::parse(get(session.get(),"https://piston-meta.mojang.com/mc/game/version_manifest_v2.json"),manifest),
          "Invalid manifest");
  const auto& version=field(field(manifest,"latest"),"release").asString();
  require(!version.empty(),"Missing release");
  for (const auto& item:field(manifest,"versions").asArray()) {
    if (field(item,"id").asString()!=version) continue;
    std::printf("Minecraft Java %s\n",version.c_str());
    auto info=get(session.get(),field(item,"url").asString());
    json::Value root;
    require(sha1(info)==field(item,"sha1").asString() && json::parse(info,root),"Invalid version metadata");
    const auto& client=field(field(root,"downloads"),"client");
    const double size=field(client,"size").asDouble();
    require(size>0 && size<=512*1024*1024,"Invalid client size");
    auto bytes=get(session.get(),field(client,"url").asString(),true,size_t(size));
    require(sha1(bytes)==field(client,"sha1").asString(),"Client checksum mismatch");
    std::ofstream stream(dest,std::ios::binary);
    stream.write(bytes.data(),bytes.size());
    stream.close();
    require(bool(stream),"Cannot write client");
    return;
  }
  throw std::runtime_error("No current release");
}

static void validate(const fs::path& path) {
  tuff::vkc::JarArchive archive;
  std::vector<uint8_t> png;
  require(archive.open(path) && archive.hasEntry("assets/minecraft/blockstates/stone.json") &&
          archive.hasEntry("assets/minecraft/models/block/stone.json") &&
          archive.readEntry("assets/minecraft/textures/block/stone.png",png) && png.size()>8,
          "Not a Minecraft Java client");
}

int wmain(int argc,wchar_t** argv) {
  fs::path temp;
  try {
    if (argc==3 && !wcscmp(argv[1],L"--check")) {validate(argv[2]);return 0;}
    require(argc==3,"Expected source and material directory");
    const fs::path folder=argv[2];
    fs::create_directories(folder);
    temp=folder/(L"client-"+std::to_wstring(GetCurrentProcessId())+L".tmp");
    if (!wcscmp(argv[1],L"--download")) download(temp);
    else fs::copy_file(argv[1],temp,fs::copy_options::overwrite_existing);
    validate(temp);
    require(MoveFileExW(temp.c_str(),(folder/L"client.jar").c_str(),
                        MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH),"Cannot save client.jar");
    return 0;
  } catch (const std::exception& e) {
    std::error_code ec;
    if (!temp.empty()) fs::remove(temp,ec);
    std::fprintf(stderr,"%s (Win32 %lu)\n",e.what(),GetLastError());
    return 1;
  }
}
