#pragma once
// 投影模拟世界（`ProjectionWorld<SizeX, SizeZ>`，零 World/Entity/ChunkMap/
// LightService/WorldGen/Storage/Protocol/tuff_core 依赖）：
// 组合 `BlockBehaviourTable`、`TickQueueOf<Block>`、`BlockEventQueue`、
// `CollectingNeighborUpdater` 与 `executeSetBlock` / `executeUpdateOrDestroy`，
// 运行时投影使用固定范围的调色板区块，编译期网格保留连续数组，提供与完整 `World` 一致的 26.1 红石更新顺序与信号语义。
#include "tuff/core/pos.hpp"
#include "tuff/generated/tags.hpp"
#include "tuff/simulation/block_behaviour_table.hpp"
#include "tuff/simulation/block_entity_tick_pass.hpp"
#include "tuff/simulation/scheduled_dispatch.hpp"
#include "tuff/simulation/block_event_queue.hpp"
#include "tuff/simulation/block_mutation.hpp"
#include "tuff/simulation/blocks/sculk_core.hpp"
#include "tuff/simulation/containers/container_inventory.hpp"
#include "tuff/simulation/containers/crafter_core.hpp"
#include "tuff/simulation/containers/furnace_core.hpp"
#include "tuff/simulation/containers/inventory_transfers.hpp"
#include "tuff/simulation/containers/storage_blocks_core.hpp"
#include "tuff/simulation/entity_queries.hpp"
#include "tuff/simulation/entity_tracking.hpp"
#include "tuff/simulation/fluid/fluid_flow_core.hpp"
#include "tuff/simulation/grid_entities.hpp"
#include "tuff/simulation/projection_navigation.hpp"
#include "tuff/simulation/projection_golem.hpp"
#include "tuff/simulation/litematic_chunks.hpp"
#include <type_traits>
#include "tuff/simulation/entity_tick_pass.hpp"
#include "tuff/simulation/projection_dispense.hpp"
#include "tuff/simulation/projection_recipes.hpp"
#include "tuff/simulation/rail_core.hpp"
#include "tuff/simulation/neighbor_updater.hpp"
#include "tuff/simulation/piston_core.hpp"
#include "tuff/simulation/redstone/common.hpp"
#include "tuff/simulation/redstone/controls_core.hpp"
#include "tuff/simulation/scheduled_tick.hpp"
#include "tuff/simulation/section_random_ticks.hpp"
#include "tuff/simulation/simulation_tick.hpp"
#include "tuff/simulation/tick_queue.hpp"
#include "tuff/world/block/block.hpp"
#include "tuff/world/fluid/fluid.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace tuff {

[[nodiscard]] int projectionWorldApiVersion() noexcept;
[[nodiscard]] int fixedGridWorldApiVersion() noexcept;

struct GridTraceEntry {
  std::string kind;
  Pos pos{};
  std::string detail;
  bool operator==(const GridTraceEntry &) const = default;
};

struct GridContainerBlockEntity {
  sim::ContainerInventory inv;
  Pos pos{};
  int openCount = 0;
  int transferCooldown = -1;
  std::int64_t tickedGameTime = 0;
  Direction hopperFacing = Direction::Down;
  int crafterCraftingTicksRemaining = 0;
  bool crafterTriggered = false;
  int litTimeRemaining = 0;
  int litTotalTime = 0;
  int cookingTimer = 0;
  int cookingTotalTime = 200;
  bool removed = false;
  bool sleeping = false;
  bool retryTransfer = false;
  std::vector<Pos> watched{};
  std::uint64_t transferAttempts = 0;
  std::uint64_t inspectionId = 0; // Assigned lazily by the editor.

  [[nodiscard]] bool isOnCooldown() const noexcept {
    return transferCooldown > 0;
  }
  [[nodiscard]] bool isOnCustomCooldown() const noexcept {
    return transferCooldown > 8;
  }
  void setCooldown(int time) noexcept { sleeping = false; transferCooldown = time; }
};

namespace detail {
// Preserve the static sizeX()/sizeZ() API and the optimized section layout
// for existing fixed-size kernels. The runtime host stores its own extents.
template <std::size_t X, std::size_t Z> struct ProjectionExtent {
  static_assert(X && Z, "both horizontal dimensions must be positive or dynamic");
  [[nodiscard]] static constexpr std::size_t sizeX() noexcept { return X; }
  [[nodiscard]] static constexpr std::size_t sizeZ() noexcept { return Z; }
};

template <> struct ProjectionExtent<0, 0> {
  std::size_t width, depth;
  [[nodiscard]] std::size_t sizeX() const noexcept { return width; }
  [[nodiscard]] std::size_t sizeZ() const noexcept { return depth; }
};
} // namespace detail

template <std::size_t SizeX, std::size_t SizeZ>
class ProjectionWorld : private detail::ProjectionExtent<SizeX, SizeZ> {
  using Extent = detail::ProjectionExtent<SizeX, SizeZ>;
  static constexpr bool dynamic = SizeX == 0 && SizeZ == 0;
  static constexpr bool tiled = dynamic || (SizeX % 16 == 0 && SizeZ % 16 == 0);

public:
  using Extent::sizeX;
  using Extent::sizeZ;
  // 对齐 MC 26/12 位打包坐标域（`packTickPos`/`unpackTickPos` 无损往返，且任意界内坐标
  // 邻接偏移 `p.relative(d)` 距 `INT_MIN`/`INT_MAX` 有极大余量，永不发生有符号溢出）。
  static constexpr std::int64_t kMinPackableXZ = -(std::int64_t{1} << 25);
  static constexpr std::int64_t kMaxPackableXZ = (std::int64_t{1} << 25) - 1;
  static constexpr std::int64_t kMinPackableY = -(std::int64_t{1} << 11);
  static constexpr std::int64_t kMaxPackableY = (std::int64_t{1} << 11) - 1;

  explicit ProjectionWorld(int minY = -64, int maxY = 320, int originX = 0,
                          int originZ = 0, int maxNeighborUpdates = 1000000)
    requires(!dynamic)
      : ProjectionWorld(Extent{}, minY, maxY, originX, originZ,
                        maxNeighborUpdates) {}

  // The arguments describe the selection, not the simulation boundaries.
  ProjectionWorld(std::size_t width, std::size_t depth, int minY, int maxY,
                  int originX = 0, int originZ = 0,
                  int maxNeighborUpdates = 1000000,
                  std::uint64_t budget = std::uint64_t{256} << 20)
    requires(dynamic)
      : ProjectionWorld(Extent{detail::LitematicChunks::span(originX, width),
                               detail::LitematicChunks::span(originZ, depth)},
                        minY, maxY, originX & ~15, originZ & ~15,
                        maxNeighborUpdates, budget) {}

private:
  ProjectionWorld(Extent extent, int minY, int maxY, int originX, int originZ,
                  int maxNeighborUpdates, std::uint64_t budget = 0)
      : Extent(extent), minY_(minY), maxY_(maxY), originX_(originX),
        originZ_(originZ), neighborUpdater_(maxNeighborUpdates) {
    if constexpr (dynamic) {
      if (minY >= maxY || minY < detail::LitematicChunks::minY ||
          maxY > detail::LitematicChunks::maxY)
        throw std::invalid_argument("litematicWorld: selection outside Y [-64,319]");
      minY_ = detail::LitematicChunks::minY;
      maxY_ = detail::LitematicChunks::maxY;
    }
    const std::int64_t spanY =
        static_cast<std::int64_t>(maxY_) - static_cast<std::int64_t>(minY_);
    if (spanY <= 0) {
      throw std::invalid_argument(
          "ProjectionWorld: maxY must be greater than minY");
    }
    constexpr auto maxSpan = static_cast<std::size_t>(
        kMaxPackableXZ - kMinPackableXZ + 1);
    if (!sizeX() || !sizeZ() || sizeX() > maxSpan || sizeZ() > maxSpan)
      throw std::invalid_argument("ProjectionWorld: invalid horizontal extent");
    const std::int64_t minX = originX_, minZ = originZ_;
    const std::int64_t maxX = minX + static_cast<std::int64_t>(sizeX()) - 1;
    const std::int64_t maxZ = minZ + static_cast<std::int64_t>(sizeZ()) - 1;
    const std::int64_t minY64 = minY_;
    const std::int64_t maxYInclusive = static_cast<std::int64_t>(maxY_) - 1;
    if (minX < kMinPackableXZ || maxX > kMaxPackableXZ ||
        minZ < kMinPackableXZ || maxZ > kMaxPackableXZ ||
        minY64 < kMinPackableY || maxYInclusive > kMaxPackableY) {
      throw std::invalid_argument(
          "ProjectionWorld: coordinate domain exceeds packable 26/12-bit range");
    }
    const std::uint64_t heightU64 = static_cast<std::uint64_t>(spanY);
    constexpr std::size_t kMaxSize = std::numeric_limits<std::size_t>::max();
    if (heightU64 > kMaxSize) {
      throw std::invalid_argument(
          "ProjectionWorld: world height exceeds size_t");
    }
    height_ = static_cast<std::size_t>(heightU64);
    if (sizeX() > kMaxSize / sizeZ()) {
      throw std::invalid_argument(
          "ProjectionWorld: SizeX * SizeZ overflows size_t");
    }
    const std::size_t xzArea = sizeX() * sizeZ();
    const std::size_t allocatedHeight =
        tiled ? (((height_ + 15u) / 16u) * 16u)
            : height_;
    sectionsY_ = (height_ + 15u) / 16u;
    if (allocatedHeight > kMaxSize / xzArea) {
      throw std::invalid_argument(
          "ProjectionWorld: grid volume overflows size_t");
    }
    const std::size_t totalCells = xzArea * allocatedHeight;
    if constexpr (dynamic) {
      cells_.initialize(xzArea / 256, airState().id(), budget);
    } else {
      if (totalCells > cells_.max_size())
        throw std::invalid_argument(
            "ProjectionWorld: grid volume exceeds vector::max_size()");
      cells_.assign(totalCells, airState().id());
    }
  }

public:
  ProjectionWorld(const ProjectionWorld &) = delete;
  ProjectionWorld &operator=(const ProjectionWorld &) = delete;
  ProjectionWorld(ProjectionWorld &&) = delete;
  ProjectionWorld &operator=(ProjectionWorld &&) = delete;

  [[nodiscard]] std::size_t allocatedCells() const noexcept {
    return cells_.size();
  }
  [[nodiscard]] const detail::LitematicChunks &chunks() const noexcept
    requires(dynamic)
  {
    return cells_;
  }
  void compactSections() requires(dynamic) { cells_.compact(); }

  void trackBlockChanges(bool enable) requires(dynamic) {
    cells_.trackChanges(enable);
  }
  // As for forEachStoredSection, coordinates are absolute. Do not mutate
  // the world during the callback. Air updates include emptied sections.
  template <class Fn> void drainBlockChanges(Fn &&visit) requires(dynamic) {
    const auto columnsZ = sizeZ() >> 4;
    cells_.drainChanges([&](std::size_t section, unsigned i, BlockState::Id id) {
      const auto column = section / sectionsY_;
      visit(Pos{originX_ + int((column / columnsZ) * 16 + (i & 15)),
                minY_ + int((section % sectionsY_) * 16 + (i >> 8)),
                originZ_ + int((column % columnsZ) * 16 + ((i >> 4) & 15))},
            id);
    });
  }

  // Visit sections in X/Z/Y column order without scanning empty space.
  template <class Fn> void forEachStoredSection(Fn &&visit) const
    requires(dynamic)
  {
    std::size_t i = 0;
    for (std::size_t x = 0; x < sizeX(); x += 16)
      for (std::size_t z = 0; z < sizeZ(); z += 16)
        for (int y = minY_; y < maxY_; y += 16) {
          const auto &blocks = cells_.section(i++);
          if (!blocks.isSingle() || blocks.singleValue() != airState().id())
            visit(Pos{originX_ + int(x), y, originZ_ + int(z)}, blocks);
        }
  }
  [[nodiscard]] int minY() const noexcept { return minY_; }
  [[nodiscard]] int maxY() const noexcept { return maxY_; }
  [[nodiscard]] int originX() const noexcept { return originX_; }
  [[nodiscard]] int originZ() const noexcept { return originZ_; }
  [[nodiscard]] std::size_t height() const noexcept { return height_; }

  [[nodiscard]] bool inBounds(Pos p) const noexcept {
    if (p.y < minY_ || p.y >= maxY_) {
      return false;
    }
    const std::int64_t dx =
        static_cast<std::int64_t>(p.x) - static_cast<std::int64_t>(originX_);
    const std::int64_t dz =
        static_cast<std::int64_t>(p.z) - static_cast<std::int64_t>(originZ_);
    if (dx < 0 || dz < 0) {
      return false;
    }
    return static_cast<std::uint64_t>(dx) < sizeX() &&
           static_cast<std::uint64_t>(dz) < sizeZ();
  }

  [[nodiscard]] bool isLoaded(Pos p) const noexcept { return inBounds(p); }

  [[nodiscard]] BlockState getBlock(Pos p) const noexcept {
    if (!inBounds(p)) {
      return airState();
    }
    return BlockState::fromId(cells_[cellIndex(p)]);
  }

  bool rawSetBlock(Pos p, BlockState state) {
    if (!inBounds(p)) {
      return false;
    }
    notifyHoppers(p);
    if (state.is(Blocks::COMPARATOR))
      wakeChestHoppersNearComparator(p);
    setCell(cellIndex(p), state.id());
    return true;
  }

  bool setBlock(Pos p, BlockState state, int flags = BlockUpdateFlags::kAll,
                int limit = 512) {
    MutationHooks hooks{*this};
    static_assert(BlockMutationHooks<MutationHooks>);
    return executeSetBlock(hooks, p, state, flags, limit);
  }

  bool setBlockAndUpdate(Pos p, BlockState state) {
    return setBlock(p, state, BlockUpdateFlags::kAll);
  }

  [[nodiscard]] bool isHandlingTick() const noexcept { return handlingTick_; }

