#pragma once

#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include "json_lite.hpp"
#include "tuff_render/api.hpp"

namespace tuff::cli {

inline bool validUtf8(const std::string& s) {
  return s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                                          static_cast<int>(s.size()), nullptr, 0) > 0;
}

inline std::string quote(const std::string& s) {
  if (!validUtf8(s)) return "\"Invalid UTF-8 in renderer diagnostic\"";
  std::string out = "\"";
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned char c : s) {
    if (c < 32) {
      out += "\\u00";
      out += hex[c >> 4];
      out += hex[c & 15];
    } else {
      if (c == '"' || c == '\\') out += '\\';
      out += char(c);
    }
  }
  return out + '"';
}

inline std::string handleRequest(const std::string& line, const render::RenderOptions& defaults,
                                 bool& shutdown) {
  std::string id = "null";
  try {
    vkc::json::Value root;
    if (!validUtf8(line) || !vkc::json::parse(line, root, nullptr, true) || !root.isObject())
      throw std::runtime_error("Expected one UTF-8 JSON object");
    if (auto* key = root.find("id")) {
      if (!key->isString()) throw std::runtime_error("id must be a string");
      id = quote(key->strVal);
    }
    const auto type = root.getString("type", root.find("type") ? "" : "render");
    if (type != "render" && type != "shutdown") throw std::runtime_error("Unknown request type");

    auto opts = defaults;
    std::unordered_set<std::string> seen;
    for (const auto& [key, val] : root.objVal) {
      if (!seen.insert(key).second) throw std::runtime_error("Duplicate field: " + key);
      if (key == "id" || key == "type") continue;
      if (type == "shutdown") throw std::runtime_error("Unexpected field: " + key);
      auto number = [&](double lo, double hi, bool integer = false) {
        double n = val.numVal;
        if (!val.isNumber() || !std::isfinite(n) || n < lo || n > hi || (integer && n != std::trunc(n)))
          throw std::runtime_error("Invalid number for " + key);
        return n;
      };
      auto flag = [&]() {
        if (!val.isBool()) throw std::runtime_error("Expected boolean for " + key);
        return val.boolVal;
      };
      if (key == "input" || key == "output") {
        if (!val.isString() || val.strVal.empty() || val.strVal.find('\0') != std::string::npos)
          throw std::runtime_error("Invalid path for " + key);
        (key == "input" ? opts.schematicPath : opts.outputPath) =
            std::u8string(val.strVal.begin(), val.strVal.end());
      } else if (key == "width") opts.width = uint32_t(number(64, 65536, true));
      else if (key == "height") opts.height = uint32_t(number(64, 65536, true));
      else if (key == "ssaa") {
        opts.ssaa = uint32_t(number(1, 4, true));
        if (opts.ssaa == 3) throw std::runtime_error("ssaa must be 1, 2 or 4");
      } else if (key == "yaw") opts.yawDeg = float(number(-360000, 360000));
      else if (key == "pitch") opts.pitchDeg = float(number(-85, 85));
      else if (key == "fov") opts.fovDeg = float(number(1, 140));
      else if (key == "ortho") opts.orthographic = flag();
      else if (key == "transparent") opts.transparent = flag();
      else if (key == "entities") opts.showEntities = flag();
      else if (key == "signs") opts.showSigns = flag();
      else if (key == "rasterEntities") opts.rasterDisplays = flag();
      else throw std::runtime_error("Unknown field: " + key);
    }
    if (type == "shutdown") {
      shutdown = true;
      return "{\"type\":\"shutdown\",\"ok\":true,\"id\":" + id + "}";
    }
    if (opts.schematicPath.empty() || opts.outputPath.empty() ||
        _wcsicmp(opts.outputPath.extension().c_str(), L".png") != 0)
      throw std::runtime_error("Provide input and output (.png) paths");
    if (opts.cameraOverride && (root.find("pitch") || root.find("yaw")))
      throw std::runtime_error("Cannot override yaw or pitch with --camera");
    if (std::filesystem::exists(opts.outputPath) &&
        std::filesystem::equivalent(opts.schematicPath, opts.outputPath))
      throw std::runtime_error("Output cannot replace the input");
    render::RenderResult r{};
    std::string error;
    if (!render::renderSchematic(opts, r, error)) throw std::runtime_error(error);
    std::ostringstream reply;
    reply << "{\"type\":\"result\",\"ok\":true,\"id\":" << id
          << ",\"output\":" << quote(root.find("output")->strVal)
          << ",\"width\":" << r.width << ",\"height\":" << r.height
          << ",\"device\":" << quote(r.deviceName)
          << ",\"timings\":{\"totalMs\":" << r.totalMs << ",\"loadMs\":" << r.loadMs
          << ",\"renderMs\":" << r.renderMs << ",\"pngMs\":" << r.saveMs << "}}";
    return reply.str();
  } catch (const std::exception& e) {
    return "{\"type\":\"result\",\"ok\":false,\"id\":" + id + ",\"error\":" + quote(e.what()) + "}";
  }
}

inline int serve(const render::RenderOptions& defaults) {
  // The renderer writes diagnostics via both printf and cout. Keep the original
  // output pipe exclusively for replies, including during renderer teardown.
  int fd = _dup(_fileno(stdout));
  if (fd == -1) return 1;
  std::unique_ptr<FILE, decltype(&fclose)> pipe(_fdopen(fd, "wb"), fclose);
  if (!pipe) { _close(fd); return 1; }
  if (_dup2(_fileno(stderr), _fileno(stdout)) != 0 || _setmode(_fileno(stdin), _O_BINARY) == -1)
    return 1;
  auto send = [&](const std::string& s) {
    return std::fputs(s.c_str(), pipe.get()) >= 0 && std::fputc('\n', pipe.get()) != EOF &&
           std::fflush(pipe.get()) == 0;
  };
  if (!send("{\"type\":\"ready\",\"protocol\":1}")) return 1;
  constexpr size_t limit = 1024 * 1024;
  std::cin.tie(nullptr);
  std::string line;
  bool shutdown = false;
  while (!shutdown) {
    line.clear();
    bool oversized = false;
    char c;
    while (std::cin.get(c) && c != '\n') {
      if (line.size() < limit) line += c;
      else {
        std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        oversized = true;
        break;
      }
    }
    if (line.empty() && !std::cin) break;
    if (oversized) {
      if (!send(R"({"type":"result","ok":false,"id":null,"error":"Request exceeds 1 MiB"})")) return 1;
    } else if (!send(handleRequest(line, defaults, shutdown))) return 1;
  }
  return std::cin.bad() ? 1 : 0;
}

} // namespace tuff::cli
