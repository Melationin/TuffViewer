# 构建、打包与测试

以下命令均在仓库根目录执行。

## 从源码构建

使用 64 位 MinGW-w64 GCC、CMake 3.24+、Ninja 和 Vulkan SDK。把 gcc、g++、windres、cmake、ninja 加入 PATH，设置 VULKAN_SDK。构建机需要有 Vulkan 加载器。使用 Windows PowerShell 或 PowerShell 7 在仓库根目录运行以下命令。

```powershell
cmake --preset gcc-release
cmake --build --preset gcc-release
cmake --install build-gcc --component Viewer --prefix build-gcc/portable
```

渲染依赖已收在 third_party。包含 Dear ImGui 源文件、带哈希校验的 zlib-ng 2.3.3 源码压缩包、OIDN 2.5.1 头文件和 Windows CPU/CUDA 运行库。本分支默认启用模拟预览，首次配置需要 Git、网络和 zlib。加上 `-DTUFF_LIVE_PREVIEW=OFF` 可以离线构建纯查看器。运行时请保留 shaders 和 fallback-4x4.zip，含 OIDN 的版本还需要 oidn 目录。源码 MIT 许可不覆盖第三方组件或 Minecraft 资源。

默认构建含 OIDN 的版本。若只需要光追且无需神经网络降噪，可使用独立构建目录和以下命令，无需 OIDN SDK 或运行库。

```powershell
cmake -S . -B build-no-oidn -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc -DTUFF_WITH_OIDN=OFF
cmake --build build-no-oidn --target tuff_viewer TuffThumb TuffThumbnail --parallel 5
cmake --install build-no-oidn --component Viewer --prefix build-no-oidn/portable
```

## TUFF 模拟预览

本分支的 [litematicWorld](../litematicWorld/README.md) 在本仓库内维护，使用 [TuffMC 的共享模拟内核](https://github.com/Melationin/TuffMC/tree/d1ece706baf0b67573d43189c5c1e48fb23438f7)。CMake 自动检出该提交。已有该版本的本地源码时可指定 `-DTUFFMC_SOURCE_DIR=F:/source/TuffMC`。请使用同一次构建的查看器与 TuffLive.dll。

以下命令使用 Python 3.10+ 运行测试。默认无需游戏资源，内置合成和烧炼配方需按下文单独启用。

```powershell
cmake --preset gcc-release -B build-live -DLITEMATIC_WORLD_TESTS=ON
cmake --build build-live --target tuff_viewer TuffThumb TuffThumbnail live_smoke litematicWorld projection_world_test projection_dispense_test --parallel 5
ctest --test-dir build-live -R "^projection_" --output-on-failure
python litematicWorld/tests/projection_cli_smoke.py --generate build-live/samples
./build-live/live_smoke.exe build-live/samples resources/fallback-4x4.zip
cmake --install build-live --component Viewer --prefix build-live/portable
```

若有从自己的 26.1 服务端提取的配方，在配置时加 `-DTUFF_RECIPE_DIR=F:/source/TuffMC/assets/recipe26_1`，测试构建目标中再加 `projection_recipes_test`。可用 `python scripts/extract_assets.py --server-jar <服务端文件> --only recipe` 在 TuffMC 源码目录下提取。配方编入 DLL，无需分发游戏文件。

可在 `live_smoke` 的参数后追加世吞投影路径和输出 PNG 路径，验证多区域导入、GPU 渲染与 1,000 GT 运行。支持 2596 无车无铁砧墙版（800×81×800，386 区域，栅栏门启动）和 W1 V3.1（800×83×800，410 区域，音符盒启动）。测试不会改写输入文件。额外输出同名的 `.cart.png` 作为矿车与物品渲染检查。无车版在第 1,000 GT 校验 TNT 的三角形数量，再推进 3 GT 输出 `.tnt.png` 近景，验证更新和隐藏实体后的像素变化。

## 生成发布文件

使用 PowerShell 7、NSIS 3 Unicode 和上述编译环境。将 makensis.exe 放在 PATH 中，或传入 -MakeNSIS 指定其完整路径。

```powershell
pwsh -File ./packaging/Release.ps1
```

默认生成到项目同级的 release 目录，包含四个 Windows x64 程序包（with-oidn 和 no-oidn 各有安装版及免安装版）、一个共用源码 ZIP 和 SHA256SUMS.txt。两个版本均支持完整路径追踪。安装包按当前用户安装，不更改 Windows UserChoice。已有其他默认程序时需由用户选择打开方式。安装程序支持重新运行以调整选项。静默安装可使用 /S 和 /MATERIAL=low、/MATERIAL=download 或 /MATERIAL=local /JAR="路径"，另有 /ASSOC=0、/THUMB=0、/DESKTOP=0、/STARTMENU=0 等布尔选项。/D=绝对安装路径 必须放在最后。

内置资源已生成。如需使用自己的客户端重新生成，可运行 `pwsh -File packaging/Make-Fallback.ps1 -Jar "路径\client.jar"`。生成后重新配置并构建。客户端 JAR 不进入发布文件。

## 测试

```powershell
cmake --build build-gcc --target viewer_smoke thumbnail_smoke shell_smoke
./build-gcc/viewer_smoke.exe
./build-gcc/viewer_smoke.exe "投影路径" ./resources/fallback-4x4.zip --edition
Push-Location build-gcc
python -B ../tests/make_viewer_fixtures.py
python -B ../tests/check_thumbnail_limits.py ./TuffThumb.exe lamp_true.nbt
Pop-Location
```

测试代码和命令行渲染器保留在源码中，桌面发行包仅包含运行查看器及缩略图所需的文件。
