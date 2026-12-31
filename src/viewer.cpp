#include <windows.h>
#include <imm.h>
#include <dwmapi.h>
#include <commdlg.h>
#include <shellapi.h>
#include <chrono>
#include <future>
#include <optional>
#include <utility>

#include "viewer_display.hpp"
#include "viewer_export.hpp"
#include "viewer_stats.hpp"
#include "thumbnail.hpp"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace viewer {
namespace fs = std::filesystem;
using tuff::vkc::utf8FromWide;
using namespace std::chrono_literals;

void setPreviewBorder(HWND window, bool minimal) {
  const COLORREF color = minimal ? RGB(65,74,86) : DWMWA_COLOR_DEFAULT;
  DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &color, sizeof(color));
}

struct Input {
  HWND window{};
  HIMC savedIme{};
  bool locked = false, focused = false;
  bool minimal = false;
  float scale = 1.f;
  int dragButton = -1;
  int captionHeight() const { return minimal ? int(std::round(32*scale)) : 0; }
  int buttonWidth() const { return int(std::round(40*scale)); }
  int rim() const { return minimal ? int(std::round(3*scale)) : 0; }
  POINT saved{};
  float dx = 0, dy = 0, ticks = 0;
  fs::path dropped;

  void unlock() {
    dx = dy = 0;
    dragButton = -1;
    if (!locked) return;
    locked = false;
    if (savedIme) ImmAssociateContext(window, std::exchange(savedIme, nullptr));
    ClipCursor(nullptr);
    SetCursorPos(saved.x, saved.y);
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
  }

  void lock() {
    if (!focused || locked) return;
    dragButton = -1;
    GetCursorPos(&saved);
    RECT client;
    GetClientRect(window, &client);
    POINT center{client.right/2, (client.bottom+captionHeight()-rim())/2};
    ClientToScreen(window, &center);
    RECT clip{center.x, center.y, center.x+1, center.y+1};
    locked = ClipCursor(&clip) != FALSE;
    if (locked) {
      // Shift is a flight control. Detach only this window's IME, without
      // changing the conversion mode shared with other windows.
      savedIme = ImmAssociateContext(window, nullptr);
      SetCursor(nullptr);
    }
  }

  ~Input() { unlock(); }

  // Keep the drag area and the four caption buttons outside the viewport.
  LRESULT hitTest(int x, int y, int w, int h, bool maximized) const {
    if (locked) return HTCLIENT;
    if (!maximized) {
      const int edge = rim();
      const int col = x < edge ? 0 : x >= w-edge ? 2 : 1;
      const int row = y < edge ? 0 : y >= h-edge ? 2 : 1;
      constexpr int hits[3][3] = {{HTTOPLEFT,HTTOP,HTTOPRIGHT},
                                  {HTLEFT,HTCLIENT,HTRIGHT},
                                  {HTBOTTOMLEFT,HTBOTTOM,HTBOTTOMRIGHT}};
      if (row != 1 || col != 1) return hits[row][col];
    }
    if (y < captionHeight() && x < w-4*buttonWidth()) return HTCAPTION;
    return HTCLIENT;
  }
};

LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto* input = reinterpret_cast<Input*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    input = static_cast<Input*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    input->window = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(input));
  }
  if (!input) return DefWindowProcW(hwnd, msg, wp, lp);
  switch (msg) {
    case WM_ERASEBKGND:
      if (input->minimal) return TRUE;
      break;
    case WM_NCCALCSIZE:
      if (input->minimal) return 0;
      break;
    case WM_NCHITTEST:
      if (input->minimal) {
        POINT pt{short(LOWORD(lp)), short(HIWORD(lp))};
        ScreenToClient(hwnd, &pt);
        RECT client{};
        GetClientRect(hwnd, &client);
        return input->hitTest(pt.x, pt.y, client.right, client.bottom, IsZoomed(hwnd));
      }
      break;
    case WM_SETFOCUS: input->focused = true; break;
    case WM_KILLFOCUS:
      input->focused = false;
      input->ticks = 0;
      input->unlock();
      break;
    case WM_MOVE:
    case WM_SIZE:
    case WM_CANCELMODE:
      input->unlock();
      break;
    case WM_KEYDOWN:
      if (wp == VK_ESCAPE) input->unlock();
      break;
    case WM_SETCURSOR:
      if (input->locked) { SetCursor(nullptr); return TRUE; }
      break;
    case WM_MOUSEWHEEL:
      if (input->focused) input->ticks += float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
      if (input->locked) return 0;
      break;
    case WM_INPUT:
      if (input->locked) {
        RAWINPUT raw{};
        UINT bytes = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &bytes,
                            sizeof(RAWINPUTHEADER)) == sizeof(raw) &&
            raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
          input->dx += float(raw.data.mouse.lLastX);
          input->dy += float(raw.data.mouse.lLastY);
        }
      }
      break;
    case WM_DROPFILES: {
      input->unlock();
      HDROP drop = reinterpret_cast<HDROP>(wp);
      wchar_t file[32768]{};
      if (DragQueryFileW(drop, 0, file, ARRAYSIZE(file))) input->dropped = file;
      DragFinish(drop);
      return 0;
    }
    case WM_GETMINMAXINFO:
      if (input->minimal) {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize = {LONG(360*input->scale),LONG(240*input->scale)};
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor)) {
          const auto& r = monitor.rcWork;
          limits->ptMaxPosition = {r.left-monitor.rcMonitor.left,r.top-monitor.rcMonitor.top};
          limits->ptMaxSize = {r.right-r.left,r.bottom-r.top};
        }
        return 0;
      }
      reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {700, 520};
      return 0;
    case WM_DESTROY:
      input->unlock();
      PostQuitMessage(0);
      return 0;
  }
  if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return TRUE;
  return DefWindowProcW(hwnd, msg, wp, lp);
}

fs::path pickFile(HWND window) {
  wchar_t file[32768]{};
  OPENFILENAMEW dialog{sizeof(dialog)};
  dialog.hwndOwner = window;
  dialog.lpstrTitle = L"打开投影";
  dialog.lpstrFilter = L"投影文件 (*.litematic, *.schem, *.nbt)\0*.litematic;*.schem;*.nbt\0\0";
  dialog.lpstrFile = file;
  dialog.nMaxFile = ARRAYSIZE(file);
  dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  return GetOpenFileNameW(&dialog) ? fs::path(file) : fs::path{};
}

constexpr ImU32 mint = IM_COL32(113,226,183,255);
constexpr ImU32 light = IM_COL32(232,238,244,255);
constexpr ImU32 muted = IM_COL32(156,171,188,255);
constexpr ImU32 panel = IM_COL32(24,29,36,255);
constexpr ImU32 line = IM_COL32(50,59,70,255);

void cube(ImDrawList* draw, float x, float y, float r, ImU32 top, ImU32 left, ImU32 right) {
  ImVec2 a{x-r,y-r/2}, b{x,y-r}, c{x+r,y-r/2}, d{x,y};
  ImVec2 e{x-r,y+r/2}, f{x,y+r}, g{x+r,y+r/2};
  draw->AddQuadFilled(a,d,f,e,left);
  draw->AddQuadFilled(d,c,g,f,right);
  draw->AddQuadFilled(a,b,c,d,top);
}

void island(ImDrawList* draw, float x, float y, float scale) {
  // Small isometric grass island in the empty viewport.
  const float r = scale * 14;
  const auto flags = draw->Flags;
  draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;
  for (int i=-2; i<=2; ++i) for (int j=-2; j<=2; ++j) {
    if (std::abs(i)+std::abs(j)>3) continue;
    const float px=x+(i-j)*r, py=y+(i+j)*r/2;
    if (std::abs(i)+std::abs(j)<3)
      cube(draw,px,py+r,r, line,IM_COL32(60,76,94,255),IM_COL32(44,56,74,255));
    const ImU32 grass = (i+j)%2 ? IM_COL32(110,211,165,255) : IM_COL32(135,228,180,255);
    cube(draw,px,py,r,grass,IM_COL32(53,144,119,255),IM_COL32(39,106,99,255));
    if (i==-1 && j==0) {
      for (int k=1;k<=2;++k)
        cube(draw,px,py-k*r,r,muted,IM_COL32(173,126,85,255),IM_COL32(124,85,62,255));
      for (int a=-1; a<=1; ++a) for (int b=-1; b<=1; ++b) {
        cube(draw,px+(a-b)*r,py-3*r+(a+b)*r/2,r,
             mint,IM_COL32(47,169,128,255),IM_COL32(32,121,104,255));
      }
      cube(draw,px,py-4*r,r,IM_COL32(171,242,179,255),
           IM_COL32(83,201,127,255),IM_COL32(48,163,115,255));
    }
  }
  draw->Flags = flags;
}

