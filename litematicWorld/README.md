# litematicWorld 投影模拟世界

用 `litematicWorld` 在内存里运行整份投影，不需要开服或创建存档。输入投影只读。程序按快照恢复方块，保留文件中的方块与流体计划刻，不会把所有方块重新放置一遍。静止的机器可能需要手动给启动信号。

## 预览容错

TuffViewer 的 F4 入口向 `loadLitematicWorld` 传入 `PreviewData`，允许已注册但无模拟实现的方块保留原位置、状态和基础碰撞。预览跳过未实现的行为以及相应的方块计划刻，保留旗帜图层和陶片。酿造台等缺少实现的方块实体不创建可用库存。命令方块矿车和刷怪笼矿车只运行车体逻辑。载入提示会统计降级数量。

独立命令行和默认 API 仍用严格模式。以下导入限制描述严格模式。两种模式都会拒绝未知方块 ID、无效属性、损坏或越界的数据、冲突区域和无法解析的实体。暂不转换复杂物品组件或战利品表。

## 向预览器同步方块

加载后在模拟线程上调用 `world.trackBlockChanges(true)`，用 `forEachStoredSection` 读取一次完整状态。此后在两刻之间调用 `world.drainBlockChanges([](Pos p, BlockState::Id id) { /* 复制到帧 */ })`。回调接收世界坐标和该格的最终状态，包含被移除的方块与已清空的区块段。回调期间不要修改世界。

同一格在两次读取之间只报告一次，即使它又变回了原值。消费者忙时可以推迟读取，变化按区块段用位图累积，不记录中间过程。此接口只同步方块状态，容器内容与实体需另外读取。它默认关闭，重新调用 `trackBlockChanges` 会清空未读取的变化。只在世界所属线程调用这些接口，渲染线程使用复制的数据。

## 编译与试跑

从 TuffViewer 仓库根目录执行以下命令。独立命令行工具可用 Linux 或 WSL 编译，需要 C++20、CMake 3.24+、Git、Ninja 和 zlib。测试使用 Python 3.10+。查看器集成与可选配方请参阅[构建文档](../docs/Build.md)。本目录沿用 TUFF 的 [LGPL-3.0 许可](LICENSE)。

```bash
cmake -S litematicWorld -B build-projection -G Ninja -DCMAKE_BUILD_TYPE=Release -DLITEMATIC_WORLD_TESTS=ON
cmake --build build-projection -j 6
ctest --test-dir build-projection --output-on-failure
python3 litematicWorld/tests/projection_cli_smoke.py --generate build-projection/samples
./build-projection/litematicWorld build-projection/samples/basic.litematic 0
./build-projection/litematicWorld build-projection/samples/basic.litematic 6 --set 0 12 21 -7 redstone_block
```

第一条运行命令只检查初始状态。第二条在第 0 刻开始前把投影坐标 `(12,21,-7)` 设为红石块，运行 6 刻。发射器第 0 槽的石头从 3 个变为 2 个，另有一个石头物品实体。试跑自己的机器时，替换文件名、刻数和启动坐标。

- `--set <刻> <x> <y> <z> <方块名>` 使用方块默认状态。坐标包含区域的 Position 偏移，反向选区也按实际坐标输入。刻从 0 开始，多次设置按刻排序，同刻按参数顺序执行。
- 输出包括容器与矿车内的物品、方块状态计数、实体位置和载具关系。平均 MSPT 包含输入与逐刻模拟，不包含导入和最后的输出。0 刻时显示 N/A。
- 没有提取配方时仍能构建。此时命令行拒绝需要配方的投影，C++ 宿主可自行提供匹配器。

## 生物运动

Viewer 和命令行默认保留生物的动量、重力、地面摩擦、流体阻力与跨步。普通生物最大跨步为 0.6 格，铁傀儡与骡子为 1 格。物品不会跨步。支持导入 26.1 的 `attributes` 列表里 `gravity`、`step_height`、`jump_strength`、`water_movement_efficiency` 的基础值。标有 `NoGravity` 的生物仍可随惯性移动。标有 `NoAI` 的生物跳过自主移动阶段。

命令行可附加 `--mob-behaviors`，C++ 可设置 `world.simulateMobBehaviors = true`，单独启用旧的村民召唤铁傀儡和僵尸踩蛋测试逻辑。宿主仍可显式调用 `ProjectionNavigation::moveTo`。这些简化行为只用于测试，寻路限四方向和 4096 节点，移动与破蛋时刻可能有差异。