  [[nodiscard]] bool hasTag(const BlockState &s, BlockTag tag) const noexcept {
    switch (tag) {
    case BlockTag::Rails:
      return isRailBlock(s);
    case BlockTag::Fire:
      return s.is(Blocks::FIRE) || s.is(Blocks::SOUL_FIRE);
    case BlockTag::Fences:
      return s.block().isFence();
    case BlockTag::WoodenFences:
      return s.block().isFence() && !s.is(Blocks::NETHER_BRICK_FENCE);
    case BlockTag::Walls:
      return s.block().isWall();
    case BlockTag::WallPostOverride:
      return (s.block().isSign() &&
              !s.shortName().ends_with("hanging_sign")) ||
             s.block().isBanner() || s.block().isPressurePlate() ||
             s.is(Blocks::TORCH) || s.is(Blocks::REDSTONE_TORCH) ||
             s.is(Blocks::SOUL_TORCH) || s.is(Blocks::COPPER_TORCH) ||
             s.is(Blocks::TRIPWIRE) || s.is(Blocks::CACTUS_FLOWER);
    case BlockTag::UnstableBottomCenter:
      return s.block().isFenceGate();
    case BlockTag::AllSigns:
      return s.block().isSign();
    case BlockTag::AllHangingSigns:
      return s.block().isSign() && s.shortName().ends_with("_hanging_sign");
    case BlockTag::WallHangingSigns:
      return s.block().isSign() &&
             s.shortName().ends_with("_wall_hanging_sign");
    case BlockTag::CeilingHangingSigns:
      return s.block().isSign() && s.shortName().ends_with("_hanging_sign") &&
             !s.shortName().ends_with("_wall_hanging_sign");
    case BlockTag::WallSigns:
      return s.block().isSign() && s.shortName().ends_with("_wall_sign");
    case BlockTag::StandingSigns:
      return s.block().isSign() && s.shortName().ends_with("_sign") &&
             !s.shortName().ends_with("_wall_sign") &&
             !s.shortName().ends_with("_hanging_sign");
    case BlockTag::Signs:
      return s.block().isSign() && !s.shortName().ends_with("_hanging_sign");
    case BlockTag::Banners:
      return s.block().isBanner();
    case BlockTag::Doors:
      return s.block().isDoor();
    case BlockTag::WoodenDoors:
      return s.block().isDoor() && !s.is(Blocks::IRON_DOOR) &&
             !s.shortName().ends_with("copper_door");
    case BlockTag::Trapdoors:
      return s.block().isTrapdoor();
    case BlockTag::WoodenTrapdoors:
      return s.block().isTrapdoor() && !s.is(Blocks::IRON_TRAPDOOR) &&
             !s.shortName().ends_with("copper_trapdoor");
    case BlockTag::FenceGates:
      return s.block().isFenceGate();
    case BlockTag::Lanterns:
      return s.is(Blocks::LANTERN) || s.is(Blocks::SOUL_LANTERN) ||
             s.shortName().ends_with("copper_lantern");
    case BlockTag::CopperGolemStatues:
      return s.shortName().ends_with("copper_golem_statue");
    case BlockTag::LightningRods:
      return s.shortName().ends_with("lightning_rod");
    case BlockTag::ConcretePowder:
      return s.shortName().ends_with("_concrete_powder");
    case BlockTag::Campfires:
      return s.is(Blocks::CAMPFIRE) || s.is(Blocks::SOUL_CAMPFIRE);
    case BlockTag::Candles:
      return s.block().isCandle();
    case BlockTag::CandleCakes:
      return s.block().isCandleCake();
    case BlockTag::Buttons:
      return s.block().isButton();
    case BlockTag::PressurePlates:
      return s.block().isPressurePlate();
    case BlockTag::Slabs:
      return s.block().isSlab();
    case BlockTag::Stairs:
      return s.block().isStairs();
    case BlockTag::WoolCarpets:
      return s.block().isCarpet() && !s.is(Blocks::MOSS_CARPET) &&
             !s.is(Blocks::PALE_MOSS_CARPET);
    case BlockTag::Beds:
      return s.block().isBed();
    case BlockTag::Bars:
      return s.block().isIronBars() &&
             (s.is(Blocks::IRON_BARS) || s.shortName().ends_with("copper_bars"));
    case BlockTag::Leaves:
      return s.block().isLeaves();
    case BlockTag::Replaceable:
      return s.block().metadata().replaceable;
    case BlockTag::CoralBlocks:
      return s.is(Blocks::TUBE_CORAL_BLOCK) ||
             s.is(Blocks::BRAIN_CORAL_BLOCK) ||
             s.is(Blocks::BUBBLE_CORAL_BLOCK) ||
             s.is(Blocks::FIRE_CORAL_BLOCK) || s.is(Blocks::HORN_CORAL_BLOCK);
    case BlockTag::CoralPlants:
      return s.is(Blocks::TUBE_CORAL) || s.is(Blocks::BRAIN_CORAL) ||
             s.is(Blocks::BUBBLE_CORAL) || s.is(Blocks::FIRE_CORAL) ||
             s.is(Blocks::HORN_CORAL);
    case BlockTag::Corals:
      return hasTag(s, BlockTag::CoralPlants) ||
             s.is(Blocks::TUBE_CORAL_FAN) || s.is(Blocks::BRAIN_CORAL_FAN) ||
             s.is(Blocks::BUBBLE_CORAL_FAN) || s.is(Blocks::FIRE_CORAL_FAN) ||
             s.is(Blocks::HORN_CORAL_FAN);
    case BlockTag::WallCorals:
      return s.is(Blocks::TUBE_CORAL_WALL_FAN) ||
             s.is(Blocks::BRAIN_CORAL_WALL_FAN) ||
             s.is(Blocks::BUBBLE_CORAL_WALL_FAN) ||
             s.is(Blocks::FIRE_CORAL_WALL_FAN) ||
             s.is(Blocks::HORN_CORAL_WALL_FAN);
    case BlockTag::InfiniburnOverworld:
      return s.is(Blocks::NETHERRACK) || s.is(Blocks::MAGMA_BLOCK);
    case BlockTag::SoulFireBaseBlocks:
      return s.is(Blocks::SOUL_SAND) || s.is(Blocks::SOUL_SOIL);
    case BlockTag::Ice:
      return s.is(Blocks::ICE) || s.is(Blocks::PACKED_ICE) ||
             s.is(Blocks::BLUE_ICE) || s.is(Blocks::FROSTED_ICE);
    case BlockTag::Sand:
      return s.is(Blocks::SAND) || s.is(Blocks::RED_SAND) ||
             s.is(Blocks::SUSPICIOUS_SAND);
    case BlockTag::CannotSupportSeagrass:
      return s.is(Blocks::MAGMA_BLOCK);
    case BlockTag::CannotSupportKelp:
      return s.is(Blocks::MAGMA_BLOCK);
    case BlockTag::EnablesBubbleColumnPushUp:
      return s.is(Blocks::SOUL_SAND);
    case BlockTag::EnablesBubbleColumnDragDown:
      return s.is(Blocks::MAGMA_BLOCK);
    case BlockTag::SupportsBigDripleaf:
      return s.is(Blocks::CLAY) || s.is(Blocks::COARSE_DIRT) ||
             s.is(Blocks::DIRT) || s.is(Blocks::FARMLAND) ||
             s.is(Blocks::GRASS_BLOCK) || s.is(Blocks::MOSS_BLOCK) ||
             s.is(Blocks::MUD) || s.is(Blocks::MUDDY_MANGROVE_ROOTS) ||
             s.is(Blocks::MYCELIUM) || s.is(Blocks::PODZOL) ||
             s.is(Blocks::ROOTED_DIRT);
    case BlockTag::SupportsSmallDripleaf:
      return s.is(Blocks::CLAY) || s.is(Blocks::MOSS_BLOCK);
    case BlockTag::SnifferEggHatchBoost:
      return s.is(Blocks::MOSS_BLOCK);
    case BlockTag::CannotSupportSnowLayer:
      return s.is(Blocks::BARRIER) || s.is(Blocks::ICE) ||
             s.is(Blocks::PACKED_ICE);
    case BlockTag::SupportOverrideSnowLayer:
      return s.is(Blocks::HONEY_BLOCK) || s.is(Blocks::MUD) ||
             s.is(Blocks::SOUL_SAND);
    case BlockTag::Portals:
      return s.is(Blocks::NETHER_PORTAL) || s.is(Blocks::END_PORTAL) ||
             s.is(Blocks::END_GATEWAY);
    case BlockTag::CopperChests:
      return s.is(Blocks::COPPER_CHEST) ||
             s.is(Blocks::EXPOSED_COPPER_CHEST) ||
             s.is(Blocks::WEATHERED_COPPER_CHEST) ||
             s.is(Blocks::OXIDIZED_COPPER_CHEST) ||
             s.is(Blocks::WAXED_COPPER_CHEST) ||
             s.is(Blocks::WAXED_EXPOSED_COPPER_CHEST) ||
             s.is(Blocks::WAXED_WEATHERED_COPPER_CHEST) ||
             s.is(Blocks::WAXED_OXIDIZED_COPPER_CHEST);
    case BlockTag::SupportsFrogspawn:
      return false;
    case BlockTag::Dirt:
      return s.is(Blocks::COARSE_DIRT) || s.is(Blocks::DIRT) ||
             s.is(Blocks::ROOTED_DIRT);
    case BlockTag::JungleLogs:
      return s.is(Blocks::JUNGLE_LOG) || s.is(Blocks::JUNGLE_WOOD) ||
             s.is(Blocks::STRIPPED_JUNGLE_LOG) ||
             s.is(Blocks::STRIPPED_JUNGLE_WOOD);
    case BlockTag::Logs:
    case BlockTag::PreventsNearbyLeafDecay:
      return isLogOrStemBlock(s);
    case BlockTag::Snow:
      return s.is(Blocks::POWDER_SNOW) || s.is(Blocks::SNOW) ||
             s.is(Blocks::SNOW_BLOCK);
    case BlockTag::SupportsVegetation:
      return isSupportsVegetationBlock(s);
    case BlockTag::SupportsDryVegetation:
      return isSupportsVegetationBlock(s) || hasTag(s, BlockTag::Sand) ||
             isTerracottaBlock(s);
    case BlockTag::SupportsAzalea:
    case BlockTag::SupportsMangrovePropagule:
      return isSupportsVegetationBlock(s) || s.is(Blocks::CLAY);
    case BlockTag::SupportsWitherRose:
      return isSupportsVegetationBlock(s) || s.is(Blocks::NETHERRACK) ||
             s.is(Blocks::SOUL_SAND) || s.is(Blocks::SOUL_SOIL);
    case BlockTag::SupportsCrimsonRoots:
    case BlockTag::SupportsWarpedRoots:
    case BlockTag::SupportsNetherSprouts:
    case BlockTag::SupportsCrimsonFungus:
    case BlockTag::SupportsWarpedFungus:
      return isSupportsVegetationBlock(s) || s.is(Blocks::CRIMSON_NYLIUM) ||
             s.is(Blocks::WARPED_NYLIUM) || s.is(Blocks::SOUL_SOIL);
    case BlockTag::SupportsCrops:
    case BlockTag::SupportsMelonStem:
    case BlockTag::SupportsPumpkinStem:
    case BlockTag::GrowsCrops:
      return s.is(Blocks::FARMLAND);
    case BlockTag::SupportsNetherWart:
      return s.is(Blocks::SOUL_SAND);
    case BlockTag::SupportsCocoa:
      return hasTag(s, BlockTag::JungleLogs);
    case BlockTag::SupportsChorusPlant:
    case BlockTag::SupportsChorusFlower:
      return s.is(Blocks::END_STONE);
    case BlockTag::SupportsBamboo:
      return isSupportsVegetationBlock(s) || hasTag(s, BlockTag::Sand) ||
             s.is(Blocks::BAMBOO) || s.is(Blocks::BAMBOO_SAPLING) ||
             s.is(Blocks::GRAVEL) || s.is(Blocks::SUSPICIOUS_GRAVEL);
    case BlockTag::SupportsCactus:
      return hasTag(s, BlockTag::Sand);
    case BlockTag::SupportsSugarCane:
      return isSupportsVegetationBlock(s) || hasTag(s, BlockTag::Sand);
    case BlockTag::SupportsSugarCaneAdjacently:
      return s.is(Blocks::FROSTED_ICE);
    case BlockTag::SupportsLilyPad:
      return s.is(Blocks::ICE) || s.is(Blocks::FROSTED_ICE);
    case BlockTag::SupportsHangingMangrovePropagule:
      return s.is(Blocks::MANGROVE_LEAVES);
    case BlockTag::SupportOverrideCactusFlower:
      return s.is(Blocks::CACTUS) || s.is(Blocks::FARMLAND);
    case BlockTag::OverridesMushroomLightRequirement:
      return s.is(Blocks::CRIMSON_NYLIUM) || s.is(Blocks::WARPED_NYLIUM) ||
             s.is(Blocks::MYCELIUM) || s.is(Blocks::PODZOL);
    case BlockTag::MaintainsFarmland:
      return s.block().isFenceGate() || s.is(Blocks::MOVING_PISTON) ||
             s.is(Blocks::BEETROOTS) || s.is(Blocks::CARROTS) ||
             s.is(Blocks::POTATOES) || s.is(Blocks::WHEAT) ||
             s.is(Blocks::TORCHFLOWER) || s.is(Blocks::TORCHFLOWER_CROP) ||
             s.is(Blocks::PITCHER_CROP) || s.is(Blocks::MELON_STEM) ||
             s.is(Blocks::PUMPKIN_STEM) ||
             s.is(Blocks::ATTACHED_MELON_STEM) ||
             s.is(Blocks::ATTACHED_PUMPKIN_STEM);
    case BlockTag::Nylium:
      return s.is(Blocks::CRIMSON_NYLIUM) || s.is(Blocks::WARPED_NYLIUM);
    case BlockTag::BaseStoneOverworld:
      return s.is(Blocks::ANDESITE) || s.is(Blocks::DEEPSLATE) ||
             s.is(Blocks::DIORITE) || s.is(Blocks::GRANITE) ||
             s.is(Blocks::STONE) || s.is(Blocks::TUFF);
    case BlockTag::DoesNotBlockHoppers:
      return s.is(Blocks::BEEHIVE) || s.is(Blocks::BEE_NEST);
    default:
      return false;
    }
  }

