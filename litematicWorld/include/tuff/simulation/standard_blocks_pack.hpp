#pragma once
// 统一标准方块模拟注册包（零 World / Entity / BlockEntity / tuff_core 依赖）：
// 按顺序组合 World-Eater + B1(红石) + B2(建筑/装饰/告示牌/铜) +
// B3(流体/火焰/水生/滴水石) + B4(农作物/植物/树叶/眼花) + B5(机关/杂项/幽匿)，
// 使用 AllowOverride 合并保留已注册回调槽位，为独立模拟器提供单一接入入口。
#include "tuff/simulation/block_behaviour_table.hpp"
#include "tuff/simulation/building_decor_pack.hpp"
#include "tuff/simulation/container_pack.hpp"
#include "tuff/simulation/fluid_env_pack.hpp"
#include "tuff/simulation/mechanism_sculk_pack.hpp"
#include "tuff/simulation/plant_flora_pack.hpp"
#include "tuff/simulation/redstone_full_pack.hpp"
#include "tuff/simulation/world_eater_pack.hpp"

namespace tuff {

template <class W>
void registerStandardBlocksPack(BlockBehaviourTable<W> &table) {
  world_eater_pack::registerWorldEaterPack(table);
  redstone_sim::registerRedstoneFullExtrasPack(
      table, BehaviourRegistrationMode::AllowOverride);
  building_sim::registerBuildingDecorPack(
      table, BehaviourRegistrationMode::AllowOverride);
  fluid_env_sim::registerFluidEnvPack(
      table, BehaviourRegistrationMode::AllowOverride);
  plant_sim::registerPlantFloraPack(table,
                                    BehaviourRegistrationMode::AllowOverride);
  mechanism_sculk_sim::registerMechanismSculkPack(
      table, BehaviourRegistrationMode::AllowOverride);
  sim::registerContainerPack(table, BehaviourRegistrationMode::AllowOverride);
}


template <std::size_t SizeX, std::size_t SizeZ> class ProjectionWorld;

extern template void
registerStandardBlocksPack<ProjectionWorld<0, 0>>(
    BlockBehaviourTable<ProjectionWorld<0, 0>> &);
extern template void
registerStandardBlocksPack<ProjectionWorld<32, 32>>(
    BlockBehaviourTable<ProjectionWorld<32, 32>> &);
extern template void
registerStandardBlocksPack<ProjectionWorld<64, 64>>(
    BlockBehaviourTable<ProjectionWorld<64, 64>> &);

} // namespace tuff