## 区块范围与内存

所有区域共用同一个世界。加载器用每个区域的 Position 和带正负号的 Size 计算整体外接框，不依赖 Metadata 中的尺寸、区域数或方块数。空气不会覆盖其他区域的实心方块，同位置的相同状态只装一次。不同非空气状态冲突、重复的方块实体或同种计划刻会报错。先安装全部方块，再恢复方块实体、矿车和乘客。最后分别按 SubTick 对所有区域的方块刻与流体刻做稳定排序。

加载时，`litematicWorld` 将投影的 X/Z 最小和最大方块坐标分别向下取整到区块坐标，一次性加载这个矩形内的区块。每个区块是 16 × 384 × 16，包含 24 个 16³ 区段，Y 从 -64 到 319。反向选区使用同一规则。投影超出高度时会报错，程序不会裁剪或平移结构。

运行时区块范围固定。区块内未被选区覆盖的空间初始为空气，也可以放置方块。越界的 `--set` 会被拒绝。需要给飞行器或弹射物预留空间时，在保存投影时把轨迹也圈进去。没有动态加载、卸载、区块票或生成任务。

| 样例 | 投影尺寸（X × Y × Z） | 区块范围（X，Z，含两端） | 区块数 | 模拟空间 |
| --- | --- | --- | ---: | --- |
| `basic` | 8 × 4 × 8 | 0 到 1，-1 | 2 | 32 × 384 × 16 |
| `tiny` | 1 × 1 × 1 | 0，-1 | 1 | 16 × 384 × 16 |
| `wide` | 800 × 4 × 95 | -50 到 0，-7 到 -1 | 357 | 816 × 384 × 112 |

例如 `basic` 的 X 从 10 到 17，横跨区块边界 16，所以需要两列区块。即使投影尺寸相同，起点不同也可能改变加载数量。

