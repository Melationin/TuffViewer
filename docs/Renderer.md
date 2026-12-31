# Tuff Render

[Tuff Viewer](Viewer.md) 和离线命令行程序 `tuff_dda_render.exe` 共用 Tuff Render。两者使用同一套投影解析、模型烘焙、材质查找、场景准备和 PNG 导出代码。命令行保留原来的程序名和四角取景方式，便于继续使用已有脚本。

| 功能 | GPU | CPU |
| --- | --- | --- |
| 方块、实体、方块展示实体、告示牌文字 | 支持 | 支持 |
| DDA、透明背景、1 / 4 / 16 spp 导出 | 支持 | 支持 |
| 实体求交 | 软件 BVH、硬件加速或光栅化 | 软件 BVH |
| 路径追踪、可选 OIDN 降噪 | 支持 | 不支持 |
| 远景玻璃过滤、渐进预览 | 支持 | 使用静态纹理和单帧采样 |

CPU 复用 GPU 的实体网格、实例、材质和模型 BVH，按深度合成方块与实体。密集的固定模型和告示牌按变换后的包围盒索引到 4×4×4 格的空间网格，稀疏、单格模型过多或跨度过大的场景仍走 BVH。方块射线确定不透明表面深度后，CPU 只查可能在它前方的模型。遇到半透明表面时仍按深度合成。超采样会在同一帧内复用方块面的四角光照，每个采样点独立插值。

实体纹理采用基础层采样，与 GPU 的纹理过滤、边缘覆盖和透明混合存在差异。CPU 和 GPU 输出不保证逐像素一致。退化的实体变换可能无法建立 CPU BVH。

- **Viewer** 默认使用 GPU。在 F2 → 通用 → Tuff Render 切换 CPU，或用 `.\tuff_viewer.exe --cpu "建筑.litematic"` 启动。切换时重新加载场景并保留相机，Ctrl + E 在所选后端按指定分辨率重新渲染。
- **命令行** 无窗口运行。默认按包围盒取景。多视角只加载一次投影，复用 GPU 上传结果或 CPU 加速结构。省略 `-o` 和 `--4corners` 时，输出到投影旁的同名 PNG。
- **材质和内容** 参阅[材质选择](Materials.md)。`--jar` 指定本次运行的客户端。`--no-entities` 隐藏实体，`--no-signs` 隐藏告示牌和文字，`--transparent` 输出透明背景。完整参数见 `.\tuff_dda_render.exe --help`。

## 命令行示例

```powershell
# 1. 最简：渲染单张 4K（默认 GPU DDA, FOV=28°, Pitch=-27.5°, 2x2 SSAA, 内存上限 4096 MB）
.\tuff_dda_render.exe "建筑.litematic" -o "out.png"

# 2. 四角鸟瞰图（输出 _NE/_NW/_SW/_SE.png）
.\tuff_dda_render.exe "建筑.litematic" --4corners "view"

# 3. 纯 CPU 模式（不占用显存）并指定内存上限为 2048 MB
.\tuff_dda_render.exe "建筑.litematic" -o "out_cpu.png" --backend cpu --max-ram 2048

# 4. 16K 正交平行投影
.\tuff_dda_render.exe "建筑.litematic" -o "out_16k.png" --size 15360x8640 --ortho --jar "client.jar"
```

GPU 路径追踪示例（64 spp）

```powershell
.\tuff_dda_render.exe "建筑.litematic" -o "光追.png" --path-samples 64
```

路径追踪支持 1 至 4096 spp，替代 DDA 超采样。`with-oidn` 版默认在最后一遍降噪，追加 `--no-denoise` 可关闭。CPU 和路径追踪参数同时指定时会报错。

## 后台连续出图

用 `--serve` 启动一个常驻子进程。它按输入顺序逐张导出 PNG，复用进程和可用的 GPU 设备资源。每次重新读取投影并构建场景，同一路径的文件更新后也会重新加载。进程不监听网络端口。

```powershell
.\tuff_dda_render.exe --serve --size 3840x2160 --ssaa 2 --transparent
```

标准输入和标准输出使用 UTF-8 JSON Lines。启动后先读一行 `{"type":"ready","protocol":1}`，表示可以接收任务。设备和材质按需初始化。诊断日志写入 stderr，调用方应继承或单独读取 stderr，避免与 stdout 混合。

```jsonl
{"id":"1","input":"建筑.litematic","output":"out/建筑.png"}
{"id":"2","input":"机器.schem","output":"out/机器.png","width":1920,"height":1080,"ortho":true}
{"type":"shutdown"}
```

- 每行最多 1 MiB。渲染请求可省略 `type` 或设为 `render`。`id` 为可选字符串，响应原样返回，省略时为 `null`。
- `input` 和 `output` 必填。相对路径以进程工作目录为准。输出须为 `.png`，成功时替换同名文件。只接受可信调用方提供的路径。
- 启动参数设置公共默认值，例如 `--backend cpu`、`--jar`。每次请求可单独覆盖 `width`、`height`、`ssaa`、`yaw`、`pitch`、`fov`、`ortho`、`transparent`、`entities`、`signs`、`rasterEntities`。覆盖只对当前请求有效。角度以度为单位，指定 `--camera` 时不能覆盖 yaw 和 pitch。
- PNG 保存后返回一行 `type=result`、`ok=true` 的 JSON，包含 `id`、`output`、`width`、`height`、`device` 和 `timings`。计时字段为 `totalMs`、`loadMs`、`renderMs`、`pngMs`，分项不覆盖全部开销。
- 失败时返回 `ok=false` 和 `error`，随后继续处理下一行。检查响应判断成功与否，旧文件可能仍然存在。关闭输入流即可正常退出，也可发送 `shutdown` 并读取确认行。