  [[nodiscard]] std::optional<bool> hasBlockTag(const BlockState &s,
                                                std::string_view tag) const noexcept {
    if (tag == "minecraft:rails")
      return hasTag(s, BlockTag::Rails);
    if (tag == "minecraft:fire")
      return hasTag(s, BlockTag::Fire);
    if (tag == "minecraft:fences")
      return hasTag(s, BlockTag::Fences);
    if (tag == "minecraft:wooden_fences")
      return hasTag(s, BlockTag::WoodenFences);
    if (tag == "minecraft:walls")
      return hasTag(s, BlockTag::Walls);
    if (tag == "minecraft:wall_post_override")
      return hasTag(s, BlockTag::WallPostOverride);
    if (tag == "minecraft:unstable_bottom_center")
      return hasTag(s, BlockTag::UnstableBottomCenter);
    if (tag == "minecraft:all_signs")
      return hasTag(s, BlockTag::AllSigns);
    if (tag == "minecraft:all_hanging_signs")
      return hasTag(s, BlockTag::AllHangingSigns);
    if (tag == "minecraft:wall_hanging_signs")
      return hasTag(s, BlockTag::WallHangingSigns);
    if (tag == "minecraft:ceiling_hanging_signs")
      return hasTag(s, BlockTag::CeilingHangingSigns);
    if (tag == "minecraft:wall_signs")
      return hasTag(s, BlockTag::WallSigns);
    if (tag == "minecraft:standing_signs")
      return hasTag(s, BlockTag::StandingSigns);
    if (tag == "minecraft:signs")
      return hasTag(s, BlockTag::Signs);
    if (tag == "minecraft:banners")
      return hasTag(s, BlockTag::Banners);
    if (tag == "minecraft:doors")
      return hasTag(s, BlockTag::Doors);
    if (tag == "minecraft:wooden_doors")
      return hasTag(s, BlockTag::WoodenDoors);
    if (tag == "minecraft:trapdoors")
      return hasTag(s, BlockTag::Trapdoors);
    if (tag == "minecraft:wooden_trapdoors")
      return hasTag(s, BlockTag::WoodenTrapdoors);
    if (tag == "minecraft:fence_gates")
      return hasTag(s, BlockTag::FenceGates);
    if (tag == "minecraft:lanterns")
      return hasTag(s, BlockTag::Lanterns);
    if (tag == "minecraft:copper_golem_statues")
      return hasTag(s, BlockTag::CopperGolemStatues);
    if (tag == "minecraft:lightning_rods")
      return hasTag(s, BlockTag::LightningRods);
    if (tag == "minecraft:concrete_powder")
      return hasTag(s, BlockTag::ConcretePowder);
    if (tag == "minecraft:campfires")
      return hasTag(s, BlockTag::Campfires);
    if (tag == "minecraft:candles")
      return hasTag(s, BlockTag::Candles);
    if (tag == "minecraft:candle_cakes")
      return hasTag(s, BlockTag::CandleCakes);
    if (tag == "minecraft:buttons")
      return hasTag(s, BlockTag::Buttons);
    if (tag == "minecraft:pressure_plates")
      return hasTag(s, BlockTag::PressurePlates);
    if (tag == "minecraft:slabs")
      return hasTag(s, BlockTag::Slabs);
    if (tag == "minecraft:stairs")
      return hasTag(s, BlockTag::Stairs);
    if (tag == "minecraft:wool_carpets")
      return hasTag(s, BlockTag::WoolCarpets);
    if (tag == "minecraft:beds")
      return hasTag(s, BlockTag::Beds);
    if (tag == "minecraft:bars")
      return hasTag(s, BlockTag::Bars);
    if (tag == "minecraft:leaves")
      return hasTag(s, BlockTag::Leaves);
    if (tag == "minecraft:replaceable")
      return hasTag(s, BlockTag::Replaceable);
    if (tag == "minecraft:coral_blocks")
      return hasTag(s, BlockTag::CoralBlocks);
    if (tag == "minecraft:coral_plants")
      return hasTag(s, BlockTag::CoralPlants);
    if (tag == "minecraft:corals")
      return hasTag(s, BlockTag::Corals);
    if (tag == "minecraft:wall_corals")
      return hasTag(s, BlockTag::WallCorals);
    if (tag == "minecraft:infiniburn_overworld")
      return hasTag(s, BlockTag::InfiniburnOverworld);
    if (tag == "minecraft:soul_fire_base_blocks")
      return hasTag(s, BlockTag::SoulFireBaseBlocks);
    if (tag == "minecraft:ice")
      return hasTag(s, BlockTag::Ice);
    if (tag == "minecraft:sand")
      return hasTag(s, BlockTag::Sand);
    if (tag == "minecraft:cannot_support_seagrass")
      return hasTag(s, BlockTag::CannotSupportSeagrass);
    if (tag == "minecraft:cannot_support_kelp")
      return hasTag(s, BlockTag::CannotSupportKelp);
    if (tag == "minecraft:enables_bubble_column_push_up")
      return hasTag(s, BlockTag::EnablesBubbleColumnPushUp);
    if (tag == "minecraft:enables_bubble_column_drag_down")
      return hasTag(s, BlockTag::EnablesBubbleColumnDragDown);
    if (tag == "minecraft:supports_big_dripleaf")
      return hasTag(s, BlockTag::SupportsBigDripleaf);
    if (tag == "minecraft:supports_small_dripleaf")
      return hasTag(s, BlockTag::SupportsSmallDripleaf);
    if (tag == "minecraft:sniffer_egg_hatch_boost")
      return hasTag(s, BlockTag::SnifferEggHatchBoost);
    if (tag == "minecraft:cannot_support_snow_layer")
      return hasTag(s, BlockTag::CannotSupportSnowLayer);
    if (tag == "minecraft:support_override_snow_layer")
      return hasTag(s, BlockTag::SupportOverrideSnowLayer);
    if (tag == "minecraft:portals")
      return hasTag(s, BlockTag::Portals);
    if (tag == "minecraft:copper_chests")
      return hasTag(s, BlockTag::CopperChests);
    if (tag == "minecraft:supports_frogspawn")
      return hasTag(s, BlockTag::SupportsFrogspawn);
    if (tag == "minecraft:dirt")
      return hasTag(s, BlockTag::Dirt);
    if (tag == "minecraft:jungle_logs")
      return hasTag(s, BlockTag::JungleLogs);
    if (tag == "minecraft:logs")
      return hasTag(s, BlockTag::Logs);
    if (tag == "minecraft:prevents_nearby_leaf_decay")
      return hasTag(s, BlockTag::PreventsNearbyLeafDecay);
    if (tag == "minecraft:snow")
      return hasTag(s, BlockTag::Snow);
    if (tag == "minecraft:supports_vegetation")
      return hasTag(s, BlockTag::SupportsVegetation);
    if (tag == "minecraft:supports_dry_vegetation")
      return hasTag(s, BlockTag::SupportsDryVegetation);
    if (tag == "minecraft:supports_azalea")
      return hasTag(s, BlockTag::SupportsAzalea);
    if (tag == "minecraft:supports_wither_rose")
      return hasTag(s, BlockTag::SupportsWitherRose);
    if (tag == "minecraft:supports_crimson_roots")
      return hasTag(s, BlockTag::SupportsCrimsonRoots);
    if (tag == "minecraft:supports_warped_roots")
      return hasTag(s, BlockTag::SupportsWarpedRoots);
    if (tag == "minecraft:supports_nether_sprouts")
      return hasTag(s, BlockTag::SupportsNetherSprouts);
    if (tag == "minecraft:supports_crimson_fungus")
      return hasTag(s, BlockTag::SupportsCrimsonFungus);
    if (tag == "minecraft:supports_warped_fungus")
      return hasTag(s, BlockTag::SupportsWarpedFungus);
    if (tag == "minecraft:supports_crops")
      return hasTag(s, BlockTag::SupportsCrops);
    if (tag == "minecraft:supports_melon_stem")
      return hasTag(s, BlockTag::SupportsMelonStem);
    if (tag == "minecraft:supports_pumpkin_stem")
      return hasTag(s, BlockTag::SupportsPumpkinStem);
    if (tag == "minecraft:grows_crops")
      return hasTag(s, BlockTag::GrowsCrops);
    if (tag == "minecraft:supports_nether_wart")
      return hasTag(s, BlockTag::SupportsNetherWart);
    if (tag == "minecraft:supports_cocoa")
      return hasTag(s, BlockTag::SupportsCocoa);
    if (tag == "minecraft:supports_chorus_plant")
      return hasTag(s, BlockTag::SupportsChorusPlant);
    if (tag == "minecraft:supports_chorus_flower")
      return hasTag(s, BlockTag::SupportsChorusFlower);
    if (tag == "minecraft:supports_bamboo")
      return hasTag(s, BlockTag::SupportsBamboo);
    if (tag == "minecraft:supports_cactus")
      return hasTag(s, BlockTag::SupportsCactus);
    if (tag == "minecraft:supports_sugar_cane")
      return hasTag(s, BlockTag::SupportsSugarCane);
    if (tag == "minecraft:supports_sugar_cane_adjacently")
      return hasTag(s, BlockTag::SupportsSugarCaneAdjacently);
    if (tag == "minecraft:supports_lily_pad")
      return hasTag(s, BlockTag::SupportsLilyPad);
    if (tag == "minecraft:supports_mangrove_propagule")
      return hasTag(s, BlockTag::SupportsMangrovePropagule);
    if (tag == "minecraft:supports_hanging_mangrove_propagule")
      return hasTag(s, BlockTag::SupportsHangingMangrovePropagule);
    if (tag == "minecraft:support_override_cactus_flower")
      return hasTag(s, BlockTag::SupportOverrideCactusFlower);
    if (tag == "minecraft:overrides_mushroom_light_requirement")
      return hasTag(s, BlockTag::OverridesMushroomLightRequirement);
    if (tag == "minecraft:maintains_farmland")
      return hasTag(s, BlockTag::MaintainsFarmland);
    if (tag == "minecraft:nylium")
      return hasTag(s, BlockTag::Nylium);
    if (tag == "minecraft:base_stone_overworld")
      return hasTag(s, BlockTag::BaseStoneOverworld);
    if (tag == "minecraft:does_not_block_hoppers")
      return hasTag(s, BlockTag::DoesNotBlockHoppers);
    return std::nullopt;
  }

  [[nodiscard]] bool isSignalSource(const BlockState &s) const {
    return behaviours_.isSignalSource(*this, s, unavailablePolicy_);
  }

  void affectNeighborsAfterRemoval(Pos p, const BlockState &old,
                                   bool movedByPiston) {
    behaviours_.affectNeighborsAfterRemoval(*this, p, old, movedByPiston,
                                            unavailablePolicy_);
  }

  BlockState updateFromNeighbourShapes(Pos p, const BlockState &input) {
    BlockState state = input;
    for (const Direction d : kShapeUpdateOrder) {
      const Pos neighborPos = p.relative(d);
      state = updateShapeState(p, state, d, neighborPos, getBlock(neighborPos));
    }
    return state;
  }

  // ---- Moving Piston Block Entities ----
  [[nodiscard]] std::shared_ptr<GridPistonEntity>
  pistonEntityAt(Pos p) const {
    if (auto it = pistonEntities_.find(p); it != pistonEntities_.end()) {
      return it->second;
    }
    return nullptr;
  }

  void emplacePistonEntity(Pos p, BlockState s, Direction d, bool extending,
                           bool source) {
    auto entity = std::make_shared<GridPistonEntity>(
        GridPistonEntity{p, std::move(s), d, extending, source});
    if (auto it = pistonEntities_.find(p); it != pistonEntities_.end()) {
      if (it->second) {
        it->second->removed = true;
      }
      it->second = entity;
    } else {
      pistonEntities_.emplace(p, entity);
    }
    auto &tickers = blockEntityTickers_;
    if (auto sit = tickers.pistonTickerSlots.find(p);
        sit != tickers.pistonTickerSlots.end()) {
      sit->second->entity = std::move(entity);
      sit->second->removed = false;
      return;
    }
    auto slot = std::make_unique<GridPistonTickerSlot>();
    slot->pos = p;
    slot->entity = std::move(entity);
    GridPistonTickerSlot *raw = slot.get();
    tickers.pistonTickerSlots[p] = raw;
    const bool defer = tickers.tickingPistonBlockEntities ||
                       tickers.tickingUnifiedBlockEntities;
    (defer ? tickers.pendingPistonTickers : tickers.pistonTickers)
        .push_back(std::move(slot));
    tickers.enqueueUnifiedTicker(GridUnifiedBlockEntityTicker{
        GridBlockEntityTickerKind::Piston, raw, nullptr, nullptr, nullptr});
  }

  void removePistonEntity(Pos p) {
    if (auto it = pistonEntities_.find(p); it != pistonEntities_.end()) {
      if (it->second) {
        it->second->removed = true;
      }
      pistonEntities_.erase(it);
    }
    auto &tickers = blockEntityTickers_;
    if (auto sit = tickers.pistonTickerSlots.find(p);
        sit != tickers.pistonTickerSlots.end()) {
      sit->second->removed = true;
      tickers.pistonTickerSlots.erase(sit);
      tickers.hasDeadBlockEntityTickers = true;
    }
  }

  void mergePendingPistonTickers() {
    auto &tickers = blockEntityTickers_;
    sim::mergePendingTickers(tickers.pistonTickers, tickers.pendingPistonTickers);
  }

  void sweepUnifiedTickers() {
    auto &tickers = blockEntityTickers_;
    if (!tickers.hasDeadBlockEntityTickers) {
      return;
    }
    tickers.hasDeadBlockEntityTickers = false;
    auto isDeadEntry = [](const GridUnifiedBlockEntityTicker &entry) noexcept {
      switch (entry.kind) {
      case GridBlockEntityTickerKind::Piston:
        return !entry.piston || entry.piston->removed;
      case GridBlockEntityTickerKind::Hopper:
        return !entry.hopper || entry.hopper->removed;
      case GridBlockEntityTickerKind::Crafter:
        return !entry.crafter || entry.crafter->removed;
      case GridBlockEntityTickerKind::Furnace:
        return !entry.furnace || entry.furnace->removed;
      }
      return true;
    };
    sim::sweepTickers(tickers.unifiedBlockEntityTickers,
                      tickers.pendingUnifiedBlockEntityTickers, isDeadEntry);
    sim::sweepTickerSlots(tickers.pistonTickers, tickers.pendingPistonTickers);
    sim::sweepTickerSlots(tickers.hopperTickers, tickers.pendingHopperTickers);
    sim::sweepTickerSlots(tickers.crafterTickers, tickers.pendingCrafterTickers);
    sim::sweepTickerSlots(tickers.furnaceTickers, tickers.pendingFurnaceTickers);
  }

  void sweepPistonTickers() { sweepUnifiedTickers(); }

  void registerHopperTicker(Pos p) {
    auto &tickers = blockEntityTickers_;
    registerPosTicker(p, tickers.hopperTickerSlots, tickers.hopperTickers,
                      tickers.pendingHopperTickers,
                      tickers.tickingHopperBlockEntities,
                      [](GridHopperTickerSlot *raw) {
                        return GridUnifiedBlockEntityTicker{
                            GridBlockEntityTickerKind::Hopper, nullptr, raw,
                            nullptr, nullptr};
                      });
  }

  void unregisterHopperTicker(Pos p) noexcept {
    unregisterPosTicker(p, blockEntityTickers_.hopperTickerSlots);
  }

  void mergePendingHopperTickers() {
    auto &tickers = blockEntityTickers_;
    sim::mergePendingTickers(tickers.hopperTickers, tickers.pendingHopperTickers);
  }

  void registerCrafterTicker(Pos p) {
    auto &tickers = blockEntityTickers_;
    registerPosTicker(p, tickers.crafterTickerSlots, tickers.crafterTickers,
                      tickers.pendingCrafterTickers,
                      tickers.tickingCrafterBlockEntities,
                      [](GridCrafterTickerSlot *raw) {
                        return GridUnifiedBlockEntityTicker{
                            GridBlockEntityTickerKind::Crafter, nullptr,
                            nullptr, raw, nullptr};
                      });
  }

  void unregisterCrafterTicker(Pos p) noexcept {
    unregisterPosTicker(p, blockEntityTickers_.crafterTickerSlots);
  }

  void mergePendingCrafterTickers() {
    auto &tickers = blockEntityTickers_;
    sim::mergePendingTickers(tickers.crafterTickers, tickers.pendingCrafterTickers);
  }

  void registerFurnaceTicker(Pos p) {
    auto &tickers = blockEntityTickers_;
    registerPosTicker(p, tickers.furnaceTickerSlots, tickers.furnaceTickers,
                      tickers.pendingFurnaceTickers,
                      tickers.tickingFurnaceBlockEntities,
                      [](GridFurnaceTickerSlot *raw) {
                        return GridUnifiedBlockEntityTicker{
                            GridBlockEntityTickerKind::Furnace, nullptr,
                            nullptr, nullptr, raw};
                      });
  }

  void unregisterFurnaceTicker(Pos p) noexcept {
    unregisterPosTicker(p, blockEntityTickers_.furnaceTickerSlots);
  }

  void mergePendingFurnaceTickers() {
    auto &tickers = blockEntityTickers_;
    sim::mergePendingTickers(tickers.furnaceTickers, tickers.pendingFurnaceTickers);
  }

  [[nodiscard]] GridBlockEntityTickerManager &blockEntityTickers() noexcept {
    return blockEntityTickers_;
  }

  [[nodiscard]] std::size_t pistonEntityCount() const noexcept {
    return pistonEntities_.size();
  }

  [[nodiscard]] const PosMap<std::shared_ptr<GridPistonEntity>> &
  pistonEntities() const noexcept {
    return pistonEntities_;
  }

  // ---- Lightweight Grid Containers ----
  [[nodiscard]] std::shared_ptr<GridContainerBlockEntity>
  containerSharedAt(Pos p) const noexcept {
    if (auto it = containers_.find(p); it != containers_.end())
      return it->second;
    return nullptr;
  }

  [[nodiscard]] GridContainerBlockEntity *containerAt(Pos p) noexcept {
    if (auto it = containers_.find(p); it != containers_.end())
      return it->second.get();
    return nullptr;
  }

  [[nodiscard]] const GridContainerBlockEntity *
  containerAt(Pos p) const noexcept {
    if (auto it = containers_.find(p); it != containers_.end())
      return it->second.get();
    return nullptr;
  }

  GridContainerBlockEntity &ensureContainer(Pos p, sim::ContainerKind kind,
                                            int slots = -1) {
    auto syncTickerForKind = [&](sim::ContainerKind k) {
      if (k == sim::ContainerKind::Hopper) {
        registerHopperTicker(p);
      } else {
        unregisterHopperTicker(p);
      }
      if (k == sim::ContainerKind::Crafter) {
        registerCrafterTicker(p);
      } else {
        unregisterCrafterTicker(p);
      }
      if (sim::isFurnaceContainerKind(k)) {
        registerFurnaceTicker(p);
      } else {
        unregisterFurnaceTicker(p);
      }
    };
    if (auto it = containers_.find(p); it != containers_.end()) {
      if (it->second && it->second->inv.kind == kind &&
          (slots < 0 || it->second->inv.size() == slots)) {
        it->second->pos = p;
        it->second->removed = false;
        syncTickerForKind(kind);
        return *it->second;
      }
      if (it->second) {
        detachHopperListeners(*it->second);
        it->second->removed = true;
      }
      notifyHoppers(p);
      it->second = std::make_shared<GridContainerBlockEntity>(
          GridContainerBlockEntity{sim::ContainerInventory(kind, slots), p});
      syncTickerForKind(kind);
      return *it->second;
    }
    notifyHoppers(p);
    auto ptr = std::make_shared<GridContainerBlockEntity>(
        GridContainerBlockEntity{sim::ContainerInventory(kind, slots), p});
    auto [it, _] = containers_.emplace(p, std::move(ptr));
    syncTickerForKind(kind);
    return *it->second;
  }

  void removeContainer(Pos p) noexcept {
    unregisterHopperTicker(p);
    unregisterCrafterTicker(p);
    unregisterFurnaceTicker(p);
    if (auto it = containers_.find(p); it != containers_.end()) {
      if (it->second) {
        detachHopperListeners(*it->second);
        it->second->removed = true;
      }
      notifyHoppers(p);
      containers_.erase(it);
    }
  }

  [[nodiscard]] std::size_t containerCount() const noexcept {
    return containers_.size();
  }

  using CraftingMatcher =
      std::function<std::optional<sim::SimCraftingMatch>(
          std::span<const ItemStack>)>;
  using SmeltingMatcher =
      std::function<std::optional<sim::SimSmeltingMatch>(
          sim::ContainerKind, const ItemStack &)>;

  void setCraftingMatcher(CraftingMatcher matcher) {
    craftingMatcher_ = std::move(matcher);
  }

  void setSmeltingMatcher(SmeltingMatcher matcher) {
    smeltingMatcher_ = std::move(matcher);
  }

  [[nodiscard]] std::optional<sim::SimCraftingMatch>
  matchCrafting(std::span<const ItemStack> slots) const {
    return craftingMatcher_ ? craftingMatcher_(slots) : std::nullopt;
  }