struct Viewer : ProjectionSession {
  Input& input;
  Display& display;
  fs::path jar, shaderDir;
  static constexpr bool defaultEntityBvh = true;
  bool cpu = false;
  bool entityBvh = defaultEntityBvh;
  bool entityHardwareRT = false;
  Camera camera;
  std::optional<Camera> orbitBeforeFlight;
  std::string loadingName, error;
  int lastWidth = 0, lastHeight = 0;
  double lastMotion = 0;
  bool refine = false, frameRequested = false;
  Quality quality;
  ViewerStats stats;
  bool settingsOpen = false, debugOpen = false, vsync = true, dirty = false;
  float scale;
  ImFont* title;

  Viewer(Input& in, Display& out, const fs::path& dir) : input(in), display(out) {
    jar = thumb::findJar(dir);
    shaderDir = dir / "shaders";
    input.scale = scale = std::clamp(ImGui_ImplWin32_GetDpiScaleForHwnd(input.window), 1.f, 2.f);
    auto& io = ImGui::GetIO();
    if (input.minimal) io.MouseDoubleClickTime = GetDoubleClickTime() / 1000.f;
    wchar_t windows[MAX_PATH]{};
    GetWindowsDirectoryW(windows, MAX_PATH);
    auto font = fs::path(windows) / "Fonts" / "msyh.ttc";
    ImFontConfig cfg;
    cfg.OversampleH = cfg.OversampleV = 1;
    if (fs::exists(font)) {
      io.Fonts->AddFontFromFileTTF(utf8FromWide(font.wstring()).c_str(), 17*scale, &cfg,
                                   io.Fonts->GetGlyphRangesChineseFull());
      static ImVector<ImWchar> headings;
      ImFontGlyphRangesBuilder builder;
      builder.AddText("将投影文件拖到这里");
      builder.BuildRanges(&headings);
      title = io.Fonts->AddFontFromFileTTF(utf8FromWide(font.wstring()).c_str(), 26*scale, &cfg, headings.Data);
    } else {
      title = io.Fonts->AddFontDefault();
    }
    ImGui::GetStyle().WindowPadding = {0,0};
    ImGui::GetStyle().WindowBorderSize = 0;
    ImGui::StyleColorsDark();
    auto& style = ImGui::GetStyle();
    style.WindowRounding = style.ChildRounding = style.PopupRounding = 0;
    style.FrameRounding = style.TabRounding = style.GrabRounding = style.ScrollbarRounding = 0;
    style.ScrollbarSize = 10*scale;
    style.SeparatorTextBorderSize = 1;
    style.SeparatorTextPadding = {0,6*scale};
    auto color = [&](ImGuiCol id, ImU32 value) { style.Colors[id] = ImGui::ColorConvertU32ToFloat4(value); };
    color(ImGuiCol_Text,light);
    color(ImGuiCol_TextDisabled,muted);
    color(ImGuiCol_PopupBg,panel);
    color(ImGuiCol_Border,line);
    color(ImGuiCol_Separator,line);
    color(ImGuiCol_TitleBgActive,line);
    color(ImGuiCol_CheckMark,mint);
    color(ImGuiCol_SliderGrab,mint);
    color(ImGuiCol_SliderGrabActive,IM_COL32(171,252,217,255));
    for (auto id : {ImGuiCol_FrameBg,ImGuiCol_Button,ImGuiCol_Header,ImGuiCol_Tab,ImGuiCol_ScrollbarGrab})
      color(id,IM_COL32(42,51,62,255));
    for (auto id : {ImGuiCol_FrameBgHovered,ImGuiCol_ButtonHovered,ImGuiCol_HeaderHovered,ImGuiCol_TabHovered})
      color(id,IM_COL32(54,72,82,255));
    for (auto id : {ImGuiCol_FrameBgActive,ImGuiCol_ButtonActive,ImGuiCol_HeaderActive,ImGuiCol_TabSelected})
      color(id,IM_COL32(35,88,78,255));
    color(ImGuiCol_TabSelectedOverline,mint);
  }

  ExportOptions exportOptions;
  ExportProgress progress;
  std::future<bool> saving;
  std::future<void> preparingRT;
  fs::path exportPath;
  bool requestExport = false, exportInterrupted = false;
  std::string notice;
  double noticeUntil = 0;

  ~Viewer() {
    progress.cancel = true;
    if (saving.valid()) saving.wait();
  }

  void backgroundControls() {
    dirty |= ImGui::Combo("背景", &quality.background,
                          "当前天空颜色\0纯黑\0透明\0自定义颜色\0");
    if (quality.background == Quality::Custom)
      dirty |= ImGui::ColorEdit3("颜色",quality.color,ImGuiColorEditFlags_NoInputs);
  }

