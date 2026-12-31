# Tuff Viewer 与 Tuff Render

Windows x64 查看器和离线出图工具共用 **Tuff Render** 渲染后端，支持 `.litematic`、`.schem` 和 `.nbt`。

- **Tuff Viewer** 用于交互预览。按 Ctrl + E 可按当前视角导出 PNG，支持实体、告示牌和路径追踪。
- **[命令行出图](docs/Renderer.md)** 支持方块、实体和告示牌。可在程序目录运行 `.\tuff_dda_render.exe "建筑.litematic" -o "out.png"`，追加 `--backend cpu` 可用 CPU 出图。批量处理不同投影可用 [`--serve` 后台连续出图](docs/Renderer.md#后台连续出图)。

**[下载最新版](https://github.com/Melationin/TuffViewer/releases/latest)** · GPU 渲染需要 Vulkan 1.3。CPU 可通过查看器 F2 → 通用或命令行 `--cpu` 启用。

- **快速试用** — 下载 `no-oidn-portable.zip` 结尾的文件，完整解压，运行 `tuff_viewer.exe`，拖入投影。
- **双击打开和文件缩略图** — 下载 `setup.exe` 结尾的安装包，安装时勾选文件关联和缩略图。
- **光追降噪** — 选择 `with-oidn` 版。四个版本都支持光追，均内置 4×4 材质。

双击投影进入极简模式后，按住左键或右键拖动旋转，滚轮缩放，双击画面进入键盘漫游。

[使用指南](docs/Viewer.md) · [材质选择](docs/Materials.md) · [源码构建](docs/Build.md) · [渲染引擎](docs/Renderer.md)

项目源码采用 [MIT 许可](LICENSE)，第三方组件及 Minecraft 资源除外。
