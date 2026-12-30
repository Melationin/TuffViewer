Tuff 投影查看器  |  Windows x64

运行 tuff_viewer.exe，拖入 .litematic、.schem 或 .nbt 即可查看。
GPU 渲染需要 Vulkan 1.3。按 F2 在通用设置中可切换到 CPU，启动仍需 Vulkan 加载器。请保留 shaders 和 fallback-4x4.zip。
两个版本都支持光线追踪和 PNG 导出。
  with-oidn 包含神经网络降噪，请同时保留 oidn 目录。
  no-oidn 不含神经网络降噪，可提高光追采样数来减轻噪点。

Tuff Render 离线出图（详见 docs/Renderer.md）
  在程序目录运行 .\tuff_dda_render.exe "建筑.litematic" -o "out.png"
  追加 --backend cpu 使用 CPU，或追加 --path-samples 64 使用 GPU 路径追踪。

免安装版
  先完整解压。可以把 Minecraft Java 客户端 JAR 放在程序旁。
  找不到可用的本地客户端时自动使用内置 4 × 4 材质，不会联网。
  不会自动修改文件关联。手动注册及移除命令见 docs/Viewer.md。

安装版
  安装时可选择客户端来源和系统集成。再次运行安装包可调整选项。
  如文件已有默认打开方式，可右键选择“打开方式”并指定 Tuff 投影查看器。
  可在 Windows“已安装的应用”中卸载。

F 自动取景    F2 设置    F3 调试    Ctrl + E 导出 PNG
使用说明见 docs/Viewer.md，材质说明见 docs/Materials.md。