  void exportDialog(float w, float h) {
    const float s = scale;
    if (requestExport) {
      input.unlock();
      error.clear();
      requestExport = false;
      ImGui::OpenPopup("导出 PNG");
    }
    bool save = false;
    ImGui::SetNextWindowPos({w/2,h/2},ImGuiCond_Always,{.5f,.5f});
    ImGui::SetNextWindowSizeConstraints({340*s,0},{w-10*s,h-10*s});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{20*s,18*s});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{10*s,10*s});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{8*s,6*s});
    bool open = true;
    if (ImGui::BeginPopupModal("导出 PNG",&open,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                                               ImGuiWindowFlags_NoSavedSettings)) {
      auto& opts = exportOptions;
      ImGui::PushItemWidth(210*s);
      ImGui::InputInt("宽度 (px)",&opts.width,1,100);
      ImGui::InputInt("高度 (px)",&opts.height,1,100);
      if (ImGui::Button("视口")) { opts.width = lastWidth; opts.height = lastHeight; }
      ImGui::SameLine();
      if (ImGui::Button("1080p")) { opts.width=1920; opts.height=1080; }
      ImGui::SameLine();
      if (ImGui::Button("4K")) { opts.width=3840; opts.height=2160; }
      ImGui::SameLine();
      if (ImGui::Button("8K")) { opts.width=7680; opts.height=4320; }
      if (quality.rayTracing)
        ImGui::SliderInt("光追采样", &opts.pathSamples,1,4096,"%d spp",ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
      else ImGui::Combo("抗锯齿",&opts.aa,"单次采样\0" "2 × 2\0" "4 × 4\0");
      backgroundControls();
      ImGui::PopItemWidth();
      if (!opts.valid()) ImGui::TextColored({1,.6f,.55f,1},"宽高范围为 1 到 65536 像素");
      else ImGui::TextDisabled("保留当前垂直视场角，不含界面和准星");
      ImGui::Separator();
      ImGui::BeginDisabled(!opts.valid());
      ImGui::PushStyleColor(ImGuiCol_Button,IM_COL32(31,111,88,255));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered,IM_COL32(38,137,107,255));
      if (ImGui::Button("选择保存位置",{176*s,36*s})) {
        save = true;
        ImGui::CloseCurrentPopup();
      }
      ImGui::PopStyleColor(2);
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (ImGui::Button("取消",{104*s,36*s}) || ImGui::IsKeyPressed(ImGuiKey_Escape,false))
        ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }
    ImGui::PopStyleVar(3);
    if (!save) return;

    auto name = tuff::vkc::pathFromUtf8(scene->filename).stem().wstring() +
                L"_" + std::to_wstring(exportOptions.width) + L"x" +
                std::to_wstring(exportOptions.height) + L".png";
    std::vector<wchar_t> path(32768);
    std::copy_n(name.data(),std::min(name.size(),path.size()-1),path.data());
    OPENFILENAMEW picker{sizeof(picker)};
    picker.hwndOwner = input.window;
    picker.lpstrTitle = L"导出 PNG";
    picker.lpstrFilter = L"PNG 图像 (*.png)\0*.png\0\0";
    picker.lpstrDefExt = L"png";
    picker.lpstrFile = path.data();
    picker.nMaxFile = DWORD(path.size());
    picker.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&picker)) return;
    exportPath = path.data();
    progress.cancel = false;
    progress.fraction = 0.f;
    saving = std::async(std::launch::async, exportPng, std::ref(*scene), camera, quality,
                        exportOptions, exportPath, std::ref(progress));
  }

  void restoreGpu(const std::string& reason, bool manual = false) {
    input.unlock();
    error.clear();
    requestExport = false;
    loadingName = scene->filename;
    try {
      if (recover(manual)) return;
      error = "GPU 再次失效，已暂停渲染并保留视角。\n" + reason;
    } catch (const std::exception& e) {
      error = std::string("GPU 恢复失败，仍可打开其他投影。\n") + e.what();
    }
  }

  void pollExport() {
    if (!saving.valid() || saving.wait_for(0s) != std::future_status::ready) return;
    dirty = true;
    try {
      notice = saving.get() ? "已导出  " + utf8FromWide(exportPath.filename().wstring()) : "已取消导出";
      noticeUntil = ImGui::GetTime() + 4;
    } catch (const DeviceLost& e) {
      exportInterrupted = true;
      restoreGpu(e.what());
    } catch (const std::exception& e) {
      error = std::string("导出失败    ") + e.what();
    }
  }

  void open(const fs::path& path) {
    if (path.empty() || pending.valid() || saving.valid() || preparingRT.valid()) return;
    input.unlock();
    error.clear();
    auto ext = path.extension().wstring();
    if (_wcsicmp(ext.c_str(), L".litematic") && _wcsicmp(ext.c_str(), L".schem") &&
        _wcsicmp(ext.c_str(), L".nbt")) {
      error = "请选择 .litematic、.schem 或 .nbt 文件";
      return;
    }
    settingsOpen = false;
    loadingName = utf8FromWide(path.filename().wstring());
    dda::RenderOptions options;
    options.backend = cpu ? dda::Backend::Cpu : dda::Backend::Gpu;
    options.schematicPath = path;
    options.clientJarPath = jar;
    options.shaderDir = shaderDir;
    options.rasterDisplays = !entityBvh;
    options.entityHardwareRT = entityHardwareRT;
    try {
      startLoad(std::move(options),false,quality.rayTracing && quality.hardwareRT);
    } catch (const std::exception& e) {
      error = std::string("加载失败    ") + e.what();
    }
  }

  void switchBackend(bool useCpu) {
    if (!scene || pending.valid() || cpu==useCpu) return;
    try {
      auto options=scene->source;
      options.backend=useCpu ? dda::Backend::Cpu : dda::Backend::Gpu;
      loadingName=scene->filename;
      error.clear();
      startLoad(std::move(options),false,quality.rayTracing && quality.hardwareRT);
    } catch (const std::exception& e) {
      error=std::string("切换渲染后端失败    ")+e.what();
    }
  }

  void switchEntityBvh(bool enabled, bool hardware = false) {
    if (!scene || pending.valid() || (entityBvh == enabled && hardware == entityHardwareRT)) return;
    // Entity geometry is partitioned at load time. Keep the current scene and
    // setting until the replacement has been built successfully.
    try {
      auto options = scene->source;
      options.rasterDisplays = !enabled;
      options.entityHardwareRT = enabled && hardware;
      loadingName = scene->filename;
      error.clear();
      startLoad(std::move(options),false,quality.rayTracing && quality.hardwareRT);
    } catch (const std::exception& e) {
      error = std::string("切换实体渲染方式失败    ") + e.what();
    }
  }

  bool previewMotion(int w, int h, float ticks) {
    const auto& io = ImGui::GetIO();
    const auto mouse = io.MousePos;
    const float x = mouse.x-input.rim(), y = mouse.y-input.captionHeight();
    const bool inside = x >= 0 && x < w && y >= 0 && y < h;
    if (!error.empty()) { input.dragButton = -1; return false; }
    if (inside && (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
                   ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Right))) {
      input.lock();
      if (input.locked) orbitBeforeFlight = camera;
      return false;
    }
    bool moved = false;
    if (inside && ticks) {
      camera.zoom(ticks);
      moved = true;
    }
    int& drag = input.dragButton;
    if (drag != -1 && !ImGui::IsMouseDown(drag)) drag = -1;
    if (inside && drag == -1) {
      if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) drag = ImGuiMouseButton_Left;
      else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) drag = ImGuiMouseButton_Right;
    }
    if (drag != -1 && ImGui::IsMouseDragging(drag, 2*scale)) {
      const auto delta = io.MouseDelta;
      if (delta.x || delta.y) {
        camera.orbit(delta.x, delta.y, h);
        moved = true;
      }
    }
    return moved;
  }

  void update(int w, int h, bool overViewport) {
    if (orbitBeforeFlight && !input.locked) {
      camera = *orbitBeforeFlight;
      orbitBeforeFlight.reset();
      dirty = true;
    }
    if (saving.valid()) { input.ticks = 0; return; }
    if (preparingRT.valid()) {
      input.ticks = 0;
      if (preparingRT.wait_for(0s) != std::future_status::ready) return;
      dirty = true;
      try {
        preparingRT.get();
      } catch (const DeviceLost& e) {
        quality.rayTracing = false;
        restoreGpu(e.what());
        return;
      } catch (const std::exception& e) {
        if (quality.hardwareRT) {
          quality.hardwareRT=false;
          error=std::string("硬件光追初始化失败，已切回 DDA    ")+e.what();
        } else {
          quality.rayTracing = false;
          error = std::string("光线追踪初始化失败，已恢复普通模式    ") + e.what();
        }
      }
    }
    const bool popup = ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup);

    if (pending.valid() && pending.wait_for(0s) == std::future_status::ready) {
      try {
        finishLoad();
        const bool loadedBvh = !scene->source.rasterDisplays;
        const bool modeChanged = cpu != scene->onCpu() || entityBvh != loadedBvh || entityHardwareRT != scene->source.entityHardwareRT;
        entityHardwareRT = scene->source.entityHardwareRT;
        entityBvh = loadedBvh;
        cpu = scene->onCpu();
        if (cpu) quality.rayTracing=false;
        if (restoring) {
          notice = "GPU 已恢复，使用较小批次渲染，画质不变。";
          if (exportInterrupted) notice += " 导出已取消，原文件未替换。";
          noticeUntil = ImGui::GetTime()+6;
        }
        exportInterrupted = false;
        if (!restoring && !modeChanged) {
          camera.pose = Camera{}.pose;
        }
        stats.bind(scene->stats, ImGui::GetTime());
        frameRequested = !restoring && !modeChanged;
        dirty = true;
      } catch (const std::exception& e) {
        error = std::string(restoring ? "GPU 恢复失败，仍可打开其他投影。\n" : "加载失败    ") + e.what();
      }
    }
    if (!popup && !pending.valid() && !input.dropped.empty()) open(std::exchange(input.dropped, {}));
    const auto ticks = std::exchange(input.ticks, 0.f);
    if (!scene || pending.valid() || paused) return;
    if (quality.rayTracing && !scene->gpu.rayTracingReady(quality.hardwareRT)) {
      input.unlock();
      try {
        preparingRT = std::async(std::launch::async, [current=scene.get(), hardware=quality.hardwareRT] {
          std::string reason;
          if (!current->prepareRayTracing(reason,hardware)) renderFailure(reason);
        });
        return;
      } catch (const std::exception& e) {
        quality.rayTracing = false;
        error = e.what();
      }
    }
    const bool resized = w != lastWidth || h != lastHeight;
    const bool controls = !popup && input.focused && !ImGui::GetIO().WantTextInput &&
                          !(settingsOpen && ImGui::IsAnyItemActive());
    const bool fit = frameRequested || (!input.minimal && controls && ImGui::IsKeyPressed(ImGuiKey_F, false));
    frameRequested = false;
    bool moving = false;
    if (!fit && controls && input.minimal && !input.locked) {
      moving = previewMotion(w, h, ticks);
    } else if (!fit && controls) {
      auto pressed = [](ImGuiKey a, ImGuiKey b) {
        return int(ImGui::IsKeyDown(a) || ImGui::IsKeyDown(b));
      };
      int forward = pressed(ImGuiKey_W,ImGuiKey_UpArrow) - pressed(ImGuiKey_S,ImGuiKey_DownArrow);
      int right = pressed(ImGuiKey_D,ImGuiKey_RightArrow) - pressed(ImGuiKey_A,ImGuiKey_LeftArrow);
      int up = int(ImGui::IsKeyDown(ImGuiKey_Space)) - int(ImGui::GetIO().KeyShift);
      moving = forward || right || up || input.dx || input.dy;
      if (ticks && (input.locked || overViewport)) camera.wheel(ticks);
      if (input.locked) camera.turn(input.dx, input.dy);
      camera.move(forward, right, up, ImGui::GetIO().DeltaTime);
    }
    input.dx = input.dy = 0;
    const bool unchanged = !fit && !moving && !resized && !dirty;
    if (unchanged && (refine ? ImGui::GetTime()-lastMotion < .13
                             : !quality.rayTracing && scene->passCount >= quality.samples)) return;
    const bool accumulate = unchanged && !refine;
    dirty = false;
    lastWidth = w;
    lastHeight = h;
    refine = moving;
    lastMotion = ImGui::GetTime();
    try {
      if (fit) scene->fitVisible(camera, double(w)/h, quality);
      const auto start = std::chrono::steady_clock::now();
      auto* pixels = scene->draw(camera, w, h, moving, quality, accumulate);
      display.upload(pixels, scene->cfg.width, scene->cfg.height);
      scene->previewUploaded=true;
      ++stats.renders;
      stats.renderMs = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now()-start).count();
    } catch (const DeviceLost& e) {
      restoreGpu(e.what());
    } catch (const std::exception& e) {
      input.unlock();
      paused = true;
      error = std::string("已暂停渲染，仍可重新加载。\n") + e.what();
    }
  }

  void drawSettings(float x, float y, float width, float height) {
    const float s = scale;
    const float header = 42*s;
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled({x,y},{x+width,y+header},panel);
    draw->AddText({x+16*s,y+(header-ImGui::GetFontSize())/2},light,"设置");
    ImGui::SetCursorScreenPos({x+width-header,y});
    if (ImGui::InvisibleButton("##closeSettings",{header,header})) settingsOpen = false;
    const float u = x+width-header/2, v = y+header/2, r = 5*s;
    if (ImGui::IsItemHovered()) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
      draw->AddRectFilled({u-14*s,v-14*s},{u+14*s,v+14*s},line);
    }
    draw->AddLine({u-r,v-r},{u+r,v+r},light,1.4f*s);
    draw->AddLine({u-r,v+r},{u+r,v-r},light,1.4f*s);
    ImGui::SetCursorScreenPos({x,y+header});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16*s,4*s});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {9*s,8*s});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8*s,5*s});
    if (ImGui::BeginChild("settings", {width,height-header}, ImGuiChildFlags_AlwaysUseWindowPadding)) {
      auto heading = [](const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text,mint);
        ImGui::SeparatorText(text);
        ImGui::PopStyleColor();
      };
      constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
      if (ImGui::BeginTabBar("ViewerSettings",ImGuiTabBarFlags_DrawSelectedOverline)) {
        if (ImGui::BeginTabItem("通用")) {
          heading("界面");
          ImGui::Checkbox("显示调试信息", &debugOpen);
          ImGui::SameLine();
          ImGui::TextDisabled("F3");
          ImGui::Checkbox("垂直同步", &vsync);
          heading("Tuff Render");
          bool useCpu=cpu;
          if (ImGui::Checkbox("使用 CPU 渲染", &useCpu)) switchBackend(useCpu);
          ImGui::SetItemTooltip("切换后重新加载投影，保留视角。预览和 PNG 导出使用同一后端。CPU 仅支持 DDA。");
          heading("投影内容");
          ImGui::PushItemWidth(166*s);
          backgroundControls();
          ImGui::PopItemWidth();
          dirty |= ImGui::Checkbox("实体", &quality.entities);
          ImGui::SameLine();
          ImGui::TextDisabled("  %u",scene->entityCount);
          if (!cpu) {
            bool useBvh = entityBvh;
            if (ImGui::Checkbox("实体光线步进（BVH）", &useBvh)) switchEntityBvh(useBvh);
            ImGui::SetItemTooltip("开启后，普通实体和方块展示实体都使用 BVH。关闭时使用光栅化。\n切换会重新加载投影，保留当前视角。");
            if (entityBvh) {
              ImGui::Indent();
              bool hardware = entityHardwareRT;
              ImGui::BeginDisabled(!scene->stats.rayQueryAvailable && !hardware);
              if (ImGui::Checkbox("实体 RT Core 加速", &hardware)) switchEntityBvh(true, hardware);
              ImGui::EndDisabled();
              ImGui::SetItemTooltip("通过 Vulkan Ray Query 加速实体求交，独立于方块光追。\n需要额外显存，密集透明层可能更慢。");
              if (scene->entityRasterFallback)
                ImGui::TextWrapped("实体模型 BVH 不可用，已回退到光栅化。");
              else if (entityHardwareRT && quality.entities && (scene->stats.entityBvhInstances || scene->groupedDisplays) && !scene->stats.entityHardwareRT)
                ImGui::TextWrapped("硬件加速不可用，已回退到软件 BVH。");
              else if (!scene->stats.rayQueryAvailable)
                ImGui::TextDisabled("当前设备不支持 Vulkan Ray Query");
              ImGui::Unindent();
            }
          }
          dirty |= ImGui::Checkbox("告示牌和文字", &quality.signs);
          ImGui::SameLine();
          ImGui::TextDisabled("  %u",scene->signCount);
          ImGui::PushItemWidth(144*s);
          heading("相机");
          dirty |= ImGui::SliderFloat("垂直视场角",&camera.fov,20,110,"%.0f°",clamp);
          ImGui::SliderFloat("鼠标灵敏度",&camera.sensitivity,.1f,4,"%.2f",clamp);
          float speed = float(camera.speed);
          if (ImGui::SliderFloat("格 / 秒",&speed,.01f,100000,"%.2f",clamp | ImGuiSliderFlags_Logarithmic))
            camera.speed = speed;
          ImGui::PopItemWidth();
          ImGui::Spacing();
          if (ImGui::Button("恢复默认设置",{-1,34*s})) {
            switchEntityBvh(defaultEntityBvh);
            quality = {};
            exportOptions.pathSamples = 16;
            camera.speed = 12;
            camera.fov = 45;
            camera.sensitivity = 1;
            debugOpen = false;
            vsync = dirty = true;
          }
          ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("常规画质")) {
          auto old = quality;
          ImGui::PushItemWidth(144*s);
          heading("分辨率与采样");
          if (quality.rayTracing && ImGui::Button("切回常规渲染",{-1,32*s})) {
            quality.rayTracing = false;
            dirty = true;
          }
          ImGui::SliderInt("移动分辨率", &quality.motionPercent,25,100,"%d%%",clamp);
          ImGui::SliderInt("静止分辨率", &quality.stillPercent,25,100,"%d%%",clamp);
          if (cpu) {
            dirty |= ImGui::Combo("静止采样",&quality.cpuAA,"1\0" "4\0" "16\0");
          } else {
            const int levels[] = {1,4,16,32,64};
            int level=0;
            for (int i=0;i<5;++i) if (levels[i]==quality.samples) level=i;
            if (ImGui::Combo("静止采样",&level,"1\0" "4\0" "16\0" "32\0" "64\0")) {
              if (!quality.rayTracing && quality.samples > levels[level]) dirty=true;
              quality.samples=levels[level];
            }
            ImGui::Checkbox("静止自适应批量采样", &quality.adaptiveDdaBatch);
          }
          ImGui::Checkbox("移动抗锯齿  2 × 2",&quality.motionAA);
          if (!cpu) ImGui::Checkbox("远景玻璃过滤",&quality.filterGlass);
          ImGui::BeginDisabled(quality.rayTracing);
          ImGui::Checkbox("体积渲染（距离吸收）", &quality.volumetricTranslucent);
          ImGui::SetItemTooltip("水和染色玻璃越厚，透过的光越少。\n仅用于常规预览和常规 PNG 导出。");
          if (quality.volumetricTranslucent) {
            auto& percent = quality.mediumTransmissionPercent;
            // Log the loss in basis points, offset by one so exact 100% remains reachable.
            float loss = 1.f + (100.f - percent) * 100.f;
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("每格透过率");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::InputFloat("##mediumPercent", &percent, 0.f, 0.f, "%.4f%%"))
              percent = std::isfinite(percent) ? std::clamp(percent,0.f,100.f) : old.mediumTransmissionPercent;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderFloat("##mediumLoss", &loss, 10001.f, 1.f, "",
                                   ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat |
                                   ImGuiSliderFlags_NoInput))
              percent = 100.f - (loss - 1.f) / 100.f;
            ImGui::EndGroup();
            ImGui::SetItemTooltip("每穿过一格水或染色玻璃后保留的光量。越靠近 100%%，调节越精细。\n可直接输入百分比。100%% 保留表面着色，关闭内部吸收。冰和玻璃板不受此项影响。");
          }
          ImGui::EndDisabled();
          heading("光照");
          ImGui::Checkbox("太阳阴影",&quality.shadows);
          ImGui::SliderFloat("日照时间",&quality.timeOfDay,0,1,"%.2f",clamp);
          if (!quality.rayTracing && (old.motionPercent!=quality.motionPercent || old.stillPercent!=quality.stillPercent ||
              old.motionAA!=quality.motionAA || old.filterGlass!=quality.filterGlass ||
              old.volumetricTranslucent!=quality.volumetricTranslucent ||
              old.mediumTransmissionPercent!=quality.mediumTransmissionPercent ||
              old.shadows!=quality.shadows || old.timeOfDay!=quality.timeOfDay)) dirty=true;
          ImGui::PopItemWidth();
          ImGui::EndTabItem();
        }
        if (!cpu && ImGui::BeginTabItem("光线追踪")) {
          ImGui::PushItemWidth(144*s);
          ImGui::Spacing();
          dirty |= ImGui::Checkbox("启用光线追踪（实验性）", &quality.rayTracing);
          heading("路径追踪");
          bool changed=false;
          changed |= ImGui::SliderInt("移动分辨率",&quality.pathMotionPercent,25,100,"%d%%",clamp);
          changed |= ImGui::SliderInt("静止分辨率",&quality.pathStillPercent,25,100,"%d%%",clamp);
          changed |= ImGui::SliderInt("最大反弹次数",&quality.maxBounces,1,16,"%d",clamp);
          changed |= ImGui::SliderFloat("曝光",&quality.exposure,.05f,8.f,"%.2f",clamp);
          changed |= ImGui::SliderFloat("日照时间",&quality.pathTime,0,1,"%.2f",clamp);
          changed |= ImGui::SliderInt("间接光距离",&quality.bounceRange,1,256,"%d 格",clamp);
          changed |= ImGui::SliderFloat("间接光强度",&quality.bounceStrength,0,1,"%.2f",clamp);
          ImGui::BeginDisabled(!scene || !scene->stats.rayQueryAvailable);
          changed |= ImGui::Checkbox("硬件三角形 BVH（实验）", &quality.hardwareRT);
          ImGui::EndDisabled();
          changed |= ImGui::Checkbox("Owen Scrambled Sobol", &quality.owenSobol);
          changed |= ImGui::Checkbox("GGX VNDF 可见法线", &quality.ggxVndf);
          changed |= ImGui::Checkbox("面光源 PDF / MIS", &quality.areaMis);
          dirty |= quality.rayTracing && changed;
          ImGui::Checkbox("静止自适应批量采样", &quality.adaptivePathBatch);
          ImGui::TextDisabled("静止持续采样");
          if constexpr (Quality::hasOidn) {
            heading("降噪");
            // Only changes the displayed image. Still PT redraws every frame.
            ImGui::Checkbox("OIDN 神经网络降噪", &quality.denoise);
            ImGui::BeginDisabled(!quality.denoise);
            ImGui::SliderFloat("降噪强度",&quality.denoiseStrength,0.f,1.f,"%.2f",clamp);
            ImGui::EndDisabled();
          }
          heading("PNG");
          ImGui::SliderInt("导出采样",&exportOptions.pathSamples,1,4096,"%d spp",ImGuiSliderFlags_Logarithmic | clamp);
          ImGui::PopItemWidth();
          ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
      }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
  }

  void drawStats(float top, float bottom, float availableWidth) {
    const float s = scale;
    if (availableWidth < 318*s) return;
    const auto& a = scene->info;
    auto* d = ImGui::GetWindowDrawList();
    const float x = 12*s, y = top+12*s;
    const int rows = std::min((scene->stats.oidnMs>0 ? 14 : 13)+(scene->cfg.hardwareRT ? 2 : 0), int((bottom-y-32*s)/(23*s)));
    if (rows <= 0) return;
    d->AddRectFilled({x,y},{x+298*s,y+(20+rows*23)*s},IM_COL32(14,19,25,219));
    d->PushClipRect({x,y},{x+290*s,bottom-8*s},true);
    int row = 0;
    auto print = [&](ImU32 color, const char* fmt, auto... values) {
      if (row >= rows) return;
      char buf[256];
      std::snprintf(buf,sizeof(buf),fmt,values...);
      d->AddText({x+12*s,y+(10+23*row++)*s},color,buf);
    };
    const char* engine=cpu ? "CPU" : scene->cfg.hardwareRT ? "BVH" : scene->cfg.rayTracing ? "PT" : "DDA";
    print(mint,"界面 %.0f FPS     %s %.0f FPS",stats.uiFps,engine,stats.renderFps);
    if (cpu) print(light,"CPU %u 线程",scene->cpuThreads);
    else if (stats.hasBudget) print(light,"显存 %.0f / %.0f MiB  (预算)",stats.localUsage,stats.localBudget);
    else print(light,"Vulkan 分配 %.1f MiB",scene->stats.vramUsedMB);
    print(light,"内存 %.0f MiB    网格 %.1f MiB",stats.ram,a.gridMB);
    print(light,"%s %.2f ms    重绘 %.2f ms",cpu ? "CPU" : "GPU",scene->gpuMs,stats.renderMs);
    if (refine) print(mint,"%u × %u    移动  %u spp",scene->cfg.width,scene->cfg.height,
                      scene->cfg.ssaa * scene->cfg.ssaa);
    else if (quality.rayTracing)
      print(mint,"%u × %u    光追 %d spp  +%u  %d 次反弹",scene->cfg.width,scene->cfg.height,
            scene->passCount,scene->cfg.ssaa*scene->cfg.ssaa,quality.maxBounces);
    else if (cpu) print(mint,"%u × %u    CPU  %u spp",scene->cfg.width,scene->cfg.height,scene->cfg.ssaa*scene->cfg.ssaa);
    else print(mint,"%u × %u    %s  %d/%d",scene->cfg.width,scene->cfg.height,
               scene->passCount < quality.samples ? "细化" : "缓存",scene->passCount,quality.samples);
    if (scene->cfg.hardwareRT) {
      print(light,"BVH %llu 三角形   %.1f MiB",scene->stats.rtTriangles,scene->stats.rtResident);
      print(light,"网格 %.0f ms   BVH %.0f ms",scene->stats.rtMeshMs,scene->stats.rtBuildMs);
    }
    if (Quality::hasOidn && scene->stats.oidnMs>0)
      print(light,"OIDN %s    %.2f ms",scene->stats.oidnBackend.c_str(),scene->stats.oidnMs);
    if (cpu) print(mint,"实体    软件 BVH");
    else if (scene->stats.reusedEntities)
      print(mint,"实体复用    调度 %u 次    最长 %.1f ms",scene->stats.computeSubmits,scene->stats.peakSubmitMs);
    else
      print(light,"实体 %u 批    调度 %u 次    最长 %.1f ms",scene->stats.entitySubmits,
            scene->stats.computeSubmits,scene->stats.peakSubmitMs);
    print(light,"方块 %llu    区域 %u",a.nonAirBlocks,a.regionCount);
    const char* mode=!quality.entities ? " (关)" : cpu ? " (CPU)" : !entityBvh ? " (光栅)" :
                     scene->entityRasterFallback ? " (回退)" : scene->stats.displayRayGroups ? " (BVH RT 分组)" :
                     scene->stats.entityHardwareRT ? " (BVH RT)" : " (BVH)";
    print(light,"实体 %u%s    告示牌 %u%s",scene->entityCount,mode,
          scene->signCount,quality.signs ? "" : " (关)");
    print(light,"砖块 %u    上传 %.0f ms",a.brickCount,scene->stats.uploadMs);
    print(light,"读取 %.0f ms    打包 %.0f ms",a.loadMs,a.packMs);
    print(light,"X %.1f    Y %.1f    Z %.1f",camera.pose.x,camera.pose.y,camera.pose.z);
    print(light,"偏航 %.1f°    俯仰 %.1f°",camera.pose.yaw*180/Camera::pi,camera.pose.pitch*180/Camera::pi);
    print(muted,"%s",scene->stats.gpuName.c_str());
    d->PopClipRect();
  }

  void leaveMinimal() {
    input.unlock();
    auto window = input.window;
    RECT previous{};
    GetWindowRect(window, &previous);
    const auto style = GetWindowLongPtrW(window,GWL_STYLE);
    const LONG viewportWidth = previous.right-previous.left-2*input.rim();
    const LONG viewportHeight = previous.bottom-previous.top-input.captionHeight()-input.rim();
    input.minimal = false;
    setPreviewBorder(window, false);
    UINT flags = SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER;
    if (IsZoomed(window)) {
      SetWindowPos(window, nullptr, 0,0,0,0, flags | SWP_NOMOVE | SWP_NOSIZE);
    } else {
      // Keep the rendered area at its current size if the monitor has room
      // for the native frame and the regular toolbars.
      MONITORINFO monitor{sizeof(monitor)};
      GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
      const auto& work = monitor.rcWork;
      RECT r{0,0,viewportWidth,viewportHeight+LONG(std::round(52*scale)+std::round(34*scale))};
      AdjustWindowRectEx(&r, DWORD(style), FALSE, WS_EX_ACCEPTFILES);
      const LONG width = std::min(work.right-work.left, std::max(700L, r.right-r.left));
      const LONG height = std::min(work.bottom-work.top, std::max(520L, r.bottom-r.top));
      const LONG x = std::clamp((previous.left+previous.right-width)/2,work.left,work.right-width);
      const LONG y = std::clamp((previous.top+previous.bottom-height)/2,work.top,work.bottom-height);
      SetWindowPos(window, nullptr, x,y,width,height,flags);
    }
    dirty = true;
  }

  void drawProgress(float w, float top, float viewportBottom, int percent, bool details) {
    auto* draw = ImGui::GetWindowDrawList();
    const float s = scale;
    const float width = std::round(std::min(w*.62f,320*s));
    const float x = std::round((w-width)*.5f);
    const float height = std::round(5*s);
    const float bar = std::round((top+viewportBottom-height)*.5f);
    const float bottom = bar+height;
    const float end = x+width*percent*.01f;
    draw->AddRectFilled({x,bar},{x+width,bottom},line);
    draw->AddRectFilled({x,bar},{end,bottom},mint);
    // Activity during driver calls must not advance the reported percentage.
    if (end > x) {
      const float sweep = 54*s;
      const float pos = x-sweep+float(std::fmod(ImGui::GetTime()*.65,1.))*(end-x+sweep);
      draw->PushClipRect({x,bar},{end,bottom},true);
      draw->AddRectFilledMultiColor({pos,bar},{pos+sweep,bottom},0,IM_COL32(255,255,255,150),
                                   IM_COL32(255,255,255,150),0);
      draw->PopClipRect();
    }
    if (!details) return;
    char value[12];
    std::snprintf(value,sizeof(value),"%d%%",percent);
    draw->AddText({x,bar-31*s},light,loadStage(percent));
    draw->AddText({x+width-ImGui::CalcTextSize(value).x,bar-31*s},mint,value);
    const char* name = restoring ? "正在恢复 GPU 和当前视角" : loadingName.c_str();
    const float y = bottom+13*s;
    if (ImGui::CalcTextSize(name).x > width) {
      const char* cut = nullptr;
      ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(),width-ImGui::CalcTextSize("...").x,
                                     0,name,nullptr,&cut);
      draw->AddText({x,y},muted,(std::string(name,cut)+"...").c_str());
    } else draw->AddText({x,y},muted,name);
  }

  void drawLogo(ImDrawList* d, float x, float y, float r) const {
    if (auto icon = display.appIcon())
      d->AddImage(icon,{x-r,y-r},{x+r,y+r});
    else
      cube(d,x,y,r*.75f,mint,IM_COL32(56,176,149,255),IM_COL32(36,124,112,255));
  }

  bool drawPreviewFrame(float w, float top, float bottom) {
    auto* d = ImGui::GetWindowDrawList();
    const float s = scale, rim = float(input.rim()), bw = float(input.buttonWidth());
    const float controls = w-4*bw, cy = std::floor(top/2);
    const bool loading = pending.valid();
    d->AddRectFilled({0,0},{w,bottom+rim},panel);
    if (!loading && scene && display.preview()) {
      d->AddImage(display.preview(),{rim,top},{w-rim,bottom});
    } else {
      d->AddRectFilled({rim,top},{w-rim,bottom},IM_COL32(16,20,26,255));
    }

    // Keep all controls, labels and transient status in the compact caption.
    const auto button = [&](int index, const char* id) {
      float left = controls+index*bw;
      ImGui::SetCursorScreenPos({left,0});
      bool clicked = ImGui::InvisibleButton(id,{bw,top});
      if (ImGui::IsItemHovered() && !input.locked) {
        d->AddRectFilled({left,0},{left+bw,top},index==3 ? IM_COL32(197,45,59,255) : line);
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
      }
      return clicked && !input.locked;
    };
    const float pen = std::max(1.f,std::round(s)), r = std::round(5*s);
    float x = std::floor(controls+bw*.5f);
    bool expand = button(0,"##fullViewer");
    const bool explain = ImGui::IsItemHovered() && !input.locked;
    d->AddRect({x-7*s,cy-r},{x+7*s,cy+r},mint,0,0,pen);
    d->AddLine({x+2*s,cy-r},{x+2*s,cy+r},mint,pen);
    d->AddRectFilled({controls+bw,cy-7*s},{controls+bw+1,cy+7*s},line);

    x += bw;
    if (button(1,"##minimize")) PostMessageW(input.window,WM_SYSCOMMAND,SC_MINIMIZE,0);
    d->AddLine({x-r,cy},{x+r,cy},light,pen);
    x += bw;
    const bool maximized = IsZoomed(input.window);
    if (button(2,"##maximize"))
      PostMessageW(input.window,WM_SYSCOMMAND,maximized ? SC_RESTORE : SC_MAXIMIZE,0);
    if (maximized) {
      d->AddLine({x-r+2*s,cy-r},{x+r,cy-r},light,pen);
      d->AddLine({x+r,cy-r},{x+r,cy+r-2*s},light,pen);
      d->AddRect({x-r,cy-r+2*s},{x+r-2*s,cy+r},light,0,0,pen);
    } else d->AddRect({x-r,cy-r},{x+r,cy+r},light,0,0,pen);
    x += bw;
    if (button(3,"##close")) PostMessageW(input.window,WM_CLOSE,0,0);
    d->AddLine({x-r,cy-r},{x+r,cy+r},light,pen);
    d->AddLine({x+r,cy-r},{x-r,cy+r},light,pen);

    drawLogo(d,18*s,cy,12*s);
    const float fontSize = std::round(14*s), y = std::round(cy-fontSize/2);
    auto* font = ImGui::GetFont();
    float right = controls-12*s;
    const int percent = loadPercent.load(std::memory_order_relaxed);
    if (loading) {
      char value[12];
      std::snprintf(value,sizeof(value),"%d%%",percent);
      right -= font->CalcTextSizeA(fontSize,FLT_MAX,0,value).x;
      d->AddText(font,fontSize,{right,y},mint,value);
      right -= 10*s;
      drawProgress(w,top,bottom,percent,false);
    }
    const char* label = explain ? "退出极简模式" : !error.empty() ? "打开完整模式查看错误" :
                        loading ? loadStage(percent) :
                        scene ? scene->filename.c_str() : loadingName.c_str();
    d->PushClipRect({32*s,0},{right,top},true);
    d->AddText(font,fontSize,{34*s,y},error.empty() || explain ? light : IM_COL32(255,151,144,255),label);
    d->PopClipRect();
    return expand;
  }

  static const char* loadStage(int percent) {
    using P = tuff::vkc::LoadProgress;
    if (percent < P::Decode) return "读取材质资源";
    if (percent < P::FinishDecode) return "读取并解码投影";
    if (percent < P::Merge) return "整理方块数据";
    if (percent < P::Atlas) return "合并投影区域";
    if (percent < P::Entities) return "生成方块模型与贴图";
    if (percent < P::Signs) return "生成实体模型";
    if (percent < P::Bounds) return "生成告示牌";
    if (percent < P::Device) return "计算投影范围";
    if (percent < P::Textures) return "初始化 GPU";
    if (percent < P::Voxels) return "上传贴图";
    if (percent < P::Lighting) return "上传方块数据";
    if (percent < P::Graphics) return "准备光照数据";
    if (percent < P::Pipeline) return "上传实体模型";
    if (percent < P::SinglePipeline) return "创建多采样管线";
    if (percent < P::Ready) return "创建单采样管线";
    return "加载完成";
  }

  // Toolbar icons use the same logical grid at every display scale.
  enum class Action { Open, Fit, Settings, Export, Retry };
  bool tool(Action action, float x, float y, float width, const char* text,
            const char* help, bool compact, bool disabled) {
    auto* d = ImGui::GetWindowDrawList();
    const float s = scale, height = 32*s;
    const bool primary = action==Action::Export || action==Action::Retry || !scene;
    const bool selected = action==Action::Settings && settingsOpen;
    ImGui::SetCursorScreenPos({x,y});
    ImGui::BeginDisabled(disabled);
    const bool clicked = ImGui::InvisibleButton(text,{width,height});
    const bool hover = ImGui::IsItemHovered();
    const bool down = ImGui::IsItemActive();
    if (hover) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{10*s,6*s});
        ImGui::SetTooltip("%s",help);
        ImGui::PopStyleVar();
      }
    }
    ImGui::EndDisabled();
    const ImU32 bg = primary ? (down ? IM_COL32(80,185,149,255) : hover ? IM_COL32(151,241,204,255) : mint)
                             : down || selected ? IM_COL32(35,76,69,255) : hover ? line : 0;
    const ImU32 fg = primary ? IM_COL32(12,41,35,255) : selected ? mint : light;
    if (bg) d->AddRectFilled({x,y},{x+width,y+height},bg);
    const auto size = ImGui::CalcTextSize(text);
    const float mid = std::round(y+height/2);
    const float center = std::round(x+(width-(compact ? 0 : size.x+8*s))/2);
    if (!compact) d->AddText({center+16*s,std::round(mid-size.y/2)},fg,text);
    auto stroke = [&](float a,float b,float c,float e) {
      d->AddLine({center+a*s,mid+b*s},{center+c*s,mid+e*s},fg,1.45f*s);
    };
    switch (action) {
      case Action::Open:
        stroke(-7,6,-7,-6); stroke(-7,-6,-2,-6); stroke(-2,-6,0,-4);
        stroke(0,-4,6,-4); stroke(6,-4,6,-1); stroke(-7,6,-5,-1);
        stroke(-5,-1,8,-1); stroke(8,-1,6,6); stroke(6,6,-7,6);
        break;
      case Action::Fit:
        for (int a : {-1,1}) for (int b : {-1,1}) {
          stroke(7*a,3*b,7*a,7*b); stroke(7*a,7*b,3*a,7*b);
        }
        d->AddCircleFilled({center,mid},2*s,fg);
        break;
      case Action::Settings:
        for (int i : {-1,1}) {
          stroke(-7,i*4,i*3-2,i*4); stroke(i*3+2,i*4,7,i*4);
          d->AddCircle({center+i*3*s,mid+i*4*s},2.2f*s,fg,16,1.4f*s);
        }
        break;
      case Action::Export:
        stroke(0,-7,0,2); stroke(-4,-1,0,3); stroke(0,3,4,-1);
        stroke(-7,2,-7,7); stroke(7,2,7,7); stroke(-7,7,7,7);
        break;
      case Action::Retry:
        d->PathArcTo({center,mid},6*s,-.25f,4.7f);
        d->PathStroke(fg,0,1.5f*s);
        stroke(-3,-8,1,-6); stroke(-3,-3,1,-6);
        break;
    }
    if (disabled) d->AddRectFilled({x,y},{x+width,y+height},IM_COL32(24,29,36,125));
    return clicked;
  }

  void drawStatus(float w, float y) {
    const float s = scale, font = std::round(15*s);
    auto* d = ImGui::GetWindowDrawList();
    auto* face = ImGui::GetFont();
    auto width = [&](const char* str) { return face->CalcTextSizeA(font,FLT_MAX,0,str).x; };
    auto draw = [&](float x, const char* str, ImU32 color) {
      d->AddText(face,font,{std::round(x),std::round(y-font/2)},color,str);
    };
    const auto& info = scene->info;
    char status[128];
    if (scene->fallback) std::snprintf(status,sizeof(status),"使用备用材质");
    else if (thumb::isLowRes(scene->source.clientJarPath) && !input.locked)
      std::snprintf(status,sizeof(status),"内置材质 4 × 4");
    else if (input.locked) std::snprintf(status,sizeof(status),"%.2f 格 / 秒",camera.speed);
    else std::snprintf(status,sizeof(status),"%d × %d × %d",info.sizeX,info.sizeY,info.sizeZ);
    float right = w-16*s-width(status);
    if (right > 192*s) draw(right,status,muted);
    else right=w;
    const char* mode = cpu ? "CPU DDA" : quality.rayTracing ? "光线追踪" : "常规渲染";
    if (right > 490*s) {
      right -= width(mode)+24*s;
      draw(right,mode,mint);
    }
    float x=16*s;
    auto hint = [&](const char* key, const char* meaning) {
      const float end=x+width(key)+12*s;
      if (end+width(meaning)+20*s > right) return;
      d->AddRectFilled({x,y-10*s},{end,y+10*s},line);
      draw(x+6*s,key,light);
      draw(end+6*s,meaning,muted);
      x=end+width(meaning)+24*s;
    };
    if (settingsOpen) {
      hint("Esc","关闭设置");
      hint("F3","调试信息");
    } else {
      if (input.locked) hint("Esc","释放鼠标");
      else hint("左键","进入漫游");
      hint("WASD","移动");
      if (input.locked) hint("空格 / Shift","升降");
      hint("滚轮","调整移速");
    }
  }

  void ui() {
    const auto& io = ImGui::GetIO();
    const float w = io.DisplaySize.x, h = io.DisplaySize.y, s = scale;
    const float top = input.minimal ? float(input.captionHeight()) : std::round(52*s);
    const float bottom = input.minimal ? h-input.rim() : h-std::round(34*s);
    if (w <= 2*input.rim() || bottom <= top) return;
    pollExport();
    const bool popup = ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup);
    if (!input.minimal && scene && !popup && ImGui::IsKeyPressed(ImGuiKey_F3,false)) debugOpen = !debugOpen;
    if (!input.minimal && scene && !pending.valid() && !preparingRT.valid() && !paused && !popup && !saving.valid() && ImGui::IsKeyPressed(ImGuiKey_F2,false)) {
      input.unlock();
      settingsOpen = !settingsOpen;
    }
    if (!popup && settingsOpen && ImGui::IsKeyPressed(ImGuiKey_Escape,false) && !io.WantTextInput)
      settingsOpen = false;
    const float settingsX = std::max(0.f,w-322*s);
    const bool overViewport = ImGui::IsMouseHoveringRect({0,top},{settingsOpen ? settingsX : w,bottom},false);
    update(int(w)-2*input.rim(), int(bottom-top), overViewport);
    stats.tick(ImGui::GetTime());
    const bool exporting = saving.valid();
    const bool busy = pending.valid() || exporting || preparingRT.valid();
    ImGui::SetNextWindowPos({0,0});
    ImGui::SetNextWindowSize({w,h});
    ImGui::Begin("##main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse |
                 ImGuiWindowFlags_NoSavedSettings);
    auto* d = ImGui::GetWindowDrawList();
    const float cx = w/2, cy = (top+bottom)/2;
    auto label = [d](float x, float y, ImU32 color, const char* str, bool center=false) {
      const ImVec2 extent = ImGui::CalcTextSize(str);
      d->AddText({std::round(x-(center ? extent.x/2 : 0)), std::round(y-extent.y/2)}, color, str);
    };
    bool choose = false;
    const bool expand = input.minimal && drawPreviewFrame(w,top,bottom);
    if (!input.minimal) {
      choose = !popup && !busy && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O,false);
      d->AddRectFilled({0,0},{w,top},panel);
      d->AddRectFilled({0,bottom},{w,h},panel);
      drawLogo(d,29*s,top/2,18*s);
      if (scene) {
        const bool compact = w < 590*s;
        const bool disabled = busy || input.locked;
        float right = w-14*s;
        auto action = [&](Action kind, float width, const char* text, const char* help) {
          const float bw = (compact ? 38 : width)*s;
          right -= bw;
          bool pressed=tool(kind,right,top/2-16*s,bw,text,help,compact,disabled);
          right -= 5*s;
          return pressed;
        };
        if (paused) {
          if (action(Action::Retry,116,"重试渲染","重试渲染")) restoreGpu("",true);
        } else {
          if (action(Action::Export,118,"导出 PNG","导出 PNG    Ctrl + E")) requestExport = true;
          right -= 8*s;
          if (action(Action::Settings,82,"设置","设置    F2")) settingsOpen = !settingsOpen;
          if (action(Action::Fit,82,"取景","自动取景    F")) {
            settingsOpen = false;
            frameRequested = true;
          }
          if (!busy && !popup && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_E,false)) requestExport = true;
        }
        choose |= action(Action::Open,82,"打开","打开投影    Ctrl + O");
        const auto& name = scene->filename;
        const float start = 54*s;
        const float available = right-start-12*s;
        if (available > 30*s) {
          if (ImGui::CalcTextSize(name.c_str()).x > available) {
            const char* end = nullptr;
            ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(),available-ImGui::CalcTextSize("...").x,
                                            0,name.c_str(),nullptr,&end);
            label(start,top/2,light,(std::string(name.c_str(),end)+"...").c_str());
            if (!popup && !input.locked && ImGui::IsMouseHoveringRect({start,0},{right,top})) {
              ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{10*s,6*s});
              ImGui::SetTooltip("%s",name.c_str());
              ImGui::PopStyleVar();
            }
          } else label(start,top/2,light,name.c_str());
        }
        if (quality.background == Quality::Transparent) {
          const float cell = std::round(16*s);
          d->AddRectFilled({0,top},{w,bottom},IM_COL32(66,74,84,255));
          for (int row=0; top+row*cell<bottom; ++row) {
            float y=top+row*cell;
            for (float x=(row%2)*cell; x<w; x+=2*cell)
              d->AddRectFilled({x,y},{std::min(w,x+cell),std::min(bottom,y+cell)},IM_COL32(91,100,112,255));
          }
        }
        if (display.preview()) d->AddImage(display.preview(),{0,top},{w,bottom});
        if (!paused && !popup && !busy && !input.locked && overViewport && error.empty() &&
            !ImGui::IsAnyItemActive() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
          if (settingsOpen) settingsOpen = false;
          else input.lock();
        }
        if (!busy && debugOpen) drawStats(top, bottom, settingsOpen ? settingsX : w);
        if (!paused && !busy && settingsOpen) drawSettings(settingsX, top, w-settingsX, bottom-top);
        if (!busy && !paused) drawStatus(w,(bottom+h)/2);
      } else {
        label(54*s,top/2,light,"Tuff 投影查看器");
        const char* engine = "Vulkan  /  DDA";
        label(w-20*s-ImGui::CalcTextSize(engine).x,top/2,muted,engine);
        for (float x=std::fmod(cx,26*s); x<w; x+=26*s)
          for (float y=top+15*s; y<bottom; y+=26*s)
            d->AddCircleFilled({x,y},1.f*s,IM_COL32(39,46,56,255),6);
        const float artScale = std::clamp((bottom-top-155*s)/118.f,0.f,s);
        const bool showArt = artScale >= .45f*s;
        const float headingY = cy-31*s+(showArt ? 59*artScale : 0);
        if (showArt) island(d,cx,headingY-32*s-46*artScale,artScale);
        ImGui::PushFont(title);
        label(cx,headingY,light,"将投影文件拖到这里",true);
        ImGui::PopFont();
        label(cx,headingY+34*s,muted,".litematic      /      .schem      /      .nbt",true);
        choose |= tool(Action::Open,cx-82*s,headingY+63*s,164*s,"打开投影","打开投影    Ctrl + O",false,busy);
        label(20*s,(bottom+h)/2,muted,"Ctrl + O   打开投影");
        const auto name = thumb::isLowRes(jar) ? std::string("内置材质 4 × 4") :
            jar.empty() ? std::string("自动查找客户端材质") : utf8FromWide(jar.filename().wstring());
        label(w-20*s-ImGui::CalcTextSize(name.c_str()).x,(bottom+h)/2,muted,name.c_str());
      }
    }
    if (input.locked) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_None);
      for (float t : {3.f,1.f}) {
        ImU32 color = t>1 ? IM_COL32(0,0,0,150) : IM_COL32_WHITE;
        d->AddLine({cx-8*s,cy},{cx+8*s,cy},color,t*s);
        d->AddLine({cx,cy-8*s},{cx,cy+8*s},color,t*s);
      }
    }
    if (exporting) {
      d->AddRectFilled({0,top},{w,bottom},IM_COL32(14,17,21,193));
      const float fraction = progress.fraction.load();
      char message[128];
      std::snprintf(message,sizeof(message),"正在导出 PNG    %d × %d    %.0f%%",
                    exportOptions.width,exportOptions.height,100*fraction);
      label(cx,cy-44*s,light,message,true);
      d->AddRectFilled({cx-140*s,cy-10*s},{cx+140*s,cy-4*s},line);
      d->AddRectFilled({cx-140*s,cy-10*s},{cx+(280*fraction-140)*s,cy-4*s},mint);
      ImGui::SetCursorScreenPos({cx-65*s,cy+18*s});
      if (ImGui::Button("取消导出",{130*s,34*s}) || ImGui::IsKeyPressed(ImGuiKey_Escape,false))
        progress.cancel = true;
    } else if (pending.valid() && !input.minimal) {
      d->AddRectFilled({0,top},{w,bottom},IM_COL32(21,26,32,255));
      drawProgress(w,top,bottom,loadPercent.load(std::memory_order_relaxed),true);
    } else if (preparingRT.valid()) {
      d->AddRectFilled({0,top},{w,bottom},IM_COL32(14,17,21,240));
      const float t = float(ImGui::GetTime()*4);
      d->PathArcTo({cx,cy-42*s},15*s,t,t+4.6f,32);
      d->PathStroke(mint,0,3*s);
      label(cx,cy+10*s,light,"正在准备光线追踪",true);
      label(cx,cy+44*s,muted,loadingName.c_str(),true);
    }
    if (!input.minimal && !busy && !paused && scene) exportDialog(w,h);
    if (!input.minimal && !busy && error.empty() && ImGui::GetTime() < noticeUntil) {
      const float half = std::min(w/2,ImGui::CalcTextSize(notice.c_str()).x/2+16*s);
      d->AddRectFilled({cx-half,bottom-58*s},{cx+half,bottom-14*s},panel);
      label(cx,bottom-36*s,mint,notice.c_str(),true);
    }
    if (!input.minimal && !error.empty()) {
      const float width = std::min(620*s,w-40*s);
      const float x = cx-width/2;
      const float wrap = std::max(40*s,width-110*s);
      auto height = ImGui::CalcTextSize(error.c_str(),nullptr,false,wrap).y+36*s;
      d->AddRectFilled({x,top+14*s},{x+width,top+14*s+height},IM_COL32(73,39,43,255));
      d->AddText(nullptr,0,{x+16*s,top+32*s},IM_COL32(255,205,196,255),error.c_str(),nullptr,wrap);
      ImGui::SetCursorScreenPos({x+width-80*s,top+height/2-2*s});
      if (ImGui::Button("关闭",{66*s,32*s}) ||
          ImGui::IsKeyPressed(ImGuiKey_Escape,false)) error.clear();
    }
    ImGui::End();
    if (expand) leaveMinimal();
    if (choose) {
      input.unlock();
      open(pickFile(input.window));
    }
  }
};

} // namespace viewer

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) try {
  using namespace viewer;
  ImGui_ImplWin32_EnableDpiAwareness();
  // The registered file association uses --open. Starting the application
  // itself (or passing a plain CLI path) keeps the regular interface.
  Input input;
  bool cpu = false, volumetric = false, entityBvh = Viewer::defaultEntityBvh, entityHardwareRT = false;
  fs::path path, jar;
  int argc = 0;
  auto argv = CommandLineToArgvW(GetCommandLineW(),&argc);
  for (int i=1; i<argc; ++i) {
    if (wcscmp(argv[i],L"--jar")==0 && i+1<argc) jar=argv[++i];
    else if (wcscmp(argv[i],L"--cpu")==0) cpu = true;
    else if (wcscmp(argv[i],L"--open")==0) input.minimal = true;
    else if (wcscmp(argv[i],L"--raster-displays")==0) entityBvh = entityHardwareRT = false;
    else if (wcscmp(argv[i],L"--rt-entities")==0) entityBvh = entityHardwareRT = true;
    else if (wcscmp(argv[i],L"--bvh-displays")==0 || wcscmp(argv[i],L"--bvh-entities")==0) { entityBvh = true; entityHardwareRT = false; }
    else if (wcscmp(argv[i],L"--volumetric")==0) volumetric = true;
    else path=argv[i];
  }
  LocalFree(argv);
  input.minimal &= !path.empty();
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.hInstance = instance;
  wc.hIcon = LoadIconW(instance,MAKEINTRESOURCEW(IDI_TUFF_VIEWER));
  wc.hIconSm = static_cast<HICON>(LoadImageW(instance,MAKEINTRESOURCEW(IDI_TUFF_VIEWER),
      IMAGE_ICON,GetSystemMetrics(SM_CXSMICON),GetSystemMetrics(SM_CYSMICON),LR_SHARED));
  wc.lpfnWndProc = windowProc;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"TuffProjectionViewer";
  if (!RegisterClassExW(&wc)) throw std::runtime_error("Window registration failed");
  RECT area{};
  SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);
  DWORD style = WS_OVERLAPPEDWINDOW;
  std::wstring title = L"Tuff  投影查看器";
  if (input.minimal) {
    POINT cursor{};
    MONITORINFO monitor{sizeof(monitor)};
    if (GetCursorPos(&cursor) && GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor))
      area = monitor.rcWork;
    title = path.filename().wstring() + L"  —  Tuff";
  }
  const int w = input.minimal ? std::min(1120L, (area.right-area.left)*3/4)
                              : std::min(1440L, (area.right-area.left)*9/10);
  const int h = input.minimal ? std::min(760L, (area.bottom-area.top)*3/4)
                              : std::min(900L, (area.bottom-area.top)*9/10);
  HWND window = CreateWindowExW(WS_EX_ACCEPTFILES,wc.lpszClassName,title.c_str(),
      style,(area.left+area.right-w)/2,(area.top+area.bottom-h)/2,w,h,
      nullptr,nullptr,instance,&input);
  if (!window) throw std::runtime_error("Window creation failed");
  if (input.minimal) setPreviewBorder(window,true);
  RAWINPUTDEVICE mouse{1,2,0,window};
  if (!RegisterRawInputDevices(&mouse,1,sizeof(mouse))) throw std::runtime_error("Mouse registration failed");
  Display display(window);
  wchar_t exe[32768]{};
  GetModuleFileNameW(nullptr,exe,ARRAYSIZE(exe));
  Viewer app(input,display,fs::path(exe).parent_path());
  app.cpu = cpu;
  app.entityBvh = entityBvh;
  app.entityHardwareRT = entityHardwareRT;
  app.quality.volumetricTranslucent = volumetric;
  if (!jar.empty()) app.jar = jar;
  app.open(path);
  // Build the font atlas and submit the first frame before revealing the window.
  bool shown = false;
  for (;;) {
    MSG msg;
    while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
      if (msg.message == WM_QUIT) return 0;
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (shown && IsIconic(window)) { WaitMessage(); continue; }
    if (!display.begin()) {
      input.unlock();
      MsgWaitForMultipleObjectsEx(0,nullptr,250,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
      continue;
    }
    app.ui();
    if (display.present(shown && app.vsync)) {
      if (!shown) {
        ShowWindow(window,show);
        shown = true;
      }
      app.afterPresent();
    }
    if (!input.focused && !app.pending.valid())
      MsgWaitForMultipleObjectsEx(0,nullptr,100,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
  }
} catch (const std::exception& e) {
  MessageBoxA(nullptr,e.what(),"Tuff Viewer",MB_ICONERROR);
  return 1;
}
