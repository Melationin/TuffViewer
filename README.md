# Tuff Viewer

本分支包含 [litematicWorld](litematicWorld/README.md) 和实时模拟预览。[从源码构建](docs/Build.md)后打开 `.litematic`，按 **F4** 进入模拟。下方发布版下载链接指向主分支的稳定版。

Windows x64 上的 Minecraft 投影查看器。支持 `.litematic`、`.schem` 和 `.nbt`，可快速预览、路径追踪渲染和导出 PNG。

**[下载最新版](https://github.com/Melationin/TuffViewer/releases/latest)** · 需要支持 Vulkan 1.3 的显卡和驱动。

- **快速试用** — 下载 `no-oidn-portable.zip` 结尾的文件，完整解压，运行 `tuff_viewer.exe`，拖入投影。
- **双击打开和文件缩略图** — 下载 `setup.exe` 结尾的安装包，安装时勾选文件关联和缩略图。
- **光追降噪** — 选择 `with-oidn` 版。四个版本都支持光追，均内置 4×4 材质。

双击投影进入极简模式后，按住左键或右键拖动旋转，滚轮缩放，双击画面进入键盘漫游。

[使用指南](docs/Viewer.md) · [材质选择](docs/Materials.md) · [源码构建](docs/Build.md) · [渲染引擎](docs/Renderer.md)

项目源码采用 [MIT 许可](LICENSE)，第三方组件及 Minecraft 资源除外。