  [[nodiscard]] std::optional<sim::SimSmeltingMatch>
  matchSmelting(sim::ContainerKind kind, const ItemStack &ingredient) const {
    return smeltingMatcher_ ? smeltingMatcher_(kind, ingredient) : std::nullopt;
  }

  void setContainerSlotInternal(GridContainerBlockEntity &c, int slot,
                                const ItemStack &stack) {
    const bool furnaceSlot0 =
        sim::isFurnaceContainerKind(c.inv.kind) && slot == 0;
    const bool sameFurnaceInput =
        furnaceSlot0 && !stack.empty() &&
        c.inv.getItem(0).isSameItemSameComponents(stack);
    c.inv.setItem(slot, stack);
    notifyHoppers(c.pos);
    if (furnaceSlot0 && !sameFurnaceInput) {
      const ItemStack &newInput = c.inv.getItem(0);
      int totalTime = 200;
      if (!newInput.empty() && smeltingMatcher_) {
        if (auto match = smeltingMatcher_(c.inv.kind, newInput)) {
          totalTime = match->cookingTime;
        }
      }
      c.cookingTotalTime = totalTime;
      c.cookingTimer = 0;
    }
  }

  void setContainerChanged(Pos p) {
    notifyHoppers(p);
    if (auto *c = containerAt(p))
      c->inv.markMutated();
    if (inBounds(p)) {
      const BlockState s = getBlock(p);
      updateNeighbourForOutputSignal(p, s.block());
    }
  }

  bool setContainerItem(Pos p, int slot, const ItemStack &stack) {
    auto *c = containerAt(p);
    if (!c)
      return false;
    setContainerSlotInternal(*c, slot, stack);
    if (inBounds(p)) {
      const BlockState s = getBlock(p);
      updateNeighbourForOutputSignal(p, s.block());
    }
    return true;
  }

  bool setCrafterSlotState(Pos p, int slot, bool enabled) {
    auto *c = containerAt(p);
    if (!c || c->inv.kind != sim::ContainerKind::Crafter ||
        !c->inv.slotCanBeDisabled(slot)) {
      return false;
    }
    c->inv.setSlotDisabled(slot, !enabled);
    setContainerChanged(p);
    return true;
  }

  // A hopper listens at its own position, both transfer faces and the other
  // halves of double chests. Keep links across transfers and cooldowns.
  void wakeHopper(Pos pos) noexcept {
    if (auto *be = containerAt(pos))
      be->sleeping = false;
  }

  void notifyHoppers(Pos pos) noexcept {
    if (auto it = hopperListeners_.find(pos); it != hopperListeners_.end())
      for (Pos p : it->second)
        wakeHopper(p);
  }

  void wakeChestHoppersNearComparator(Pos pos) {
    if (hopperListeners_.empty())
      return;
    for (Pos p : sim::hopper_detail::comparatorPositions(pos))
      if (sim::isChestBlockState(getBlock(p)))
        notifyHoppers(p);
  }

  void detachHopperListeners(GridContainerBlockEntity &be) noexcept {
    for (Pos pos : be.watched) {
      auto it = hopperListeners_.find(pos);
      if (it == hopperListeners_.end())
        continue;
      std::erase(it->second, be.pos);
      if (it->second.empty())
        hopperListeners_.erase(it);
    }
    be.watched.clear();
    be.sleeping = false;
  }

  void putHopperToSleep(GridContainerBlockEntity &be) {
    using Traits = sim::ContainerWorldTraits<ProjectionWorld>;
    const Pos above = be.pos.relative(Direction::Up);
    const Pos target = be.pos.relative(be.hopperFacing);
    std::array<Pos, 5> positions{be.pos, above, target};
    std::size_t count = 3;
    for (Pos p : {above, target}) {
      if (!sim::isChestBlockState(getBlock(p)))
        continue;
      if (auto other = sim::resolveDoubleChestPartnerT<ProjectionWorld, Traits>(
              *this, p, getBlock(p)))
        positions[count++] = *other;
    }
    if (!std::equal(be.watched.begin(), be.watched.end(), positions.begin(),
                    positions.begin() + count)) {
      detachHopperListeners(be);
      be.watched.assign(positions.begin(), positions.begin() + count);
      for (Pos p : be.watched)
        hopperListeners_[p].push_back(be.pos);
    }
    be.sleeping = true;
  }

  void notifyHopperSpace(const Aabb &box, bool cart) {
    if (hopperListeners_.empty())
      return;
    // Include both the section above a hopper and the lip of its own cell.
    for (int x = collisionFloorToInt(box.minX);
         x <= collisionFloorToInt(box.maxX); ++x)
      for (int y = collisionFloorToInt(box.minY);
           y <= collisionFloorToInt(box.maxY); ++y)
        for (int z = collisionFloorToInt(box.minZ);
             z <= collisionFloorToInt(box.maxZ); ++z) {
          Pos p{x, y, z};
          if (cart) {
            notifyHoppers(p);
          } else {
            for (Pos hopper : {p, p.relative(Direction::Down)})
              if (box.intersects(sim::hopperSuckAabbWorldSim(hopper)))
                wakeHopper(hopper);
          }
        }
  }

  void syncHopperSpace(GridEntity &entity, bool entering = false) {
    if (!entity.hasTransferableCargo() && !entity.isItemEntity())
      return;
    auto &old = entity.lastTrackedBox;
    const auto box = entity.boundingBox();
    const auto version = entity.cargo ? entity.cargo->modCount : 0;
    const bool moved =
        old.minX != box.minX || old.minY != box.minY || old.minZ != box.minZ;
    if (entering || moved || entity.lastCargoVersion != version ||
        entity.itemStack.count != entity.lastStackCount) {
      if (!entering && moved)
        notifyHopperSpace(old, entity.cargo.has_value());
      notifyHopperSpace(box, entity.cargo.has_value());
      old = box;
      entity.lastCargoVersion = version;
      entity.lastStackCount = entity.itemStack.count;
    }
  }

  GridEntity *pickCart(Pos pos, GridContainerBlockEntity *hopper = nullptr) {
    const Aabb box{double(pos.x), double(pos.y), double(pos.z),
                   pos.x + 1.0,   pos.y + 1.0,   pos.z + 1.0};
    auto candidates = entitiesIn(box);
    std::erase_if(candidates, [](GridEntity *e) { return !e->hasTransferableCargo(); });
    if (candidates.empty())
      return nullptr;
    // Multiple candidates require a fresh random choice on the next attempt.
    if (hopper && candidates.size() > 1)
      hopper->retryTransfer = true;
    return candidates[random.nextInt(static_cast<int>(candidates.size()))];
  }

  void collectHopperCart(GridEntity &cart) {
    using Traits = sim::ContainerWorldTraits<ProjectionWorld>;
    auto &inv = *cart.cargo;
    Pos above = cart.blockPosition();
    above.y = collisionFloorToInt(cart.position.y + 1.5);
    // A full cart still triggers chest updates on failed extraction.
    if (inv.isInventoryFull() && !sim::isChestBlockState(getBlock(above)))
      return;
    auto collect = [&](const Aabb &box) {
      bool consumed = false;
      forEachItemEntityInAabb(box, [&](GridEntity &item) {
        item.itemStack =
            sim::insertFromFace(inv, item.itemStack, Direction::Up);
        if (!item.itemStack.empty())
          return true;
        item.discard();
        markEntityRemoved();
        consumed = true;
        return false;
      });
      return consumed;
    };
    auto src = Traits::resolveView(*this, above);
    if (src.valid()) {
      const bool chest = sim::isChestBlockState(getBlock(above));
      const bool furnace = Traits::viewIsSingleFurnace(src);
      const bool brewing =
          src.first->inv.kind == sim::ContainerKind::BrewingStand;
      const int count = furnace ? 2 : (brewing ? 4 : src.size());
      for (int i = 0; i < count; ++i) {
        const int slot = furnace ? 2 - i : i;
        const ItemStack original = src.getItem(slot);
        if (original.empty() ||
            !sim::canTakeItemFromFaceForKind(Traits::viewKindAtSlot(src, slot),
                                             slot % src.first->inv.size(),
                                             original, Direction::Down))
          continue;
        auto one = Traits::viewRemoveItem(*this, src, slot, 1);
        if (chest)
          Traits::viewSetHalfChanged(*this, src, slot);
        if (sim::insertFromFace(inv, one, Direction::Up).empty()) {
          Traits::viewSetChanged(*this, src);
          return;
        }
        Traits::viewRestoreItem(src, slot, original);
        // Only an emptied slot needs vanilla's notifying setItem on rollback.
        if (chest && original.count == 1)
          Traits::viewSetHalfChanged(*this, src, slot);
      }
    } else if (collect(sim::hopperSuckAabbWorldSim({0, 0, 0}).move(
                   cart.position.x - 0.5, cart.position.y,
                   cart.position.z - 0.5))) {
      return;
    }
    // Even with a container above, check the local pickup box on failure.
    collect(cart.boundingBox().inflate(0.25, 0, 0.25));
  }

  int detectorCartSignal(Pos p) {
    int signal = -1;
    for (auto *cart : entitiesIn({p.x + 0.2, double(p.y), p.z + 0.2, p.x + 0.8,
                                  p.y + 0.8, p.z + 0.8})) {
      if (!cart->isMinecart()) continue;
      if (cart->cartKind == GridCartKind::CommandBlock)
        return cart->commandResult;
      if (cart->cargo && signal < 0)
        signal = cart->cargo->singleComparatorSignal();
    }
    return std::max(0, signal);
  }

  // TODO: the command interpreter and mob spawning require an external host.
  // Never run commands from an imported schematic on the host machine.
  std::function<int(GridEntity &)> cartCommand;
  std::function<void(GridEntity &)> cartSpawner;
  void runCartCommand(GridEntity &cart) {
    if (!cartCommand)
      throw std::logic_error("projection command cart needs a handler");
    cart.commandResult = cartCommand(cart);
  }
  void tickCartSpawner(GridEntity &cart) {
    if (!cartSpawner)
      throw std::logic_error("projection spawner cart needs a handler");
    cartSpawner(cart);
  }
  void tickProjectile(GridEntity &e) {
    sim::tickProjectionProjectile(*this, e);
    if (!e.removed && e.isArrow()) {
      synchronizeEntityAfterMove(e, e.oldPosition);
      const auto box = e.boundingBox();
      for (int x = collisionFloorToInt(box.minX);
           x <= collisionFloorToInt(box.maxX); ++x)
        for (int y = collisionFloorToInt(box.minY);
             y <= collisionFloorToInt(box.maxY); ++y)
          for (int z = collisionFloorToInt(box.minZ);
               z <= collisionFloorToInt(box.maxZ); ++z) {
            const Pos p{x, y, z};
            const BlockState state = getBlock(p);
            if (state.block().isButton())
              redstone_sim::buttonEntityInsideT(*this, p, state, e);
          }
    }
  }

  // ---- Lightweight Grid Entities (E1 EntityTickList + E3 EntitySpatialIndex)
  // ----
  // Commands can arrive several frames after picking. Resolve the lifetime ID
  // on the simulation thread, never a pointer or the cart's former position.
  GridEntity *gridEntityById(int id) {
    for (const auto &e : entities_)
      if (e->id == id && !e->removed)
        return e.get();
    return nullptr;
  }

  bool setCargoItem(int id, int slot, const ItemStack &stack) {
    auto *e = gridEntityById(id);
    if (!e || !e->cargo || slot < 0 || slot >= e->cargo->size())
      return false;
    if (e->hasMountStorage() && (slot == 1 || (slot == 0 && !stack.empty() &&
        (!stack.is(Items::SADDLE) || stack.count != 1))))
      return false;
    e->cargo->setItem(slot, stack);
    syncHopperSpace(*e);
    return true;
  }

  GridEntity *addGridEntity(GridEntity entity) {
    auto ptr = std::make_unique<GridEntity>(std::move(entity));
    ptr->id = nextEntityId_++;
    ptr->owner = this;
    ptr->removalPending = &hasRemovedEntities_;
    GridEntity *raw = ptr.get();
    entities_.push_back(std::move(ptr));
    activeEntities_.add(raw->id, raw);
    if (raw->mob && raw->mob->target)
      trackNavigation(*raw);
    // Unconfigured columns already default to Ticking.
    entitySpatial_.addEntity(*raw, entitySectionKey(raw->position));
    syncHopperSpace(*raw, true);
    return raw;
  }

  void synchronizeEntityAfterMove(GridEntity &entity, const Vec3 &) {
    if (entity.removed) {
      detachEntitySpatial(entity);
      return;
    }
    syncHopperSpace(entity);
    sim::syncEntitySection(entitySpatial_, entity, entity.spatialBucket,
                           entity.spatialSectionKey,
                           entitySectionKey(entity.position));
  }

  [[nodiscard]] std::vector<GridEntity *> entitiesIn(const Aabb &box) {
    return sim::entitiesIn(entitySpatial_, box,
                           [](const GridEntity &e) { return !e.removed; });
  }

  template <class Fn>
  void forEachItemEntityInAabb(const Aabb &box, Fn &&fn) {
    sim::visitEntitiesInFlags(
        entitySpatial_, box, static_cast<std::uint8_t>(EntitySectionFlag::Item),
        [&](GridEntity &e) {
          return e.removed || !e.isItemEntity() || e.itemStack.empty() || fn(e);
        });
  }

  bool spawnPrimedTntOnly(Pos pos, int fuse = 80) {
    if (!rules.tntExplodes) {
      return false;
    }
    const Vec3 spawnPos{pos.x + 0.5, static_cast<double>(pos.y), pos.z + 0.5};
    const Vec3 motion = initialTntMotion(random);
    addGridEntity(GridEntity::makePrimedTnt(spawnPos, motion, fuse));
    return true;
  }

  bool primeTntBlock(Pos pos) {
    if (!spawnPrimedTntOnly(pos, 80)) {
      return false;
    }
    setBlock(pos, airState(), 3);
    return true;
  }

  void spawnFallingBlock(Pos pos, const BlockState &s) {
    const FluidState fs = fluidStateOf(s);
    BlockState fallen = s;
    if (waterloggedOf(fallen)) {
      fallen = fallen.with(PropertyKind::Waterlogged, std::uint8_t{0});
    }
    setBlock(pos,
             fs.getType().isEmpty() ? airState()
                                    : fs.getType().createLegacyBlock(fs),
             3);
    addGridEntity(GridEntity::makeFallingBlock(
        {pos.x + 0.5, static_cast<double>(pos.y), pos.z + 0.5},
        std::move(fallen)));
  }

  void explodeGrid(GridEntity *source, Vec3 center, float radius) {
    explodeGridT(*this, source, center, radius);
  }

  GridEntity *spawnItemEntity(Vec3 pos, ItemStack stack, Vec3 vel = {},
                              int pickupDelay = 0) {
    if (stack.empty())
      return nullptr;
    return addGridEntity(
        GridEntity::makeItem(pos, std::move(stack), vel, pickupDelay));
  }

  void spawnItemAt(Vec3 pos, const ItemStack &stack,
                   bool defaultPickupDelay = true) {
    if (!stack.empty())
      spawnItemEntity(pos, stack, initialItemMotion(random),
                      defaultPickupDelay ? 10 : 0);
  }

  void dropItemStackScattered(Pos pos, ItemStack stack) {
    sim::dropItemStackScatteredT<ProjectionWorld>(*this, pos, std::move(stack));
  }

  void markEntityRemoved() noexcept { hasRemovedEntities_ = true; }

  void onEntityInsideBlock(Pos bp, const BlockState &s, GridEntity &entity) {
    if (s.block().isPressurePlate()) {
      redstone_sim::pressurePlateEntityInsideT(*this, bp, s, entity);
    } else if (s.is(Blocks::TRIPWIRE)) {
      redstone_sim::tripWireEntityInsideT(*this, bp, s, entity);
    }
  }

  // BlockCollisionReader. Static shapes live in the registry. Moving pistons
  // use the caller's scratch space since their shape can change within a tick.
  [[nodiscard]] BlockState::Id blockStateIdAt(Pos p) const noexcept {
    return inBounds(p) ? cells_[cellIndex(p)] : airState().id();
  }

  [[nodiscard]] const VoxelShape &collisionShapeAt(
      Pos p, BlockState::Id id, VoxelShape &scratch) const {
    const auto state = BlockState::fromId(id);
    if (state.is(Blocks::MOVING_PISTON)) {
      scratch = movingPistonCollisionShapeT(*this, p);
      return scratch;
    }
    return collisionShape(state);
  }