每段使用与完整世界 `BlockSection` 相同的 [BlockPalettedContainer](https://github.com/Melationin/TuffMC/blob/3acd62634805d269555edf292c4cf98f72c2eb19/include/tuff/world/chunk/paletted_container.hpp)。单值区段无需额外分配调色板页，混合区段使用 1、2、4、8 位索引，超过 256 种状态时转为 16 位直接存储。快照导入后压缩各段，运行中删除最后一个非默认方块时立即回收该段的页。区块元数据始终保留。

输出中的 `size` 表示原投影尺寸，`grid` 表示加载范围，`chunks` 是区块数，`chunk_origin` 是最小区块坐标。`chunk_bytes` 统计区块对象和调色板页的字节数，其中页占用单列为 `palette_bytes`。命令行默认给这两部分合计 256 MiB，可用 `--max-grid-mib 512` 调整。NBT、容器、实体、分配器管理开销和临时工作空间另计。

```bash
./build-projection/litematicWorld build-projection/samples/wide.litematic 6 --set 0 12 100 -6 redstone_block
```

这个反向选区在最远一格放了发射器。第 6 刻后，在 `13 100 -6` 应读到剩余 2 个石头。

## 当前支持范围

| 机制 | 可以测试的行为 | 限制 |
| --- | --- | --- |
| 漏斗 | 空闲休眠，监听自身、输入、输出、双箱和吸取空间，随容器内容、方块、物品或矿车变化唤醒 | 休眠时仍维护方块实体顺序与冷却。多个候选容器竞争时保留重试 |
| 发射器、投掷器 | 容器与矿车转移、发射矿车、TNT、桶、箭、雪球、火焰弹，木按钮和标靶响应 | 不模拟完整的实体命中、伤害与附魔。船、药水、骨粉、刷怪蛋等未接入的特殊用途可能按普通物品抛出 |
| 合成器、熔炉系 | 有序、无序配方，镜像与偏移、返还物、烧炼、燃料与进度 | 无动态特殊配方、数据包覆盖和经验结算 |
| 矿车 | 普通、运输、漏斗、动力和 TNT 矿车，激活铁轨、探测铁轨、库存、燃料和引信 | 使用默认矿车行为。命令方块与刷怪笼矿车需要宿主回调，命令行不导入这两类车 |
| 骑乘 | 上下车、换车、拒绝循环、嵌套乘客、座位同步和移除解绑 | 仅适用于已建模实体。命令行支持矿车及其嵌套矿车乘客，无真实玩家或网络同步 |
| 载具容器 | Viewer 右键读写漏斗矿车、运输矿车、箱船、箱筏与驯服的成年带箱骡子，右键给动力矿车加燃料 | 创造式编辑，无背包扣费、骑乘操作、骡子装备编辑或完整船只驾驶 |
| 生物 | 成年村民、僵尸、僵尸猪灵、铁傀儡、猪和带箱的驯服骡子。默认只模拟被动移动、流体推动和方块碰撞 | 不运行 Brain、目标选择、自然寻路或战斗。没有完整药水效果、装备修饰符和特殊生物移动 |

### 文件与世界边界

- 仅支持 gzip 压缩的单区域和多区域 Litematica v6/v7，SubVersion 1。MinecraftDataVersion 与 26.1 的 4786 不同只会提示，继续按 26.1 的方块和物品定义读取，不做 DataFixer 转换。无法识别的状态或不支持的数据仍会报错。支持反向选区。压缩文件上限 16 MiB，解压上限 64 MiB。
- 导入常规库存、漏斗冷却、合成器禁用槽、炉子进度、比较器输出、矿车及计划刻。告示牌只模拟方块状态，不渲染文字或执行文字事件。未知方块、未支持的实体类型或方块实体字段、复杂物品组件、待生成战利品及运动中活塞等会报错。生物只恢复已建模字段，其余记忆与属性不保证保留。没有旧版数据升级。
- 仍需让移动结构和弹射轨迹远离边界。程序使用普通 `tick()`，不运行随机刻、完整光照、跨维传送或动态区块加载。支持读取方块状态不保证该方块的所有机制均已实现。

## 嵌入 C++

链接 `litematic_simulation` 和 `tuff_allocator`。用 `#include "tuff/simulation/litematic_import.hpp"` 引入 `loadLitematicWorld(path, destination, budget, onVersionMismatch)`。省略目标坐标时保留文件坐标，指定后将整体最小角移至目标，保持各区域间距。返回的 `LitematicSnapshot` 拥有世界实例，包含整体尺寸、区域数与方块计数。可选回调接收实际数据版本号。

手动构建空世界时，构造参数依次为 X 长度、Z 长度、最低 Y、最高 Y 的下一格、起点 X 和起点 Z。参数描述投影选区。构造后可用 `world.chunks().chunkCount()` 查询列数。用 `rawSetBlock` 批量写入快照后调用 `world.compactSections()` 回收多余的调色板条目。

```cpp
#include "tuff/simulation/litematic_world.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"

int main() {
  tuff::litematicWorld world(8, 8, 20, 24, 10, -10);
  tuff::registerStandardBlocksPack(world.behaviours());
  world.finalizeBehaviours();
  world.tick();
}
```

已有的 `ProjectionWorld<X, Z>` 和 `FixedGridWorld<X, Z>` 保留编译期尺寸、连续数组与原构造方式。详见[共享 Tick 逻辑](https://github.com/Melationin/TuffMC/blob/3acd62634805d269555edf292c4cf98f72c2eb19/docs/simulation.md)。

用 `setContainerItem` 写入库存。如果直接修改容器的 `inv`，随后调用 `setContainerChanged(pos)` 通知监听者。自定义配方用 `setCraftingMatcher` 与 `setSmeltingMatcher`。如需命令方块或刷怪笼矿车，应显式设置 `cartCommand` 或 `cartSpawner`，缺少回调时执行该行为会报错。

[命令行样例](tests/projection_cli_smoke.py)、[投影世界](tests/standalone_projection_world_test.cpp)、[发射器](tests/standalone_projection_dispense_test.cpp)和[配方](tests/standalone_projection_recipes_test.cpp)覆盖 C++ 行为回归。[区段差分测试](tests/standalone_projection_world_test.cpp)逐格对照完整世界区段的调色板，检查状态、位宽与页大小。可用上面的样例生成命令创建 dry、wet、eggs、passive 和 carts 投影。前两个运行 100 刻检查铁傀儡，eggs 运行 312 刻检查四颗蛋。默认不召唤或踩蛋，加上 `--mob-behaviors` 后再测旧行为。passive 运行 2 刻检查自定义重力，carts 用于 Viewer 交互。旧农场用例曾与 Java 26.1 服务端对照关键行为。本次被动物理使用 TUFF 完整世界和投影世界的同输入回归，未做原版服务端逐刻差分。