Python 连续导出示例，脚本在安装目录运行。保持子进程和两个管道打开，就能随时提交新投影。

```python
import json
import subprocess

with subprocess.Popen(
    [r".\tuff_dda_render.exe", "--serve", "--transparent"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8",
) as worker:
    print(json.loads(worker.stdout.readline()))
    for i, name in enumerate(["建筑", "机器"]):
        job = {"id": str(i), "input": name + ".litematic", "output": name + ".png"}
        print(json.dumps(job), file=worker.stdin, flush=True)
        result = json.loads(worker.stdout.readline())
        print(result["output"] if result["ok"] else result["error"])
    worker.stdin.close()
```


## 离线出图计时

```powershell
.\tuff_dda_render.exe "建筑.litematic" -o "out.png" --timings
```

- `wall_ms` 按实际经过时间列出各阶段。单位为毫秒。多视角按整次调用汇总，`total` 从进入渲染接口算到释放场景，进程启动和退出在此范围之外。
- `decode` 包括流式解压、NBT 解析、调色板及解码过程中触发的模型烘焙。`merge` 合并网格。`atlas` 整理纹理图集，`details` 构建实体、告示牌等实例。`bounds` 包括收紧取景范围和释放烘焙缓存。
- GPU 分开记录设备创建、材质和体素资源、实体资源与管线、计算管线。`draw` 包含首张图的分辨率适配、命令提交、绘制、等待及读回。其内部的 `gpu_ms` 来自 Vulkan 时间戳，不能再次加入总时间。CPU 的 `cpu_setup` 包括实体 BVH、固定模型网格和介质加速结构。
- `png_init` 创建临时文件并初始化编码器，`png_write` 包括像素转换与 WIC 写入，`png_finish` 提交编码并替换文件。编码器可能在两步中都进行压缩或 I/O。`release` 包含后端资源销毁，`other` 是剩余开销。
- 水和岩浆仅取静态纹理，仍保留流向、液面和含水方块。

## 加载与渲染

- **流式并行投影加载**：`.litematic` 默认使用 zlib-ng 流式解压 GZip，按区域并行解码。大区域沿 Y 轴按区段边界分片，直接生成位压缩稀疏砖块。另支持 `.schem`、`.nbt`。可用 `-DTUFF_USE_ZLIB_NG=OFF` 切回系统 zlib。
- **方块解码**沿 X 轴一次处理四个对齐的方块，共用一个占用标记。未对齐的边缘和行尾逐格解码。
- **内存上限控制**：默认 **`4096 MB`（4 GB）** 内存预算（`--max-ram <MB>` / `RenderOptions::memoryLimitMB`，背压限流 + 实时预算保护）
- **原版资源**：直接读取 Minecraft 客户端 `.jar` 贴图、Mipmap 与精确 3D `BakedQuad` 模型（红石元件/斜插火把/原版玻璃同色剔除）
- **双后端 DDA 渲染**：
  - `--backend gpu`（默认）：无窗口 Vulkan 1.3 Compute DDA（可切换路径追踪，整帧输出，尺寸受可用显存及设备存储缓冲区上限约束）
  - `--backend cpu`：纯 CPU 多线程 DDA。当前 Windows 程序仍链接 `vulkan-1.dll`，启动时需要 Vulkan 加载器，CPU 模式不创建设备。整帧 RGBA 输出至少需要宽 × 高 × 4 字节的内存，另需为场景预留空间

## C++ 库接口（`include/tuff_render/api.hpp`）

CMake 链接目标为 `Tuff::Render`。旧的 `dda_renderer/api.hpp` 和 `dda::` 接口仍可用。

```cpp
#include "tuff_render/api.hpp"

tuff::render::RenderOptions opts{};
opts.schematicPath = L"C:\\path\\to\\build.litematic";
opts.clientJarPath = L"D:\\path\\to\\client.jar";
opts.outputPath    = L"out.png";
opts.backend       = tuff::render::Backend::Gpu; // 或 tuff::render::Backend::Cpu
opts.memoryLimitMB = 4096;              // 默认 4 GB 内存限制（0 表示不限）

tuff::render::RenderResult res{};
std::string err;
if (!tuff::render::renderSchematic(opts, res, err)) {
  // handle err
}
```

## 缩略图工具与测试

桌面预览还包括 `TuffThumbnail.dll` 和 `TuffThumb.exe`。与 `tuff_viewer.exe` 放在同一目录，使用 `TuffThumb.exe --check` 检查关联计划，`--install` 和 `--uninstall` 管理当前用户的关联。传入一组投影路径可手动生成 16 spp 缩略图，`--refresh` 会忽略已有成图。资源管理器自动扫描和命令行 `--scan` 使用 10 MiB 原文件和 50 MiB 解压上限。普通 DDA 预览和导出先生成透明 RGBA，再按需合成背景。查看器读取投影时顺带取缓存键所需的原始字节，首帧显示后用后台线程将合成前的前景按预乘透明度缩小并补齐缺失的缓存，无需重读或重绘。独立缩略图工具和资源管理器扫描仍使用各自的离线生成流程。

用 `viewer_smoke 投影路径 JAR路径 --open-thumbnail` 检查手动补图与首帧渲染。用 `shell_smoke --cached 投影路径` 验证 Windows 已缓存缩略图，检查过程中不会重新生成。

可单独构建 `thumbnail_smoke` 测试 DLL，传入 DLL 路径和含可见方块的投影。安装后运行 `shell_smoke --direct 文件名` 验证注册的处理程序，去掉 `--direct` 可验证系统缩略图缓存。运行 `tests/check_thumbnail_limits.py TuffThumb.exe lamp_true.nbt` 检查大小边界，样例由 `tests/make_viewer_fixtures.py` 生成。