  [[nodiscard]] bool containsAnyLiquid(const Aabb &box) const {
    for (int y = collisionFloorToInt(box.minY); y < box.maxY; ++y)
      for (int x = collisionFloorToInt(box.minX); x < box.maxX; ++x)
        for (int z = collisionFloorToInt(box.minZ); z < box.maxZ; ++z)
          if (blockStateHasFluid(getBlock({x, y, z}).id()))
            return true;
    return false;
  }

  [[nodiscard]] bool noCollision(const Aabb &box) const {
    return !tuff::hasBlockCollision(*this, box, true);
  }

  [[nodiscard]] std::size_t gridEntityCount() const noexcept {
    return activeEntities_.size();
  }

  [[nodiscard]] const std::vector<std::unique_ptr<GridEntity>> &
  gridEntities() const noexcept {
    return entities_;
  }

  bool removeBlock(Pos p, bool movedByPiston = false) {
    const FluidState fluidState = fluidStateOf(getBlock(p));
    return setBlock(p, fluidState.getType().createLegacyBlock(fluidState),
                    BlockUpdateFlags::kAll |
                        (movedByPiston ? BlockUpdateFlags::kMovedByPiston : 0));
  }

  void updateOrDestroy(Pos p, const BlockState &oldState,
                       const BlockState &newState, int flags, int limit) {
    UpdateOrDestroyHooksAdapter hooks{*this};
    static_assert(UpdateOrDestroyHooks<UpdateOrDestroyHooksAdapter>);
    executeUpdateOrDestroy(hooks, p, oldState, newState, flags, limit);
  }

  void neighborChanged(Pos p, const BlockRef &source) {
    NeighborHooks hooks{*this};
    static_assert(NeighborUpdateHooks<NeighborHooks>);
    neighborUpdater_.simpleNeighborUpdate(hooks, p, source);
  }

  void neighborChanged(const BlockState &state, Pos p, const BlockRef &source,
                       bool movedByPiston = false) {
    NeighborHooks hooks{*this};
    static_assert(NeighborUpdateHooks<NeighborHooks>);
    neighborUpdater_.fullNeighborUpdate(hooks, state, p, source,
                                        movedByPiston);
  }

  void updateNeighborsAt(Pos p, const BlockRef &source,
                         std::optional<Direction> skip = std::nullopt) {
    NeighborHooks hooks{*this};
    static_assert(NeighborUpdateHooks<NeighborHooks>);
    neighborUpdater_.multiNeighborUpdate(hooks, p, source, skip);
  }

  void updateNeighborsAtExceptFromFacing(Pos p, const BlockRef &source,
                                         Direction skip) {
    updateNeighborsAt(p, source, skip);
  }

  void updateNeighbourForOutputSignal(Pos pos, const BlockRef &changedBlock) {
    for (Direction d : {Direction::North, Direction::East, Direction::South,
                        Direction::West}) {
      Pos rp = pos.relative(d);
      if (!isLoaded(rp)) {
        continue;
      }
      BlockState rs = getBlock(rp);
      if (rs.is(Blocks::COMPARATOR)) {
        neighborChanged(rs, rp, changedBlock, false);
      } else if (isRedstoneConductor(rs)) {
        rp = rp.relative(d);
        if (isLoaded(rp)) {
          rs = getBlock(rp);
          if (rs.is(Blocks::COMPARATOR)) {
            neighborChanged(rs, rp, changedBlock, false);
          }
        }
      }
    }
  }

  void shapeUpdate(Pos p, Direction d, Pos neighborPos,
                   const BlockState &neighbor, int flags, int limit) {
    NeighborHooks hooks{*this};
    static_assert(NeighborUpdateHooks<NeighborHooks>);
    neighborUpdater_.shapeUpdate(hooks, p, d, neighborPos, neighbor, flags,
                                 limit);
  }

  void updateNeighbourShapes(Pos p, const BlockState &state, int flags,
                             int limit) {
    NeighborHooks hooks{*this};
    static_assert(NeighborUpdateHooks<NeighborHooks>);
    neighborUpdater_.updateNeighboursShape(hooks, p, state, flags, limit);
  }

  void updateIndirectNeighbourShapes(Pos p, const BlockState &state, int flags,
                                     int limit) {
    behaviours_.updateIndirectNeighbourShapes(*this, p, state, flags, limit,
                                              unavailablePolicy_);
  }

  void neighborShapeChanged(Pos p, Direction d, Pos neighborPos,
                            const BlockState &neighbor, int flags, int limit) {
    shapeUpdate(p, d, neighborPos, neighbor, flags, limit);
  }

  void scheduleTick(Pos p, const BlockRef &block, int delay,
                    int priority = 0) {
    if (!inBounds(p) || block.empty()) {
      return;
    }
    const std::int64_t delay64 = static_cast<std::int64_t>(delay);
    std::int64_t triggerTime = time_;
    if (delay64 > 0) {
      if (time_ > std::numeric_limits<std::int64_t>::max() - delay64) {
        triggerTime = std::numeric_limits<std::int64_t>::max();
      } else {
        triggerTime = time_ + delay64;
      }
    } else if (delay64 < 0) {
      if (time_ < std::numeric_limits<std::int64_t>::min() - delay64) {
        triggerTime = std::numeric_limits<std::int64_t>::min();
      } else {
        triggerTime = time_ + delay64;
      }
    }
    const std::uint64_t key = chunkKeyForPos(p);
    if (!blockTicks_.hasContainer(key)) {
      blockTicks_.addContainer(key);
    }
    blockTicks_.schedule(
        key,
        ScheduledTick{p, block, triggerTime, priority, nextSubTickCount()},
        block.block());
  }

  [[nodiscard]] bool hasScheduledTick(Pos p, const BlockRef &block) const {
    if (!inBounds(p)) {
      return false;
    }
    return blockTicks_.has(chunkKeyForPos(p), p, block.block());
  }

  [[nodiscard]] bool willTickThisTick(Pos p, const BlockRef &block) const {
    return blockTicks_.willTickThisTick(p, block.block());
  }

  [[nodiscard]] std::size_t scheduledTickCount() const {
    return blockTicks_.count();
  }

  [[nodiscard]] std::vector<ScheduledTick> scheduledTicks() const {
    std::vector<ScheduledTick> out;
    out.reserve(blockTicks_.count());
    blockTicks_.containers.forEach(
        [&](std::uint64_t, const ChunkTicksOf<Block> *chunk) {
          if (!chunk) {
            return;
          }
          for (const auto &e : chunk->heap) {
            out.push_back(ScheduledTick{
                unpackTickPos(e.packedPos),
                e.target ? BlockRef{*e.target} : BlockRef{},
                e.trigger,
                e.priority,
                e.order,
            });
          }
        });
    return out;
  }

  bool scheduleFluidTick(Pos p, const FluidRef &fluid, int delay,
                         int priority = 0) {
    if (!inBounds(p) || fluid.empty() || !fluid.fluid()) {
      return false;
    }
    const std::int64_t delay64 = static_cast<std::int64_t>(delay);
    std::int64_t triggerTime = time_;
    if (delay64 > 0) {
      if (time_ > std::numeric_limits<std::int64_t>::max() - delay64) {
        triggerTime = std::numeric_limits<std::int64_t>::max();
      } else {
        triggerTime = time_ + delay64;
      }
    } else if (delay64 < 0) {
      if (time_ < std::numeric_limits<std::int64_t>::min() - delay64) {
        triggerTime = std::numeric_limits<std::int64_t>::min();
      } else {
        triggerTime = time_ + delay64;
      }
    }
    const std::uint64_t key = chunkKeyForPos(p);
    if (!fluidTicks_.hasContainer(key)) {
      fluidTicks_.addContainer(key);
    }
    return fluidTicks_.schedule(
        key,
        ScheduledTick{p, BlockRef{}, triggerTime, priority,
                      nextSubTickCount()},
        fluid.fluid());
  }

  [[nodiscard]] bool hasScheduledFluidTick(Pos p, const FluidRef &fluid) const {
    if (!inBounds(p) || fluid.empty()) {
      return false;
    }
    return fluidTicks_.has(chunkKeyForPos(p), p, fluid.fluid());
  }

  [[nodiscard]] std::size_t fluidTickCount() const {
    return fluidTicks_.count();
  }

  [[nodiscard]] std::vector<std::pair<ScheduledTick, FluidRef>>
  scheduledFluidTicks() const {
    std::vector<std::uint64_t> keys;
    keys.reserve(fluidTicks_.containers.size());
    fluidTicks_.containers.forEach(
        [&](std::uint64_t key, const ChunkTicksOf<Fluid> *) {
          keys.push_back(key);
        });
    std::sort(keys.begin(), keys.end());
    std::vector<std::pair<ScheduledTick, FluidRef>> out;
    out.reserve(fluidTicks_.count());
    for (const auto key : keys) {
      auto ordered = (*fluidTicks_.containers.find(key))->heap;
      std::sort(ordered.begin(), ordered.end(),
                [](const QueuedTick<Fluid> &x, const QueuedTick<Fluid> &y) {
                  return std::tie(x.trigger, x.priority, x.order) <
                         std::tie(y.trigger, y.priority, y.order);
                });
      for (const auto &e : ordered) {
        out.emplace_back(e.toFluidScheduledTick(), FluidRef(*e.target));
      }
    }
    return out;
  }

  void blockEvent(Pos p, const BlockRef &block, int type, int data) {
    if (!inBounds(p) || block.empty()) {
      return;
    }
    blockEvents_.add(BlockEvent{p, block, type, data});
  }

  [[nodiscard]] std::size_t blockEventCount() const noexcept {
    return blockEvents_.size();
  }

  [[nodiscard]] std::vector<BlockEvent> pendingBlockEvents() const {
    return blockEvents_.snapshot();
  }

  void runEvents() {
    blockEvents_.runEvents(
        [this](Pos pos) { return inBounds(pos); },
        [this](const BlockEvent &e) {
          if (traceUpdates) {
            log.push_back({"block_event", e.pos, e.block.str()});
          }
          return sim::dispatchBlockEvent(*this, e, [&](const BlockState &state) {
            return behaviours_.triggerEvent(*this, e.pos, state, e.type, e.data,
                                            unavailablePolicy_);
          });
        },
        [this](const BlockEvent &e) {
          if (blockEventAcceptedObserver) {
            blockEventAcceptedObserver(e);
          }
        });
  }

  void tick() { tickImpl([] {}); }

  // TODO: add more standalone handlers for blocks and fluids. Only the
  // explicitly supplied behaviour runs, once per in-bounds non-air probe.
  template <class Handler>
  void tickWithRandomTicks(sim::SectionRandomTicks &ticks, Handler &&handler) {
    tickImpl([&] { ticks.sample(*this, handler); });
  }

private:
  template <class ChunkPhase> void tickImpl(ChunkPhase chunks) {
    if (ticking_) {
      throw std::logic_error("nested ProjectionWorld::tick");
    }
    if (time_ == std::numeric_limits<std::int64_t>::max()) {
      throw std::overflow_error("ProjectionWorld::tick gameTime overflow");
    }
    if (dayTime_.has_value() &&
        *dayTime_ == std::numeric_limits<std::int64_t>::max()) {
      throw std::overflow_error("ProjectionWorld::tick dayTime overflow");
    }
    ticking_ = true;
    handlingTick_ = true;
    struct TickGuard {
      bool &tickFlag;
      bool &handlingFlag;
      ~TickGuard() noexcept {
        tickFlag = false;
        handlingFlag = false;
      }
    } guard{ticking_, handlingTick_};
    ++time_;
    if (dayTime_.has_value()) {
      ++(*dayTime_);
    }
    auto readyPred = [this](Pos headPos) -> TickReadyStatus {
      return inBounds(headPos) ? TickReadyStatus::Ready
                               : TickReadyStatus::NotLoaded;
    };
    sim::SimulationTickPhases{
        .blocks = [&](int budget) {
          blockTicks_.tick(time_, budget, readyPred,
                           [this](Pos p, const Block *b) { tickBlockAt(p, b); });
        },
        .fluids = [&](int budget) {
          fluidTicks_.tick(time_, budget, readyPred,
                           [this](Pos p, const Fluid *f) { tickFluidAt(p, f); });
        },
        .chunks = chunks,
        .broadcast = [] {},
        .events = [this] { runEvents(); },
        .entitiesReady = [] { return true; },
        .entities = [this] { tickGridEntities(); },
        .blockEntities = [this] { tickGridBlockEntities(); },
    }.run(true, handlingTick_);
  }

public:

  [[nodiscard]] std::int64_t gameTime() const noexcept { return time_; }
  void setGameTime(std::int64_t value) noexcept { time_ = value; }

  [[nodiscard]] int getDirectSignal(Pos p, Direction d) const {
    const BlockState s = getBlock(p);
    return behaviours_.getDirectSignal(*this, p, s, d, unavailablePolicy_);
  }

  [[nodiscard]] int getDirectSignalTo(Pos p) const {
    static constexpr std::array<Direction, 6> kDirectOrder{
        Direction::Down,  Direction::Up,   Direction::North,
        Direction::South, Direction::West, Direction::East};
    int signal = 0;
    for (const Direction d : kDirectOrder) {
      if (const auto adj = relativeNoOverflow(p, d)) {
        signal = std::max(signal, getDirectSignal(*adj, d));
        if (signal >= 15) {
          return signal;
        }
      }
    }
    return signal;
  }

  [[nodiscard]] int getSignal(Pos p, Direction d) const {
    const BlockState s = getBlock(p);
    const int signal = behaviours_.getSignal(*this, p, s, d, unavailablePolicy_);
    return isRedstoneConductor(s) ? std::max(signal, getDirectSignalTo(p))
                                  : signal;
  }

  [[nodiscard]] int getBestNeighborSignal(Pos p) const {
    int best = 0;
    for (const Direction d : kNeighborUpdateOrder) {
      const auto adj = relativeNoOverflow(p, d);
      if (!adj) {
        continue;
      }
      const int signal = getSignal(*adj, d);
      if (signal >= 15) {
        return 15;
      }
      if (signal > best) {
        best = signal;
      }
    }
    return best;
  }

  [[nodiscard]] bool hasSignal(Pos p, Direction d) const {
    return getSignal(p, d) > 0;
  }

  [[nodiscard]] int getControlInputSignal(Pos p, Direction d,
                                          bool diodesOnly) const {
    const BlockState state = getBlock(p);
    if (diodesOnly) {
      return redstone_sim::isDiodeBlock(state) ? getDirectSignal(p, d) : 0;
    }
    if (state.is(Blocks::REDSTONE_BLOCK)) {
      return 15;
    }
    if (state.is(Blocks::REDSTONE_WIRE)) {
      return static_cast<int>(propertyValue(state, PropertyKind::Power));
    }
    return isSignalSource(state) ? getDirectSignal(p, d) : 0;
  }

  [[nodiscard]] bool wireShouldSignal() const noexcept {
    return wireShouldSignal_;
  }
  void setWireShouldSignal(bool value) const noexcept {
    wireShouldSignal_ = value;
  }

  [[nodiscard]] std::deque<redstone_sim::GridTorchToggle> &
  recentTorchToggles() noexcept {
    return recentTorchToggles_;
  }

  [[nodiscard]] int comparatorOutput(Pos p) const noexcept {
    if (auto it = comparatorOutputs_.find(p); it != comparatorOutputs_.end()) {
      return it->second;
    }
    return 0;
  }

  void setComparatorOutput(Pos p, int value) {
    if (!inBounds(p)) {
      return;
    }
    comparatorOutputs_[p] = value;
  }

  [[nodiscard]] int sculkVibrationFrequency(Pos p) const noexcept {
    if (auto it = sculkVibrationFrequencies_.find(p);
        it != sculkVibrationFrequencies_.end()) {
      return it->second;
    }
    return 0;
  }

  void setSculkVibrationFrequency(Pos p, int freq) {
    if (!inBounds(p)) {
      return;
    }
    sculkVibrationFrequencies_[p] = freq;
  }

  void triggerSculkVibration(Pos p, int frequency, int power = 15) {
    if (!inBounds(p)) {
      return;
    }
    const BlockState state = getBlock(p);
    if (!state.is(Blocks::SCULK_SENSOR) &&
        !state.is(Blocks::CALIBRATED_SCULK_SENSOR)) {
      return;
    }
    if (!sculk_sim::sculkSensorCanActivate(state)) {
      return;
    }
    setSculkVibrationFrequency(p, frequency);
    sculk_sim::sculkSensorActivateT(*this, p, state, power, frequency);
  }

  [[nodiscard]] bool hasAnalogOutputSignal(const BlockState &s) const noexcept {
    return behaviours_.hasAnalogOutputSignal(s.block());
  }

