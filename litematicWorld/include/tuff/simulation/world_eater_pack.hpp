#pragma once
// 世吞与基础红石机械共享模拟包（零 World / Entity 继承树 / tuff_core 依赖）：
// 在 `redstone_core` 基础上，将 800x800 世吞涉及的全部 21 种原版 26.1 方块行为
//（活塞/粘性活塞/活塞头/移动活塞、铁轨/探测铁轨/激活铁轨/动力铁轨、音符盒、TNT、
// 墙、失活珊瑚墙扇、沙子/铁砧以及粘液/蜂蜜/装饰方块）统一注册到 `BlockBehaviourTable<W>`。
#include "tuff/core/pos.hpp"
#include "tuff/generated/tags.hpp"
#include "tuff/simulation/block_behaviour_table.hpp"
#include "tuff/simulation/blocks/piston_callbacks.hpp"
#include "tuff/simulation/blocks/rail_callbacks.hpp"
#include "tuff/simulation/redstone_core_pack.hpp"
#include "tuff/simulation/shapes_core.hpp"
#include "tuff/world/block/block.hpp"

#include <cstdint>

namespace tuff::world_eater_pack {

// Keep existing users of individual world-eater callbacks source compatible.
using piston_core::pistonHeadAffectRemoval;
using piston_core::pistonHeadNeighborChanged;
using piston_core::pistonHeadUpdateShape;
using piston_core::pistonNeighborChanged;
using piston_core::pistonOnPlace;
using piston_core::pistonTriggerEvent;
using rail_core::detectorRailGetDirectSignal;
using rail_core::detectorRailGetSignal;
using rail_core::detectorRailIsSignalSource;
using rail_core::railAffectRemoval;
using rail_core::railNeighborChanged;
using rail_core::railOnPlace;
using rail_core::railTick;

namespace detail {

inline Direction dirOf(const BlockState &state,
                       Direction fallback = Direction::North) noexcept {
  return static_cast<Direction>(
      facingOf(state, static_cast<Facing>(fallback)));
}

inline bool noteBlockWorksAbove(const BlockState &state) noexcept {
  const auto inst = static_cast<Instrument>(
      propertyValue(state, PropertyKind::Instrument, 0));
  return static_cast<std::uint8_t>(inst) >=
         static_cast<std::uint8_t>(Instrument::Zombie);
}

template <class W>
inline bool fallingBlockIsFree(const W &world, const BlockState &state) {
  return state.isAir() || world.hasTag(state, BlockTag::Fire) ||
         isLiquidBlock(state) || state.block().metadata().replaceable;
}

} // namespace detail

// ---- Note Block ----
template <class W>
inline void noteBlockNeighborChanged(W &world, Pos p, const BlockState &state,
                                     const BlockRef &, bool) {
  const bool signal = world.hasNeighborSignal(p);
  const bool powered = poweredOf(state);
  if (signal != powered) {
    if (signal && (detail::noteBlockWorksAbove(state) ||
                   world.getBlock(p.relative(Direction::Up)).isAir())) {
      world.blockEvent(p, state.block(), 0, 0);
    }
    world.setBlock(
        p,
        state.with(PropertyKind::Powered,
                   signal ? std::uint8_t{1} : std::uint8_t{0}),
        3);
  }
}

template <class W>
inline BlockState noteBlockUpdateShape(W &world, Pos p, const BlockState &state,
                                       Direction direction, Pos,
                                       const BlockState &) {
  if (direction == Direction::Up || direction == Direction::Down) {
    const Instrument aboveInst =
        world.getBlock(p.relative(Direction::Up)).block().metadata().instrument;
    Instrument chosen = Instrument::Harp;
    if (static_cast<std::uint8_t>(aboveInst) >=
        static_cast<std::uint8_t>(Instrument::Zombie)) {
      chosen = aboveInst;
    } else {
      const Instrument belowInst = world.getBlock(p.relative(Direction::Down))
                                       .block()
                                       .metadata()
                                       .instrument;
      chosen = static_cast<std::uint8_t>(belowInst) >=
                       static_cast<std::uint8_t>(Instrument::Zombie)
                   ? Instrument::Harp
                   : belowInst;
    }
    return state.with(PropertyKind::Instrument,
                      static_cast<std::uint8_t>(chosen));
  }
  return state;
}

template <class W>
inline bool noteBlockTriggerEvent(W &, Pos, const BlockState &s, int, int) {
  const auto inst = static_cast<Instrument>(
      propertyValue(s, PropertyKind::Instrument, 0));
  return inst != Instrument::CustomHead;
}

// ---- TNT ----
template <class W>
inline void tntOnPlace(W &world, Pos p, const BlockState &state,
                       const BlockState &oldState, bool) {
  if (!oldState.sameBlock(state) && world.hasNeighborSignal(p) &&
      world.rules.tntExplodes) {
    (void)world.primeTntBlock(p);
  }
}

template <class W>
inline void tntNeighborChanged(W &world, Pos p, const BlockState &,
                               const BlockRef &, bool) {
  if (world.hasNeighborSignal(p) && world.rules.tntExplodes) {
    (void)world.primeTntBlock(p);
  }
}

// ---- Wall ----
template <class W>
inline BlockState wallUpdateShapeCb(W &world, Pos p, const BlockState &state,
                                    Direction direction, Pos,
                                    const BlockState &neighbor) {
  return wallUpdateShapeT(world, p, state, direction, neighbor);
}

// ---- Dead Coral Fans / Wall Fans ----
template <class W>
inline BlockState deadCoralUpdateShapeCb(W &world, Pos pos,
                                         const BlockState &state,
                                         Direction direction, Pos,
                                         const BlockState &) {
  const Direction supportDirection =
      state.block().isCoralWallFan()
          ? opposite(detail::dirOf(state, Direction::North))
          : Direction::Down;
  if (direction == supportDirection && !coralCanSurviveT(world, pos, state)) {
    return airState();
  }
  return state;
}

// ---- Falling Blocks (Sand / Anvil) ----
template <class W>
inline void fallingBlockOnPlace(W &world, Pos p, const BlockState &state,
                                const BlockState &oldState, bool) {
  if (!oldState.sameBlock(state)) {
    world.scheduleTick(p, state.block(), 2);
  }
}

template <class W>
inline BlockState fallingBlockUpdateShape(W &world, Pos p,
                                          const BlockState &state, Direction,
                                          Pos, const BlockState &) {
  world.scheduleTick(p, state.block(), 2);
  return state;
}

template <class W>
inline void fallingBlockTick(W &world, Pos pos, const BlockState &s) {
  if (pos.y >= world.minY() &&
      detail::fallingBlockIsFree(world, world.getBlock(pos.relative(Direction::Down)))) {
    world.spawnFallingBlock(pos, s);
  }
}

// 注册世吞全套方块行为包（先注册 `redstone_core`，再补全活塞/铁轨/音符盒/TNT/墙/珊瑚/下落方块）。
template <class W>
inline void registerWorldEaterPack(BlockBehaviourTable<W> &table) {
  redstone_core::registerRedstoneCorePack(table);

  // 世吞中的无行为覆写方块
  table.registerNoOverride(Blocks::OBSIDIAN);
  table.registerNoOverride(Blocks::SMOOTH_STONE);
  table.registerNoOverride(Blocks::STONE_BRICKS);
  table.registerNoOverride(Blocks::BEDROCK);
  table.registerNoOverride(Blocks::SLIME_BLOCK);
  table.registerNoOverride(Blocks::HONEY_BLOCK);
  table.registerNoOverride(Blocks::BIRCH_WALL_SIGN);
  table.registerNoOverride(Blocks::BIRCH_SIGN);
  table.registerNoOverride(Blocks::OAK_WALL_SIGN);
  table.registerNoOverride(Blocks::OAK_SIGN);
  table.registerNoOverride(Blocks::COBBLESTONE);
  table.registerNoOverride(Blocks::DEEPSLATE);
  table.registerNoOverride(Blocks::DIRT);
  table.registerNoOverride(Blocks::GRASS_BLOCK);
  table.registerNoOverride(Blocks::NETHERRACK);
  table.registerNoOverride(Blocks::WHITE_STAINED_GLASS);
  table.registerNoOverride(Blocks::LIGHT_GRAY_STAINED_GLASS);

  piston_core::registerPistonPack(table);
  rail_core::registerRailPack(table);

  // 音符盒
  BlockSimulationBehaviours<W> noteBeh{};
  noteBeh.neighborChanged = &noteBlockNeighborChanged<W>;
  noteBeh.updateShape = &noteBlockUpdateShape<W>;
  noteBeh.triggerEvent = &noteBlockTriggerEvent<W>;
  table.registerBlock(Blocks::NOTE_BLOCK, noteBeh);

  // TNT
  BlockSimulationBehaviours<W> tntBeh{};
  tntBeh.onPlace = &tntOnPlace<W>;
  tntBeh.neighborChanged = &tntNeighborChanged<W>;
  table.registerBlock(Blocks::TNT, tntBeh);

  // 石砖墙（及其他常见墙变体）
  BlockSimulationBehaviours<W> wallBeh{};
  wallBeh.updateShape = &wallUpdateShapeCb<W>;
  table.registerBlock(Blocks::STONE_BRICK_WALL, wallBeh);
  table.registerBlock(Blocks::COBBLESTONE_WALL, wallBeh);
  table.registerBlock(Blocks::MOSSY_COBBLESTONE_WALL, wallBeh);
  table.registerBlock(Blocks::BRICK_WALL, wallBeh);
  table.registerBlock(Blocks::DEEPSLATE_BRICK_WALL, wallBeh);

  // 失活珊瑚墙扇与地板扇（TNT 复制核心器件）
  BlockSimulationBehaviours<W> deadCoralBeh{};
  deadCoralBeh.updateShape = &deadCoralUpdateShapeCb<W>;
  table.registerBlock(Blocks::DEAD_FIRE_CORAL_WALL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_TUBE_CORAL_WALL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_BRAIN_CORAL_WALL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_BUBBLE_CORAL_WALL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_HORN_CORAL_WALL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_FIRE_CORAL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_TUBE_CORAL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_BRAIN_CORAL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_BUBBLE_CORAL_FAN, deadCoralBeh);
  table.registerBlock(Blocks::DEAD_HORN_CORAL_FAN, deadCoralBeh);

  // 下落方块（沙子 / 铁砧）
  BlockSimulationBehaviours<W> fallingBeh{};
  fallingBeh.onPlace = &fallingBlockOnPlace<W>;
  fallingBeh.updateShape = &fallingBlockUpdateShape<W>;
  fallingBeh.tick = &fallingBlockTick<W>;
  table.registerBlock(Blocks::SAND, fallingBeh);
  table.registerBlock(Blocks::RED_SAND, fallingBeh);
  table.registerBlock(Blocks::GRAVEL, fallingBeh);
  table.registerBlock(Blocks::ANVIL, fallingBeh);
  table.registerBlock(Blocks::CHIPPED_ANVIL, fallingBeh);
  table.registerBlock(Blocks::DAMAGED_ANVIL, fallingBeh);
}

} // namespace tuff::world_eater_pack
