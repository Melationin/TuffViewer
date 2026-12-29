# TuffMC Standalone DDA Schematic Renderer (`dda_renderer`)

默认构建同时生成 Dear ImGui 投影查看器 `tuff_viewer`，详见 [使用和构建说明](Viewer.md)。只构建原有离线工具时，可以配置 `-DDDA_BUILD_VIEWER=OFF`。

桌面预览还包括 `TuffThumbnail.dll` 和 `TuffThumb.exe`。与 `tuff_viewer.exe` 放在同一目录，使用 `TuffThumb.exe --check` 检查关联计划，`--install` 和 `--uninstall` 管理当前用户的关联。传入一组投影路径可手动生成 16 spp 缩略图，`--refresh` 会忽略已有成图。资源管理器自动扫描和命令行 `--scan` 使用 10 MiB 原文件和 50 MiB 解压上限。查看器成功加载后复用 GPU 场景补图，并同步 Windows 缓存。

用 `viewer_smoke 投影路径 JAR路径 --open-thumbnail` 检查手动补图与首帧渲染。用 `shell_smoke --cached 投影路径` 验证 Windows 已缓存缩略图，检查过程中不会重新生成。

可单独构建 `thumbnail_smoke` 测试 DLL，传入 DLL 路径和含可见方块的投影。安装后运行 `shell_smoke --direct 文件名` 验证注册的处理程序，去掉 `--direct` 可验证系统缩略图缓存。运行 `tests/check_thumbnail_limits.py TuffThumb.exe lamp_true.nbt` 检查大小边界，样例由 `tests/make_viewer_fixtures.py` 生成。

## 离线渲染器

离线渲染器由 C++20 静态库和命令行程序组成。命令行模式只渲染方块，查看器可额外显示实体和告示牌。
- **流式并行投影加载**：`.litematic` 默认使用 zlib-ng 流式解压 GZip，按区域并行解码。大区域沿 Y 轴按区段边界分片，直接生成位压缩稀疏砖块。另支持 `.schem`、`.nbt`。可用 `-DTUFF_USE_ZLIB_NG=OFF` 切回系统 zlib。
- **方块解码**沿 X 轴一次处理四个对齐的方块，共用一个占用标记。未对齐的边缘和行尾逐格解码。
- **内存上限控制**：默认 **`4096 MB`（4 GB）** 内存预算（`--max-ram <MB>` / `RenderOptions::memoryLimitMB`，背压限流 + 实时预算保护）
- **原版资源**：直接读取 Minecraft 客户端 `.jar` 贴图、Mipmap 与精确 3D `BakedQuad` 模型（红石元件/斜插火把/原版玻璃同色剔除）
- **双后端 DDA 渲染**：
  - `--backend gpu`（默认）：无窗口 Vulkan 1.3 Compute DDA（单着色器 `raymarch_snapshot.comp`，整帧输出，尺寸受可用显存及设备存储缓冲区上限约束）
  - `--backend cpu`：纯 CPU 多线程 DDA（不初始化 Vulkan）。整帧 RGBA 输出至少需要宽 × 高 × 4 字节的内存，另需为场景预留空间

## 命令行示例

```powershell
# 1. 最简：渲染单张 4K（默认 GPU DDA, FOV=28°, Pitch=-27.5°, 2x2 SSAA, 内存上限 4096 MB）
tuff_dda_render.exe "建筑.litematic" -o "out.png" --jar "client.jar"

# 2. 四角鸟瞰图（输出 _NE/_NW/_SW/_SE.png）
tuff_dda_render.exe "建筑.litematic" --4corners "out\view" --jar "client.jar"

# 3. 纯 CPU 模式（0 显存，无 Vulkan）并指定内存上限为 2048 MB
tuff_dda_render.exe "建筑.litematic" -o "out_cpu.png" --backend cpu --max-ram 2048 --jar "client.jar"

# 4. 16K 正交平行投影
tuff_dda_render.exe "建筑.litematic" -o "out_16k.png" --size 15360x8640 --ortho --jar "client.jar"
```

## C++ 库接口（`include/dda_renderer/api.hpp`）

```cpp
#include "dda_renderer/api.hpp"

dda::RenderOptions opts{};
opts.schematicPath = L"C:\\path\\to\\build.litematic";
opts.clientJarPath = L"D:\\path\\to\\client.jar";
opts.outputPath    = L"out.png";
opts.backend       = dda::Backend::Gpu; // 或 dda::Backend::Cpu
opts.memoryLimitMB = 4096;              // 默认 4 GB 内存限制（0 表示不限）

dda::RenderResult res{};
std::string err;
if (!dda::renderSchematic(opts, res, err)) {
  // handle err
}
```