  [[nodiscard]] int getAnalogOutputSignal(Pos p, const BlockState &s,
                                          Direction d) {
    return behaviours_.getAnalogOutputSignal(*this, p, s, d,
                                             unavailablePolicy_);
  }

  [[nodiscard]] bool hasNeighborSignal(Pos p) const {
    for (const Direction d : kNeighborUpdateOrder) {
      const auto adj = relativeNoOverflow(p, d);
      if (adj && getSignal(*adj, d) > 0) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] BlockBehaviourTable<ProjectionWorld> &behaviours() noexcept {
    return behaviours_;
  }
  [[nodiscard]] const BlockBehaviourTable<ProjectionWorld> &
  behaviours() const noexcept {
    return behaviours_;
  }
  void finalizeBehaviours() noexcept { behaviours_.finalize(); }

  [[nodiscard]] UnavailableBehaviourPolicy
  unavailablePolicy() const noexcept {
    return unavailablePolicy_;
  }
  void setUnavailablePolicy(UnavailableBehaviourPolicy policy) noexcept {
    unavailablePolicy_ = policy;
  }

  [[nodiscard]] int maxNeighborUpdates() const noexcept {
    return neighborUpdater_.maxUpdates();
  }
  void setMaxNeighborUpdates(int maxUpdates) {
    neighborUpdater_.setMaxUpdates(maxUpdates);
  }

  [[nodiscard]] bool fastLava() const noexcept { return fastLava_; }
  void setFastLava(bool value) noexcept { fastLava_ = value; }

  [[nodiscard]] bool waterEvaporates() const noexcept {
    return waterEvaporates_;
  }
  void setWaterEvaporates(bool value) noexcept { waterEvaporates_ = value; }

  [[nodiscard]] bool isRaining() const noexcept { return raining_; }
  void setRaining(bool value) noexcept { raining_ = value; }

  [[nodiscard]] bool isRainingAt(Pos) const noexcept { return raining_; }

  [[nodiscard]] int skyDarken() const noexcept { return skyDarken_; }
  void setSkyDarken(int value) noexcept { skyDarken_ = value; }

  [[nodiscard]] int blockBrightness(Pos) const noexcept { return 0; }

  [[nodiscard]] int rawBrightness(Pos pos) const noexcept {
    if (defaultRawBrightness_.has_value()) {
      return *defaultRawBrightness_;
    }
    return std::max(blockBrightness(pos), std::max(0, 15 - skyDarken_));
  }
  // Random tick handlers must distinguish missing light from full sunlight.
  [[nodiscard]] std::optional<int> maxLocalRawBrightness(Pos) const noexcept {
    return defaultRawBrightness_;
  }
  void setDefaultRawBrightness(int value) noexcept {
    defaultRawBrightness_ = value;
  }

  [[nodiscard]] int difficultyId() const noexcept { return difficultyId_; }
  void setDifficultyId(int value) noexcept { difficultyId_ = value; }

  [[nodiscard]] bool isHumidBiome(Pos = {}) const noexcept {
    return humidBiome_;
  }
  void setHumidBiome(bool value) noexcept { humidBiome_ = value; }

  [[nodiscard]] std::int64_t dayTime() const noexcept {
    return dayTime_.value_or(time_);
  }
  void setDayTime(std::int64_t value) noexcept { dayTime_ = value; }
  void clearDayTimeOverride() noexcept { dayTime_.reset(); }

  struct Rules {
    bool tntExplodes = true;
    bool blockDrops = true;
    bool doFireTick = true;
    bool waterSourceConversion = true;
    bool lavaSourceConversion = false;
    bool entityDrops = true;
  } rules;
  GridRandom random;
  bool mobGriefing = true;

  // Optional legacy farm controllers. A passive mob still travels, unlike
  // an entity explicitly tagged NoAI.
  bool simulateMobBehaviors = false;

  // Passive mobs need no path invalidation on block changes.
  void trackNavigation(GridEntity &e) {
    if (e.owner == this &&
        std::find(navigatingMobs_.begin(), navigatingMobs_.end(), &e) ==
            navigatingMobs_.end())
      navigatingMobs_.push_back(&e);
  }

  void tickProjectionMob(GridEntity &e) {
    auto &mob = *e.mob;
    const auto depths = e.updateFluidInteraction(*this);
    sim::living::trimMotion(e.deltaMovement, false);
    if (!mob.noAi && !e.getVehicle()) {
      if (simulateMobBehaviors && mob.kind == GridMobKind::Villager)
        ProjectionGolem::tick(*this, e);
      if (simulateMobBehaviors || mob.target)
        ProjectionNavigation::tick(*this, e);
      e.travelMob(*this, depths);
      if (e.horizontalCollision && mob.target && !mob.egg)
        mob.delayed = true;
    }
    e.applyEffectsFromBlocks(*this);
    e.firstTick = false;
  }
  std::optional<Direction> pistonNoClip;
  std::function<void(const BlockEvent &)> blockEventAcceptedObserver;
  bool traceUpdates = false;
  std::vector<GridTraceEntry> log;

private:
  static bool isSupportsVegetationBlock(const BlockState &s) noexcept {
    return s.is(Blocks::COARSE_DIRT) || s.is(Blocks::DIRT) ||
           s.is(Blocks::FARMLAND) || s.is(Blocks::GRASS_BLOCK) ||
           s.is(Blocks::MOSS_BLOCK) || s.is(Blocks::MUD) ||
           s.is(Blocks::MUDDY_MANGROVE_ROOTS) || s.is(Blocks::MYCELIUM) ||
           s.is(Blocks::PALE_MOSS_BLOCK) || s.is(Blocks::PODZOL) ||
           s.is(Blocks::ROOTED_DIRT);
  }

  static bool isTerracottaBlock(const BlockState &s) noexcept {
    return s.is(Blocks::TERRACOTTA) || s.is(Blocks::WHITE_TERRACOTTA) ||
           s.is(Blocks::ORANGE_TERRACOTTA) ||
           s.is(Blocks::MAGENTA_TERRACOTTA) ||
           s.is(Blocks::LIGHT_BLUE_TERRACOTTA) ||
           s.is(Blocks::YELLOW_TERRACOTTA) || s.is(Blocks::LIME_TERRACOTTA) ||
           s.is(Blocks::PINK_TERRACOTTA) || s.is(Blocks::GRAY_TERRACOTTA) ||
           s.is(Blocks::LIGHT_GRAY_TERRACOTTA) ||
           s.is(Blocks::CYAN_TERRACOTTA) || s.is(Blocks::PURPLE_TERRACOTTA) ||
           s.is(Blocks::BLUE_TERRACOTTA) || s.is(Blocks::BROWN_TERRACOTTA) ||
           s.is(Blocks::GREEN_TERRACOTTA) || s.is(Blocks::RED_TERRACOTTA) ||
           s.is(Blocks::BLACK_TERRACOTTA);
  }

  static bool isLogOrStemBlock(const BlockState &s) noexcept {
    return s.is(Blocks::ACACIA_LOG) || s.is(Blocks::ACACIA_WOOD) ||
           s.is(Blocks::STRIPPED_ACACIA_LOG) ||
           s.is(Blocks::STRIPPED_ACACIA_WOOD) ||
           s.is(Blocks::BIRCH_LOG) || s.is(Blocks::BIRCH_WOOD) ||
           s.is(Blocks::STRIPPED_BIRCH_LOG) ||
           s.is(Blocks::STRIPPED_BIRCH_WOOD) ||
           s.is(Blocks::CHERRY_LOG) || s.is(Blocks::CHERRY_WOOD) ||
           s.is(Blocks::STRIPPED_CHERRY_LOG) ||
           s.is(Blocks::STRIPPED_CHERRY_WOOD) ||
           s.is(Blocks::CRIMSON_STEM) || s.is(Blocks::CRIMSON_HYPHAE) ||
           s.is(Blocks::STRIPPED_CRIMSON_STEM) ||
           s.is(Blocks::STRIPPED_CRIMSON_HYPHAE) ||
           s.is(Blocks::DARK_OAK_LOG) || s.is(Blocks::DARK_OAK_WOOD) ||
           s.is(Blocks::STRIPPED_DARK_OAK_LOG) ||
           s.is(Blocks::STRIPPED_DARK_OAK_WOOD) ||
           s.is(Blocks::JUNGLE_LOG) || s.is(Blocks::JUNGLE_WOOD) ||
           s.is(Blocks::STRIPPED_JUNGLE_LOG) ||
           s.is(Blocks::STRIPPED_JUNGLE_WOOD) ||
           s.is(Blocks::MANGROVE_LOG) || s.is(Blocks::MANGROVE_WOOD) ||
           s.is(Blocks::STRIPPED_MANGROVE_LOG) ||
           s.is(Blocks::STRIPPED_MANGROVE_WOOD) ||
           s.is(Blocks::OAK_LOG) || s.is(Blocks::OAK_WOOD) ||
           s.is(Blocks::STRIPPED_OAK_LOG) || s.is(Blocks::STRIPPED_OAK_WOOD) ||
           s.is(Blocks::PALE_OAK_LOG) || s.is(Blocks::PALE_OAK_WOOD) ||
           s.is(Blocks::STRIPPED_PALE_OAK_LOG) ||
           s.is(Blocks::STRIPPED_PALE_OAK_WOOD) ||
           s.is(Blocks::SPRUCE_LOG) || s.is(Blocks::SPRUCE_WOOD) ||
           s.is(Blocks::STRIPPED_SPRUCE_LOG) ||
           s.is(Blocks::STRIPPED_SPRUCE_WOOD) ||
           s.is(Blocks::WARPED_STEM) || s.is(Blocks::WARPED_HYPHAE) ||
           s.is(Blocks::STRIPPED_WARPED_STEM) ||
           s.is(Blocks::STRIPPED_WARPED_HYPHAE);
  }

  struct MutationHooks {
    ProjectionWorld &world;
    mutable BlockState previous{};

    std::optional<BlockState> writeBlockState(Pos pos,
                                              const BlockState &state) const {
      if (!world.inBounds(pos)) {
        return std::nullopt;
      }
      const std::size_t idx = world.cellIndex(pos);
      const BlockState old = BlockState::fromId(world.cells_[idx]);
      if (world.unavailablePolicy_ == UnavailableBehaviourPolicy::Throw) {
        world.behaviours_.requireSupported(state.block());
        if (old != state && !old.isAir()) {
          world.behaviours_.requireSupported(old.block());
        }
      }
      if (old == state) {
        return std::nullopt;
      }
      previous = old;
      const bool retain =
          old.sameBlock(state) &&
          old.getView("facing") == state.getView("facing") &&
          old.getView("orientation") == state.getView("orientation") &&
          (state.is(Blocks::CRAFTER) || state.is(Blocks::DISPENSER) ||
           state.is(Blocks::DROPPER));
      if (!retain)
        world.notifyHoppers(pos);
      if (state.is(Blocks::COMPARATOR) && !old.sameBlock(state))
        world.wakeChestHoppersNearComparator(pos);
      world.setCell(idx, state.id());
      return old;
    }

    BlockState getBlock(Pos pos) const { return world.getBlock(pos); }

    void onBlockReplaced(Pos pos, const BlockState &old,
                         const BlockState &state, int flags) const {
      if (!old.sameBlock(state) && old.is(Blocks::COMPARATOR)) {
        world.comparatorOutputs_.erase(pos);
      }
      if (!old.sameBlock(state) &&
          (old.is(Blocks::SCULK_SENSOR) ||
           old.is(Blocks::CALIBRATED_SCULK_SENSOR))) {
        world.sculkVibrationFrequencies_.erase(pos);
      }
      const bool keepContainer =
          old.sameBlock(state) ||
          (sim::isCopperChestBlockState(old) &&
           sim::isCopperChestBlockState(state));
      if (!keepContainer) {
        if (auto c = world.containerSharedAt(pos)) {
          const bool dropItems =
              !(flags & BlockUpdateFlags::kSkipBlockEntitySideEffects);
          const bool wasTrapped =
              (c->inv.kind == sim::ContainerKind::TrappedChest);
          if (dropItems && c->inv.kind != sim::ContainerKind::ShulkerBox) {
            sim::dropContainerContentsT<ProjectionWorld>(world, pos, c->inv);
          }
          world.removeContainer(pos);
          if (wasTrapped) {
            world.updateNeighborsAt(pos, Blocks::TRAPPED_CHEST);
            world.updateNeighborsAt(pos.relative(Direction::Down),
                                    Blocks::TRAPPED_CHEST);
          }
        }
      }
      if (!old.sameBlock(state) && old.is(Blocks::MOVING_PISTON)) {
        auto be = world.pistonEntityAt(pos);
        if (be) {
          world.removePistonEntity(pos);
          const bool runSideEffects =
              !(flags & BlockUpdateFlags::kSkipBlockEntitySideEffects);
          if (runSideEffects && be->progressO < 1.0f) {
            be->progress = be->progressO = 1.0f;
            if (world.getBlock(pos).is(Blocks::MOVING_PISTON)) {
              const BlockState s =
                  be->source
                      ? airState()
                      : world.updateFromNeighbourShapes(pos, be->movedState);
              world.setBlock(pos, s, 3);
              world.neighborChanged(pos, s.block());
            }
          }
          be->removed = true;
        }
      }
    }

    void affectNeighborsAfterRemoval(Pos pos, const BlockState &old,
                                     bool movedByPiston) const {
      world.behaviours_.affectNeighborsAfterRemoval(
          world, pos, old, movedByPiston, world.unavailablePolicy_);
    }

    void onBlockWriteCommitted(Pos, const BlockState &, const BlockState &,
                               int) const {}

    void onPlace(Pos pos, const BlockState &state, const BlockState &old,
                 bool movedByPiston) const {
      world.behaviours_.onPlace(world, pos, state, old, movedByPiston,
                                world.unavailablePolicy_);
    }

    void onPostPlace(Pos pos, const BlockState &, const BlockState &state,
                     int) const {
      const sim::ContainerKind kind = sim::containerKindFromBlockState(state);
      if (kind != sim::ContainerKind::Unknown) {
        auto *existing = world.containerAt(pos);
        if (!existing || existing->inv.kind != kind) {
          world.ensureContainer(pos, kind);
        }
      }
    }

    void notifyBlockChanged(Pos pos, const BlockState &state, int) const {
      if (world.navigatingMobs_.empty() ||
          collisionShape(previous) == collisionShape(state))
        return;
      for (auto *e : world.navigatingMobs_)
        if (!e->removed && !e->mob->noAi && e->mob->target)
          ProjectionNavigation::changed(world, *e, pos);
    }

    void updateNeighborsAt(Pos pos, const Block &block) const {
      world.updateNeighborsAt(pos, BlockRef(block));
    }

    [[nodiscard]] bool hasAnalogOutputSignal(const BlockState &s) const noexcept {
      return world.hasAnalogOutputSignal(s);
    }

    void updateNeighbourForOutputSignal(Pos pos, const Block &block) const {
      world.updateNeighbourForOutputSignal(pos, BlockRef(block));
    }

    void updateIndirectNeighbourShapes(Pos pos, const BlockState &state,
                                       int flags, int limit) const {
      world.updateIndirectNeighbourShapes(pos, state, flags, limit);
    }

    void updateNeighbourShapes(Pos pos, const BlockState &state, int flags,
                               int limit) const {
      world.updateNeighbourShapes(pos, state, flags, limit);
    }
  };

  struct UpdateOrDestroyHooksAdapter {
    ProjectionWorld &world;

    BlockState getBlock(Pos pos) const { return world.getBlock(pos); }

    void destroyBlockFromShape(Pos pos, const BlockState &current, int,
                               int limit) const {
      const FluidState fluidState = fluidStateOf(current);
      world.setBlock(pos, fluidState.getType().createLegacyBlock(fluidState),
                     BlockUpdateFlags::kAll, limit);
    }

    void setBlock(Pos pos, const BlockState &state, int flags,
                  int limit) const {
      world.setBlock(pos, state, flags, limit);
    }
  };

  struct NeighborHooks {
    ProjectionWorld &world;

    void executeSimpleNeighbor(Pos pos, const BlockRef &source) const {
      world.executeNeighbor(pos, world.getBlock(pos), source, false);
    }

    void executeFullNeighbor(Pos pos, const BlockState &capturedState,
                             const BlockRef &source, bool movedByPiston) const {
      world.executeNeighbor(pos, capturedState, source, movedByPiston);
    }

    void executeShapeUpdate(Pos pos, Direction direction, Pos neighborPos,
                            const BlockState &neighborState, int flags,
                            int limit) const {
      const BlockState state = world.getBlock(pos);
      if (world.traceUpdates) {
        world.log.push_back({"shape", pos, directionName(direction)});
      }
      const BlockState next = world.updateShapeState(
          pos, state, direction, neighborPos, neighborState);
      world.updateOrDestroy(pos, state, next, flags, limit);
    }

    void onUpdateLimitExceeded(Pos pos) const {
      world.log.push_back({"neighbor_update_limit", pos, ""});
    }
  };

  [[nodiscard]] static std::optional<Pos>
  relativeNoOverflow(Pos p, Direction d) noexcept {
    std::int64_t nx = p.x;
    std::int64_t ny = p.y;
    std::int64_t nz = p.z;
    switch (d) {
    case Direction::Down:
      --ny;
      break;
    case Direction::Up:
      ++ny;
      break;
    case Direction::North:
      --nz;
      break;
    case Direction::South:
      ++nz;
      break;
    case Direction::West:
      --nx;
      break;
    case Direction::East:
      ++nx;
      break;
    }
    constexpr std::int64_t kMin = std::numeric_limits<int>::min();
    constexpr std::int64_t kMax = std::numeric_limits<int>::max();
    if (nx < kMin || nx > kMax || ny < kMin || ny > kMax || nz < kMin ||
        nz > kMax) {
      return std::nullopt;
    }
    return Pos{static_cast<int>(nx), static_cast<int>(ny),
               static_cast<int>(nz)};
  }

  void setCell(std::size_t index, BlockState::Id state) {
    if constexpr (dynamic)
      cells_.set(index, state);
    else
      cells_[index] = state;
  }

  [[nodiscard]] std::size_t cellIndex(Pos p) const noexcept {
    const std::size_t lx = static_cast<std::size_t>(
        static_cast<std::int64_t>(p.x) - static_cast<std::int64_t>(originX_));
    const std::size_t ly = static_cast<std::size_t>(
        static_cast<std::int64_t>(p.y) - static_cast<std::int64_t>(minY_));
    const std::size_t lz = static_cast<std::size_t>(
        static_cast<std::int64_t>(p.z) - static_cast<std::int64_t>(originZ_));
    if constexpr (tiled) {
      const std::size_t chunksZ = sizeZ() >> 4u;
      const std::size_t cx = lx >> 4u;
      const std::size_t cz = lz >> 4u;
      const std::size_t sy = ly >> 4u;
      const std::size_t tile = (cx * chunksZ + cz) * sectionsY_ + sy;
      return (tile << 12u) | ((ly & 15u) << 8u) | ((lz & 15u) << 4u) |
             (lx & 15u);
    } else {
      return (ly * sizeZ() + lz) * sizeX() + lx;
    }
  }

  std::int64_t nextSubTickCount() noexcept {
    const std::int64_t value = nextSubTick_;
    nextSubTick_ = tuff::nextSubTick(nextSubTick_);
    return value;
  }

  void executeNeighbor(Pos p, const BlockState &state, const BlockRef &source,
                       bool movedByPiston) {
    if (traceUpdates) {
      log.push_back({"neighbor", p, source.str()});
    }
    if (state.isAir()) {
      return;
    }
    behaviours_.neighborChanged(*this, p, state, source, movedByPiston,
                                unavailablePolicy_);
  }

  BlockState updateShapeState(Pos p, const BlockState &state,
                              Direction direction, Pos neighborPos,
                              const BlockState &neighbor) {
    if (state.isAir()) {
      return state;
    }
    if (state.block().isWaterloggedHost() && waterloggedOf(state)) {
      scheduleFluidTick(p, FluidRef(Fluids::water()),
                        Fluids::water().tickDelay());
    }
    return behaviours_.updateShape(*this, p, state, direction, neighborPos,
                                   neighbor, unavailablePolicy_);
  }

  void tickFluidAt(Pos pos, const Fluid *expected) {
    sim::dispatchFluidTick(
        *this, pos, expected,
        [&](bool match) {
          if (traceUpdates)
            log.push_back({match ? "fluid_tick" : "fluid_tick_skipped", pos,
                           expected->name()});
        },
        [&](const BlockState &state, const FluidState &fluid) {
          fluid_sim::fluidTickT(*this, pos, state, fluid);
        });
  }

  void tickBlockAt(Pos pos, const Block *expected) {
    if (traceUpdates) {
      log.push_back({"scheduled_tick", pos,
                     expected ? expected->name() : std::string{}});
    }
    sim::dispatchBlockTick(*this, pos, expected, [&](const BlockState &state) {
      behaviours_.tick(*this, pos, state, unavailablePolicy_);
    });
  }

  void detachEntitySpatial(GridEntity &entity) noexcept {
    if (entity.spatialBucket != nullptr) {
      entitySpatial_.removeFromBucket(entity, entity.spatialSectionKey,
                                      entity.spatialBucket);
    }
  }

  struct EntityPass {
    ProjectionWorld &world;
    void onPassBegin() {}
    void onPassEnd() noexcept {}
    void onPassSweep() {}
    bool isRemoved(const GridEntity &e) {
      if (e.removed)
        world.markEntityRemoved();
      return e.removed;
    }
    bool isFrozen(const GridEntity &) { return false; }
    bool canCheckDespawn(const GridEntity &) { return true; }
    void checkDespawn(GridEntity &) {}
    bool canTickEntity(const GridEntity &) { return true; }
    bool shouldSkipBecauseRiding(GridEntity &e) {
      if (auto *parent = e.getVehicle()) {
        if (!parent->removed && parent->hasPassenger(e))
          return true;
        e.stopRiding();
      }
      return false;
    }
    Vec3 capturePreTickState(const GridEntity &e) { return e.position; }
    void prepareTick(GridEntity &e) { e.tickRiding(); }
    void tickEntity(GridEntity &e) { e.tick(world); }
    void syncEntityData(GridEntity &) {}
    int entityId(const GridEntity &e) { return e.id; }
    bool isExemptFromTickListGate(const GridEntity &) { return false; }
    bool isRidingVehicle(const GridEntity &e, const GridEntity &parent) {
      return e.getVehicle() == &parent;
    }
    void stopRiding(GridEntity &e) { e.stopRiding(); }
    void rideTickEntity(GridEntity &e) {
      sim::rideTick(e, [&] { e.tick(world); });
    }
    template <class Visit>
    void forEachPassenger(GridEntity &parent, Visit visit) {
      if (parent.isVehicle())
        for (auto *child : parent.getPassengers())
          visit(*child);
    }
    void afterRootTick(GridEntity &e, const Vec3 &before) {
      world.synchronizeEntityAfterMove(e, before);
    }
    void afterPassengerTick(GridEntity &e, const Vec3 &before) {
      world.synchronizeEntityAfterMove(e, before);
    }
  };

  void tickGridEntities() {
    runEntityTickPass(activeEntities_, EntityPass{*this});
    if (!hasRemovedEntities_)
      return;
    // An item can discard itself during its vehicle's tick or in a block
    // entity callback. Detach both link directions before freeing any body.
    for (const auto &ptr : entities_) {
      if (ptr->removed) {
        ptr->unRide();
        activeEntities_.remove(ptr->id);
        if (ptr->hasTransferableCargo() || ptr->isItemEntity())
          notifyHopperSpace(ptr->lastTrackedBox, ptr->cargo.has_value());
        detachEntitySpatial(*ptr);
      }
    }
    std::erase_if(navigatingMobs_, [](const auto *e) { return e->removed; });
    std::erase_if(entities_, [](const auto &e) { return e->removed; });
    hasRemovedEntities_ = false;
  }

  void tickGridBlockEntities() {
    auto &tickers = blockEntityTickers_;
    if (tickers.unifiedBlockEntityTickers.empty() &&
        tickers.pendingUnifiedBlockEntityTickers.empty()) {
      return;
    }
    mergePendingPistonTickers();
    mergePendingHopperTickers();
    mergePendingCrafterTickers();
    mergePendingFurnaceTickers();
    auto dispatch = [&](const GridUnifiedBlockEntityTicker &entry) {
      switch (entry.kind) {
      case GridBlockEntityTickerKind::Piston:
        if (entry.piston && !entry.piston->removed)
          piston_core::pistonTickSingleSlotT(*this, *entry.piston);
        break;
      case GridBlockEntityTickerKind::Hopper:
        if (entry.hopper && !entry.hopper->removed) {
          const Pos pos = entry.hopper->pos;
          if (inBounds(pos)) {
            const BlockState state = getBlock(pos);
            if (state.is(Blocks::HOPPER)) {
              if (auto hopper = containerSharedAt(pos);
                  hopper && hopper->inv.kind == sim::ContainerKind::Hopper) {
                if (hopper->sleeping && !hopper->isOnCooldown()) {
                  // Slot order matters when another hopper inserts later in
                  // this tick.
                  hopper->tickedGameTime = time_;
                  break;
                }
                hopper->retryTransfer = false;
                const auto result = sim::hopperPushItemsTickT(*this, pos, state,
                                                              *hopper, time_);
                if (result != sim::HopperTickStatus::OnCooldown)
                  ++hopper->transferAttempts;
                if (result == sim::HopperTickStatus::NoOp && !hopper->removed &&
                    !hopper->retryTransfer && containerAt(pos) == hopper.get() &&
                    getBlock(pos) == state && !hopper->isOnCooldown())
                  putHopperToSleep(*hopper);
              }
            }
          }
        }
        break;
      case GridBlockEntityTickerKind::Crafter:
        if (entry.crafter && !entry.crafter->removed) {
          const Pos pos = entry.crafter->pos;
          if (inBounds(pos)) {
            const BlockState state = getBlock(pos);
            if (state.is(Blocks::CRAFTER)) {
              if (auto crafter = containerSharedAt(pos);
                  crafter && crafter->inv.kind == sim::ContainerKind::Crafter) {
                sim::crafterServerTickT(*this, pos, state, *crafter);
              }
            }
          }
        }
        break;
      case GridBlockEntityTickerKind::Furnace:
        if (entry.furnace && !entry.furnace->removed) {
          const Pos pos = entry.furnace->pos;
          if (inBounds(pos)) {
            const BlockState state = getBlock(pos);
            const sim::ContainerKind expected =
                sim::containerKindFromBlockState(state);
            if (sim::isFurnaceContainerKind(expected)) {
              if (auto furnace = containerSharedAt(pos);
                  furnace && furnace->inv.kind == expected) {
                sim::furnaceServerTickT(*this, pos, state, *furnace);
              }
            }
          }
        }
        break;
      }
    };
    sim::tickBlockEntityPass(tickers, dispatch, [] {},
                             tickers.tickingPistonBlockEntities,
                             tickers.tickingHopperBlockEntities,
                             tickers.tickingCrafterBlockEntities,
                             tickers.tickingFurnaceBlockEntities);
    sweepUnifiedTickers();
  }

  template <typename SlotT, typename MakeEntryFn>
  void registerPosTicker(Pos p, PosMap<SlotT *> &slotMap,
                         std::vector<std::unique_ptr<SlotT>> &list,
                         std::vector<std::unique_ptr<SlotT>> &pendingList,
                         bool tickingKind, MakeEntryFn &&makeEntry) {
    if (auto sit = slotMap.find(p); sit != slotMap.end()) {
      sit->second->removed = false;
      return;
    }
    auto slot = std::make_unique<SlotT>();
    slot->pos = p;
    SlotT *raw = slot.get();
    slotMap[p] = raw;
    const bool defer =
        tickingKind || blockEntityTickers_.tickingUnifiedBlockEntities;
    (defer ? pendingList : list).push_back(std::move(slot));
    blockEntityTickers_.enqueueUnifiedTicker(makeEntry(raw));
  }

  template <typename SlotT>
  void unregisterPosTicker(Pos p, PosMap<SlotT *> &slotMap) noexcept {
    if (auto sit = slotMap.find(p); sit != slotMap.end()) {
      sit->second->removed = true;
      slotMap.erase(sit);
      blockEntityTickers_.hasDeadBlockEntityTickers = true;
    }
  }

  int minY_ = -64;
  int maxY_ = 320;
  int originX_ = 0;
  int originZ_ = 0;
  std::size_t height_ = 0;
  std::size_t sectionsY_ = 0;
  std::int64_t time_ = 0;
  std::int64_t nextSubTick_ = 0;
  bool ticking_ = false;
  bool handlingTick_ = false;
  UnavailableBehaviourPolicy unavailablePolicy_ =
      UnavailableBehaviourPolicy::Throw;
  std::conditional_t<dynamic, detail::LitematicChunks,
                     std::vector<BlockState::Id>> cells_;
  BlockBehaviourTable<ProjectionWorld> behaviours_;
  BlockTickQueue blockTicks_;
  TickQueueOf<Fluid> fluidTicks_;
  BlockEventQueue blockEvents_;
  CollectingNeighborUpdater neighborUpdater_;
  bool fastLava_ = false;
  bool waterEvaporates_ = false;
  bool raining_ = false;
  int skyDarken_ = 0;
  std::optional<int> defaultRawBrightness_;
  int difficultyId_ = 1;
  bool humidBiome_ = false;
  std::optional<std::int64_t> dayTime_;
  mutable bool wireShouldSignal_ = true;
  std::deque<redstone_sim::GridTorchToggle> recentTorchToggles_;
  PosMap<int> comparatorOutputs_;
  PosMap<int> sculkVibrationFrequencies_;
  PosMap<std::vector<Pos>> hopperListeners_;
  PosMap<std::shared_ptr<GridContainerBlockEntity>> containers_;
#ifdef TUFF_PROJECTION_RECIPES
  CraftingMatcher craftingMatcher_ = sim::matchProjectionCrafting;
  SmeltingMatcher smeltingMatcher_ = sim::matchProjectionSmelting;
#else
  CraftingMatcher craftingMatcher_;
  SmeltingMatcher smeltingMatcher_;
#endif
  PosMap<std::shared_ptr<GridPistonEntity>> pistonEntities_;
  GridBlockEntityTickerManager blockEntityTickers_;
  int nextEntityId_ = 1;
  std::vector<GridEntity *> navigatingMobs_;
  bool hasRemovedEntities_ = false;
  std::vector<std::unique_ptr<GridEntity>> entities_;
  EntityTickListOf<GridEntity> activeEntities_;
  GridEntitySpatialStorage entitySpatial_;
};

using GridResolvedContainerView = sim::InventoryView<GridContainerBlockEntity>;

namespace sim {

template <std::size_t SizeX, std::size_t SizeZ>
struct ContainerWorldTraits<ProjectionWorld<SizeX, SizeZ>>
    : InventoryTransferTraits<ProjectionWorld<SizeX, SizeZ>, GridContainerBlockEntity> {
  using W = ProjectionWorld<SizeX, SizeZ>;
  using HopperHandle = GridContainerBlockEntity;
  using ResolvedView = GridResolvedContainerView;

  static void ensureContainer(W &world, Pos pos, const BlockState &state) {
    const ContainerKind kind = containerKindFromBlockState(state);
    if (kind != ContainerKind::Unknown) {
      auto &be = world.ensureContainer(pos, kind);
      if (kind == ContainerKind::Hopper) {
        be.hopperFacing = directionFromString(state.getView("facing", "down"));
      }
    }
  }

  static bool doesNotBlockHoppers(const W &world,
                                  const BlockState &aboveState) noexcept {
    return world.hasTag(aboveState, BlockTag::DoesNotBlockHoppers);
  }

  static void wakeHopper(W &world, Pos p) { world.wakeHopper(p); }
  static void onFailedChestPull(W &world, HopperHandle &hopper,
                                const ResolvedView &src) {
    const auto observed = [&](const auto &half) {
      return half && !half->inv.isEmpty() &&
             hopper_detail::hasNearbyComparator(world, half->pos);
    };
    if (observed(src.first) || observed(src.second))
      hopper.retryTransfer = true;
  }
  static void wakeHopperHandle(W &, HopperHandle &h) { h.sleeping = false; }
  static void onHopperPoweredChanged(W &world, Pos p, bool) {
    world.wakeHopper(p);
  }
  static void setHopperCooldown(W &, HopperHandle &h, int time) {
    h.sleeping = false;
    h.transferCooldown = time;
  }

  static bool tryEjectIntoExtraTargets(W &world, Pos pos, HopperHandle &h,
                                       Pos target, Direction side) {
    auto *cart = world.pickCart(target, &h);
    if (!cart)
      return false;
    for (int i = 0; i < h.inv.size(); ++i) {
      ItemStack one = h.inv.getItem(i);
      if (one.empty())
        continue;
      one.count = 1;
      if (!insertFromFace(*cart->cargo, one, side).empty())
        continue;
      h.inv.removeItem(i, 1);
      world.syncHopperSpace(*cart);
      world.setContainerChanged(pos);
      return true;
    }
    return false;
  }
  static std::optional<bool> trySuckFromExtraTargets(W &world, HopperHandle &h,
                                                     Pos above) {
    auto *cart = world.pickCart(above, &h);
    if (!cart)
      return std::nullopt;
    for (int i = 0; i < cart->cargo->size(); ++i) {
      ItemStack one = cart->cargo->getItem(i);
      if (one.empty())
        continue;
      one.count = 1;
      if (!insertFromFace(h.inv, one, Direction::Up).empty())
        continue;
      cart->cargo->removeItem(i, 1);
      world.syncHopperSpace(*cart);
      world.setContainerChanged(h.pos);
      return true;
    }
    return false;
  }
  template <typename Fn>
  static void forEachItemEntityInAabb(W &world, const Aabb &box, Fn &&fn) {
    world.forEachItemEntityInAabb(box, std::forward<Fn>(fn));
  }
  static GridEntity *asItemEntity(GridEntity &e) noexcept {
    return e.isItemEntity() ? &e : nullptr;
  }
  static bool isItemEntityRemoved(const GridEntity &e) noexcept {
    return e.isRemoved();
  }
  static const ItemStack &itemEntityStack(const GridEntity &e) noexcept {
    return e.itemStack;
  }
  static void updateItemEntityStack(W &world, GridEntity &e,
                                    ItemStack nextStack, bool discardIfEmpty) {
    e.itemStack = std::move(nextStack);
    if (discardIfEmpty && e.itemStack.empty()) {
      e.discard();
      world.markEntityRemoved();
    }
  }

  // -------------------------------------------------------------------------
  // DispenserCore Traits
  // -------------------------------------------------------------------------
  using DispenserHandle = GridContainerBlockEntity;

  static std::shared_ptr<DispenserHandle> dispenserAt(W &world,
                                                      Pos pos) noexcept {
    auto c = world.containerSharedAt(pos);
    if (!c)
      return nullptr;
    return (c->inv.kind == ContainerKind::Dispenser ||
            c->inv.kind == ContainerKind::Dropper)
               ? std::move(c)
               : nullptr;
  }
  static int dispenserSize(const DispenserHandle &d) noexcept {
    return d.inv.size();
  }
  static const ItemStack &dispenserGetItem(const DispenserHandle &d,
                                           int slot) noexcept {
    return d.inv.getItem(slot);
  }
  static void dispenserSetItem(DispenserHandle &d, int slot,
                               const ItemStack &stack) {
    d.inv.setItem(slot, stack);
  }
  static int dispenserMaxStackSize(const DispenserHandle &d,
                                   const ItemStack &stack) noexcept {
    return d.inv.maxStackSize(stack);
  }
  static void setDispenserChanged(W &world, DispenserHandle &d) {
    world.setContainerChanged(d.pos);
  }
  static void unpackDispenserLoot(W &, DispenserHandle &) noexcept {}

  static int randomNextInt(W &world, int bound) {
    return world.random.nextInt(bound);
  }
  static double randomNextDouble(W &world) noexcept {
    return world.random.nextDouble();
  }
  static double randomNextGaussian(W &world) noexcept {
    return world.random.nextGaussian();
  }

  static bool tntExplodes(const W &world) noexcept {
    return world.rules.tntExplodes;
  }
  static bool waterEvaporates(const W &world) noexcept {
    return world.waterEvaporates();
  }
  static bool isBlockReplaceable(const W &, const BlockState &state) noexcept {
    return state.block().metadata().replaceable;
  }
  static bool faceSturdy(W &world, Pos pos, const BlockState &state,
                         Direction dir) {
    return tuff::faceSturdyT(world, pos, state, dir, SupportType::Full);
  }
  static bool hasTag(const W &world, const BlockState &state,
                     BlockTag tag) noexcept {
    return world.hasTag(state, tag);
  }

  static bool isBlockPlacementObstructedByEntity(W &world, Pos target) {
    const Aabb box{static_cast<double>(target.x),
                   static_cast<double>(target.y),
                   static_cast<double>(target.z),
                   target.x + 1.0,
                   target.y + 1.0,
                   target.z + 1.0};
    for (const GridEntity *e : world.entitiesIn(box)) {
      if (!e || e->isRemoved() || e->isItemEntity())
        continue;
      if (box.intersects(e->boundingBox()))
        return true;
    }
    return false;
  }

  static void emitDispenseEvents(W &, Pos, Direction, int) noexcept {}
  static void logDispense(W &world, Pos pos, std::string_view kind,
                          std::string_view detail) {
    if (world.traceUpdates)
      world.log.push_back({std::string(kind), pos, std::string(detail)});
  }

  static void spawnDispensedItem(W &world, Pos, Vec3 spawnPos, ItemStack stack,
                                 Vec3 motion) {
    world.spawnItemEntity(spawnPos, std::move(stack), motion, 0);
  }
  static void spawnDispensedTnt(W &world, Pos target) {
    world.spawnPrimedTntOnly(target, 80);
  }
  static bool spawnDispensedMinecart(W &world, Vec3 cartPos, const Item &item,
                                     const ItemStack &stack) {
    GridCartKind kind;
    if (&item == &Items::MINECART)
      kind = GridCartKind::Rideable;
    else if (&item == &Items::CHEST_MINECART)
      kind = GridCartKind::Chest;
    else if (&item == &Items::HOPPER_MINECART)
      kind = GridCartKind::Hopper;
    else if (&item == &Items::FURNACE_MINECART)
      kind = GridCartKind::Furnace;
    else if (&item == &Items::TNT_MINECART)
      kind = GridCartKind::Tnt;
    else if (&item == &Items::COMMAND_BLOCK_MINECART) kind = GridCartKind::CommandBlock;
    else return false;
    auto cart = GridEntity::makeMinecart(cartPos, kind);
    if (cart.cargo && stack.components)
      if (const auto *contents = stack.components->get<ComponentId::Container>())
        for (int i = 0; i < cart.cargo->size() && i < static_cast<int>(contents->size()); ++i)
          cart.cargo->setItem(i, (*contents)[i]);
    world.addGridEntity(std::move(cart));
    return true;
  }

  static void onBucketFluidPlaced(W &, Pos, const Fluid &) noexcept {}
  static void onBucketFluidEvaporated(W &, Pos) noexcept {}
  static void onFluidPickedUp(W &world, Pos pos, Pos, const Item &picked) {
    logDispense(world, pos, "dispense_pickup", picked.name());
  }
  static void hurtFlintAndSteel(W &, ItemStack &stack) {
    if (!stack.isDamageableItem())
      return;
    const int limit = stack.maxDamage();
    if (limit <= 0)
      return;
    const int nextDamage = std::clamp(stack.damageValue() + 1, 0, limit);
    if (nextDamage >= limit) {
      --stack.count;
      if (stack.count <= 0) {
        stack = {};
      } else {
        stack = withItemDamage(std::move(stack), 0);
      }
    } else {
      stack = withItemDamage(std::move(stack), nextDamage);
    }
  }
  static bool isPortalPlacementAt(W &, Pos, Direction) noexcept {
    return false;
  }
  static void onFlintAndSteelPlacedFire(W &world, Pos pos, const BlockState &,
                                        Pos, bool soul) {
    logDispense(world, pos, "dispense_fire",
                soul ? "minecraft:soul_fire" : "minecraft:fire");
  }
  static void onFlintAndSteelLitBlock(W &world, Pos pos, const BlockState &,
                                      Pos, const BlockState &targetState) {
    logDispense(world, pos, "dispense_ignite_block", targetState.name());
  }
  static void onFlintAndSteelIgnitedTnt(W &world, Pos pos) {
    logDispense(world, pos, "dispense_ignite_tnt", "minecraft:tnt");
  }
  static void onShulkerBoxDispensed(W &world, Pos, const BlockState &,
                                    Pos target, const BlockState &placed,
                                    const ItemStack &stack) {
    if (!stack.components)
      return;
    if (const auto *bs = stack.components->get<ComponentId::BlockState>();
        bs && !bs->empty()) {
      BlockState modified = world.getBlock(target);
      if (modified.sameBlock(placed)) {
        for (const auto &[k, v] : *bs) {
          if (modified.hasProperty(k))
            modified = modified.with(k, v);
        }
        if (modified != world.getBlock(target))
          world.setBlock(target, modified, 2);
      }
    }
    if (const auto *ci = stack.components->get<ComponentId::Container>();
        ci && !ci->empty()) {
      if (auto *be = world.containerAt(target)) {
        const int limit = std::min(
            be->inv.size(),
            static_cast<int>(ci->size()));
        for (int i = 0; i < limit; ++i) {
          be->inv.setItem(i, (*ci)[static_cast<std::size_t>(i)]);
        }
        world.setContainerChanged(target);
      }
    }
  }
  static void onDispenserFail(W &world, Pos pos, const BlockState &) {
    logDispense(world, pos, "dispense_fail", "");
  }
  static void onDropperFail(W &world, Pos pos) {
    logDispense(world, pos, "drop_fail", "");
  }
  static std::optional<bool> tryDropperInsertExtra(W &world, Pos target, Direction side,
                                                   const ItemStack &single) {
    auto *cart = world.pickCart(target);
    if (!cart) return std::nullopt;
    const bool accepted = insertFromFace(*cart->cargo, single, opposite(side)).empty();
    world.syncHopperSpace(*cart);
    return accepted;
  }
  static std::optional<ItemStack>
  tryHostCustomDispense(W &world, Pos pos, const BlockState &state, Direction facing,
                        DispenserHandle &, int, const Item &item, const ItemStack &stack) {
    return dispenseProjectionItem(world, pos, state, facing, item, stack);
  }

  // -------------------------------------------------------------------------
  // CrafterCore Traits
  // -------------------------------------------------------------------------
  using CrafterHandle = GridContainerBlockEntity;

  static std::shared_ptr<CrafterHandle> crafterAt(W &world, Pos pos) noexcept {
    auto c = world.containerSharedAt(pos);
    return (c && c->inv.kind == ContainerKind::Crafter) ? std::move(c)
                                                        : nullptr;
  }
  static const ItemStack &crafterGetItem(const CrafterHandle &c,
                                         int slot) noexcept {
    return c.inv.getItem(slot);
  }
  static void crafterSetItem(CrafterHandle &c, int slot,
                             const ItemStack &stack) {
    c.inv.setItem(slot, stack);
  }
  static void setCrafterChanged(W &world, CrafterHandle &c) {
    world.setContainerChanged(c.pos);
  }
  static void setCrafterTriggered(W &world, Pos pos, bool triggered) noexcept {
    if (auto c = crafterAt(world, pos))
      c->crafterTriggered = triggered;
  }
  static int crafterCraftingTicksRemaining(const CrafterHandle &c) noexcept {
    return c.crafterCraftingTicksRemaining;
  }
  static void setCrafterCraftingTicksRemaining(CrafterHandle &c,
                                               int ticks) noexcept {
    c.crafterCraftingTicksRemaining = ticks;
  }
  static int crafterAnalogSignal(const W &world, Pos pos) noexcept {
    if (const auto *c = world.containerAt(pos);
        c && c->inv.kind == ContainerKind::Crafter) {
      return c->inv.crafterAnalogSignal();
    }
    return 0;
  }
  static std::optional<SimCraftingMatch>
  matchCraftingRecipe(W &world, Pos, CrafterHandle &crafter) {
    return world.matchCrafting(crafter.inv.items);
  }
  static std::optional<ItemStack>
  tryCrafterInsertExtra(W &world, Pos target, const ItemStack &stack) {
    auto *cart = world.pickCart(target);
    if (!cart) return std::nullopt;
    auto remaining = insertFromFace(*cart->cargo, stack, Direction::Up);
    world.syncHopperSpace(*cart);
    return remaining;
  }
  static void emitCrafterCraftEvents(W &world, Pos pos, Direction) {
    logDispense(world, pos, "crafter_craft", "");
  }
  static void emitCrafterFailEvent(W &world, Pos pos) {
    logDispense(world, pos, "crafter_fail", "");
  }

  // -------------------------------------------------------------------------
  // FurnaceCore Traits
  // -------------------------------------------------------------------------
  using FurnaceHandle = GridContainerBlockEntity;

  static ContainerKind furnaceKind(const FurnaceHandle &f) noexcept {
    return f.inv.kind;
  }
  static int furnaceLitTimeRemaining(const FurnaceHandle &f) noexcept {
    return f.litTimeRemaining;
  }
  static void setFurnaceLitTimeRemaining(FurnaceHandle &f, int v) noexcept {
    f.litTimeRemaining = v;
  }
  static int furnaceLitTotalTime(const FurnaceHandle &f) noexcept {
    return f.litTotalTime;
  }
  static void setFurnaceLitTotalTime(FurnaceHandle &f, int v) noexcept {
    f.litTotalTime = v;
  }
  static int furnaceCookingTimer(const FurnaceHandle &f) noexcept {
    return f.cookingTimer;
  }
  static void setFurnaceCookingTimer(FurnaceHandle &f, int v) noexcept {
    f.cookingTimer = v;
  }
  static int furnaceCookingTotalTime(const FurnaceHandle &f) noexcept {
    return f.cookingTotalTime;
  }
  static void setFurnaceCookingTotalTime(FurnaceHandle &f, int v) noexcept {
    f.cookingTotalTime = v;
  }
  static const ItemStack &furnaceGetItem(const FurnaceHandle &f,
                                         int slot) noexcept {
    return f.inv.getItem(slot);
  }
  static void setFurnaceSlotItem(W &world, FurnaceHandle &f, int slot,
                                 const ItemStack &stack) {
    world.setContainerSlotInternal(f, slot, stack);
  }
  static void shrinkFurnaceInput(W &, FurnaceHandle &f) {
    (void)f.inv.removeItem(0, 1);
  }
  static int furnaceMaxStackSize(const FurnaceHandle &f,
                                 const ItemStack &stack) noexcept {
    return f.inv.maxStackSize(stack);
  }
  static void setFurnaceChanged(W &world, FurnaceHandle &f) {
    world.setContainerChanged(f.pos);
  }
  static std::optional<SimSmeltingMatch>
  matchSmeltingRecipe(W &world, FurnaceHandle &f, const ItemStack &ingredient) {
    return world.matchSmelting(f.inv.kind, ingredient);
  }
  static void onFurnaceRecipeCooked(W &, FurnaceHandle &,
                                    const std::string &) noexcept {}
};

} // namespace sim

template <std::size_t SizeX, std::size_t SizeZ>
using FixedGridContainerTraits =
    sim::ContainerWorldTraits<ProjectionWorld<SizeX, SizeZ>>;

namespace rail_core {

template <std::size_t SizeX, std::size_t SizeZ>
struct RailWorldTraits<ProjectionWorld<SizeX, SizeZ>> {
  using W = ProjectionWorld<SizeX, SizeZ>;

  static bool isSignalSource(const W &w, const BlockState &state) {
    return w.isSignalSource(state);
  }
  static bool faceSturdyRigidUp(W &w, Pos pos, const BlockState &state) {
    return faceSturdyT(w, pos, state, Direction::Up, SupportType::Rigid);
  }
  static void dropBlockLoot(W &, Pos, const BlockState &) noexcept {}
  static bool isMinecart(const GridEntity *entity) noexcept {
    return entity && entity->isMinecart();
  }
  static void updateNeighbourForOutputSignal(W &w, Pos pos, const Block &block) {
    // The cart's inventory can change while the rail stays powered.
    w.updateNeighbourForOutputSignal(pos, BlockRef(block));
  }
};

} // namespace rail_core

namespace sculk_sim {

template <std::size_t SizeX, std::size_t SizeZ>
struct SculkWorldTraits<ProjectionWorld<SizeX, SizeZ>>
    : SculkWorldTraitsDefault<ProjectionWorld<SizeX, SizeZ>> {
  static int sculkSensorAnalogOutput(ProjectionWorld<SizeX, SizeZ> &w, Pos pos,
                                     const BlockState &state,
                                     Direction) noexcept {
    return sculkSensorIsActive(state) ? w.sculkVibrationFrequency(pos) : 0;
  }
};

} // namespace sculk_sim

extern template class ProjectionWorld<0, 0>;
extern template class ProjectionWorld<32, 32>;
extern template class ProjectionWorld<64, 64>;

// Existing embedding code can keep the original spelling.
template <std::size_t X, std::size_t Z>
using FixedGridWorld = ProjectionWorld<X, Z>;
} // namespace tuff
