#pragma once
// 独立网格世界轻量实体、移动活塞方块实体与爆炸核心（零 World / Mob / Loot / tuff_core 依赖）：
// 复用 E1–E4 已解耦的 `EntityTickList`、`CollisionKernel`、`EntitySpatialIndex` 与
// `simple_entity_kernels`，为 `ProjectionWorld` 补齐 800x800 世吞所需的
// `GridPistonEntity`、`Minecart`、`PrimedTnt`、`FallingBlock` 与 26.1 爆炸算法。
#include "tuff/core/flat_hash_map.hpp"
#include "tuff/core/geometry.hpp"
#include "tuff/core/pos.hpp"
#include "tuff/simulation/blocks/dripstone_core.hpp"
#include "tuff/simulation/collision_kernel.hpp"
#include "tuff/simulation/containers/hopper_core.hpp"
#include "tuff/simulation/entity_damage.hpp"
#include "tuff/simulation/entity_riding.hpp"
#include <stdexcept>
#include "tuff/simulation/entity_motion.hpp"
#include "tuff/simulation/fluid/entity_fluid.hpp"
#include "tuff/simulation/entity_spatial_index.hpp"
#include "tuff/simulation/explosion_exposure.hpp"
#include "tuff/simulation/entity_tick_list.hpp"
#include "tuff/simulation/explosion_kernel.hpp"
#include "tuff/simulation/fluid/fluid_flow_core.hpp"
#include "tuff/simulation/minecart_motion.hpp"
#include "tuff/simulation/piston_core.hpp"
#include "tuff/simulation/rail_core.hpp"
#include "tuff/simulation/shapes_core.hpp"
#include "tuff/simulation/falling_block_core.hpp"
#include "tuff/simulation/simple_entity_kernels.hpp"
#include "tuff/simulation/living_motion.hpp"
#include "tuff/world/block/block.hpp"
#include "tuff/world/fluid/fluid.hpp"
#include "tuff/world/item/item.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace tuff {

// 兼容 `java.util.Random`（与 `tuff::Random` 逐比特一致）的 48 位 LCG 随机数源。
class GridRandom {
public:
  explicit GridRandom(std::int64_t seed = 0) noexcept { setSeed(seed); }

  void setSeed(std::int64_t seed) noexcept {
    state_ = (static_cast<std::uint64_t>(seed) ^ 0x5deece66dULL) &
             ((1ULL << 48) - 1);
    haveNextNextGaussian_ = false;
    nextNextGaussian_ = 0.0;
  }

  int nextInt() noexcept { return static_cast<std::int32_t>(next(32)); }

  int nextInt(int bound) {
    if (bound <= 0)
      throw std::invalid_argument("GridRandom::nextInt bound must be positive");
    if ((bound & -bound) == bound)
      return static_cast<int>((static_cast<std::uint64_t>(bound) * next(31)) >>
                              31);
    int bits, value;
    do {
      bits = static_cast<int>(next(31));
      value = bits % bound;
    } while (static_cast<std::int32_t>(
                 static_cast<std::uint32_t>(bits) -
                 static_cast<std::uint32_t>(value) +
                 static_cast<std::uint32_t>(bound - 1)) < 0);
    return value;
  }

  float nextFloat() noexcept {
    return static_cast<float>(next(24)) / static_cast<float>(1 << 24);
  }

  double nextDouble() noexcept {
    const std::uint64_t hi = next(26);
    const std::uint64_t lo = next(27);
    return static_cast<double>((hi << 27) + lo) /
           static_cast<double>(1ULL << 53);
  }

  double nextGaussian() noexcept {
    if (haveNextNextGaussian_) {
      haveNextNextGaussian_ = false;
      return nextNextGaussian_;
    }
    double x = 0.0;
    double y = 0.0;
    double radiusSquared = 0.0;
    do {
      x = 2.0 * nextDouble() - 1.0;
      y = 2.0 * nextDouble() - 1.0;
      radiusSquared = x * x + y * y;
    } while (radiusSquared >= 1.0 || radiusSquared == 0.0);
    const double multiplier =
        std::sqrt(-2.0 * std::log(radiusSquared) / radiusSquared);
    nextNextGaussian_ = y * multiplier;
    haveNextNextGaussian_ = true;
    return x * multiplier;
  }

private:
  std::uint32_t next(int bits) noexcept {
    state_ = (state_ * 0x5deece66dULL + 0xbULL) & ((1ULL << 48) - 1);
    return static_cast<std::uint32_t>(state_ >> (48 - bits));
  }

  std::uint64_t state_ = 0;
  double nextNextGaussian_ = 0.0;
  bool haveNextNextGaussian_ = false;
};

using GridPistonEntity = piston_core::MovingPiston;

struct GridPistonTickerSlot {
  Pos pos{};
  std::shared_ptr<GridPistonEntity> entity;
  bool removed = false;
};

struct GridHopperTickerSlot {
  Pos pos{};
  bool removed = false;
};

struct GridCrafterTickerSlot {
  Pos pos{};
  bool removed = false;
};

struct GridFurnaceTickerSlot {
  Pos pos{};
  bool removed = false;
};

enum class GridBlockEntityTickerKind : std::uint8_t {
  Piston,
  Hopper,
  Crafter,
  Furnace,
};

struct GridUnifiedBlockEntityTicker {
  GridBlockEntityTickerKind kind = GridBlockEntityTickerKind::Piston;
  GridPistonTickerSlot *piston = nullptr;
  GridHopperTickerSlot *hopper = nullptr;
  GridCrafterTickerSlot *crafter = nullptr;
  GridFurnaceTickerSlot *furnace = nullptr;
};

struct GridBlockEntityTickerManager {
  std::vector<GridUnifiedBlockEntityTicker> unifiedBlockEntityTickers;
  std::vector<GridUnifiedBlockEntityTicker> pendingUnifiedBlockEntityTickers;
  bool tickingUnifiedBlockEntities = false;
  bool hasDeadBlockEntityTickers = false;

  void enqueueUnifiedTicker(GridUnifiedBlockEntityTicker entry) {
    (tickingUnifiedBlockEntities ? pendingUnifiedBlockEntityTickers
                                 : unifiedBlockEntityTickers)
        .push_back(entry);
  }

  PosMap<GridPistonTickerSlot *> pistonTickerSlots;
  std::vector<std::unique_ptr<GridPistonTickerSlot>> pistonTickers;
  std::vector<std::unique_ptr<GridPistonTickerSlot>> pendingPistonTickers;
  bool tickingPistonBlockEntities = false;

  PosMap<GridHopperTickerSlot *> hopperTickerSlots;
  std::vector<std::unique_ptr<GridHopperTickerSlot>> hopperTickers;
  std::vector<std::unique_ptr<GridHopperTickerSlot>> pendingHopperTickers;
  bool tickingHopperBlockEntities = false;

  PosMap<GridCrafterTickerSlot *> crafterTickerSlots;
  std::vector<std::unique_ptr<GridCrafterTickerSlot>> crafterTickers;
  std::vector<std::unique_ptr<GridCrafterTickerSlot>> pendingCrafterTickers;
  bool tickingCrafterBlockEntities = false;

  PosMap<GridFurnaceTickerSlot *> furnaceTickerSlots;
  std::vector<std::unique_ptr<GridFurnaceTickerSlot>> furnaceTickers;
  std::vector<std::unique_ptr<GridFurnaceTickerSlot>> pendingFurnaceTickers;
  bool tickingFurnaceBlockEntities = false;
};

enum class GridEntityKind : std::uint8_t {
  Minecart = 0,
  PrimedTnt = 1,
  FallingBlock = 2,
  Item = 3,
  Projectile = 4,
  Mob = 5,
  ChestBoat = 6,
};

enum class GridMobKind {
  Villager,
  Zombie,
  ZombifiedPiglin,
  IronGolem,
  Pig,
  Mule
};

// Only the farm/navigation state lives here. Non-living entities only pay
// for a null pointer, never a navigation or Brain allocation.
struct GridMob {
  GridMobKind kind{};
  bool noAi = false;
  enum class PigCoat : std::uint8_t { Temperate, Cold, Warm };
  PigCoat pigCoat = PigCoat::Temperate;
  double gravity = 0.08;
  float stepHeight = 0.6f;
  float jumpStrength = 0.42f;
  float waterMovementEfficiency = 0.0f;
  std::int64_t lastSlept = -999999, golemUntil = 0;
  std::vector<Pos> path;
  std::optional<Pos> target, egg;
  int cooldown = 0, progress = 0, tryTicks = 0;
  std::int64_t lastRepath = 0;
  bool delayed = false;
};

struct GridEntity;
struct GridEntitySpatialTraits;
using GridEntityBucket =
    EntitySectionBucketOf<GridEntity, GridEntitySpatialTraits>;
using GridEntitySpatialStorage =
    EntitySectionStorageOf<GridEntity, GridEntitySpatialTraits>;

enum class GridCartKind {
  Rideable,
  Chest,
  Hopper,
  Furnace,
  Tnt,
  CommandBlock,
  Spawner
};

// Links are valid only after insertion into a world. Factory values may move,
// registered bodies must retain their address (including when dismounted).
struct GridRiding : sim::RidingLinks<GridEntity> {
  const void *owner = nullptr;
  GridRiding() = default;
  GridRiding(GridRiding &&other) {
    if (other.owner)
      throw std::logic_error("cannot move a registered projection entity");
  }
};

struct GridEntity : GridRiding {
  static constexpr std::uint32_t kInvalidSlotIndex =
      std::numeric_limits<std::uint32_t>::max();

  int id = 0;
  std::uint64_t spatialSectionKey = 0;
  GridEntityBucket *spatialBucket = nullptr;
  std::uint32_t spatialSlotIndex = kInvalidSlotIndex;
  GridEntityKind kind = GridEntityKind::Minecart;
  Vec3 position{};
  Vec3 oldPosition{};
  Vec3 deltaMovement{};
  double width = 0.98;
  double height = 0.7;
  double eyeHeightVal = 0.595;
  bool onGround = false;
  bool horizontalCollision = false;
  bool verticalCollision = false;
  bool verticalCollisionBelow = false;
  bool noGravity = false;
  bool onGroundNoBlocks = false;
  bool stuckInWeb = false;
  std::array<double, 3> pistonDeltas{};
  std::int64_t pistonTime = -1;
  bool removed = false;
  bool *removalPending = nullptr;
  bool firstTick = true;
  bool touchingWater = false;
  bool onRails = false;
  int tickCount = 0;
  std::optional<Pos> mainSupportingBlockPos;
  Aabb cachedBox{};

  // Item fields
  ItemStack itemStack{};
  int pickupDelay = 0;
  int itemAge = 0;
  std::optional<std::array<std::int32_t, 4>> itemOwner;
  int itemHealth = 5;
  bool noPhysics = false;

  bool projectileInGround = false;
  int projectileLife = 0;
  Pos projectileHitBlock{};
  BlockState projectileHitState = airState();

  static GridEntity makeProjectile(Vec3 pos, ItemStack single, Vec3 motion) {
    GridEntity e;
    e.kind = GridEntityKind::Projectile;
    e.itemStack = std::move(single);
    e.width = e.height = e.isArrow()                          ? 0.5
                         : e.itemStack.is(Items::FIRE_CHARGE) ? 0.3125
                                                              : 0.25;
    e.eyeHeightVal = e.isArrow() ? 0.13 : e.height * 0.85;
    e.setPos(pos);
    e.oldPosition = pos;
    e.deltaMovement = motion;
    return e;
  }

  std::unique_ptr<GridMob> mob;

  // The loader assigns only static IDs from this list.
  static constexpr std::array<std::string_view, 10> chestBoats{
      "oak_chest_boat",      "spruce_chest_boat", "birch_chest_boat",
      "jungle_chest_boat",   "acacia_chest_boat", "dark_oak_chest_boat",
      "mangrove_chest_boat", "cherry_chest_boat", "pale_oak_chest_boat",
      "bamboo_chest_raft"};
  std::uint8_t boatIndex = 0;

  static GridEntity makeChestBoat(Vec3 pos, std::uint8_t index) {
    GridEntity e;
    e.kind = GridEntityKind::ChestBoat;
    e.boatIndex = index;
    e.width = 1.375;
    e.height = .5625;
    e.eyeHeightVal = e.height * .85;
    e.cargo.emplace(sim::ContainerKind::Chest, 27);
    e.setPos(pos);
    e.oldPosition = pos;
    return e;
  }

  bool hasMountStorage() const noexcept {
    return mob && mob->kind == GridMobKind::Mule;
  }
  bool hasTransferableCargo() const noexcept {
    return cargo && !hasMountStorage();
  }

  static GridEntity makeMob(Vec3 pos, GridMobKind type) {
    GridEntity e;
    e.kind = GridEntityKind::Mob;
    e.mob = std::make_unique<GridMob>();
    e.mob->kind = type;
    if (type == GridMobKind::IronGolem || type == GridMobKind::Mule)
      e.mob->stepHeight = 1.0f;
    if (type == GridMobKind::Mule)
      e.mob->jumpStrength = 0.7f;
    e.width = 0.6f;
    e.height = 1.95f;
    e.eyeHeightVal = 1.74f;
    if (type == GridMobKind::ZombifiedPiglin)
      e.eyeHeightVal = 1.79f;
    if (type == GridMobKind::Villager)
      e.eyeHeightVal = 1.62f;
    if (type == GridMobKind::IronGolem) {
      e.width = 1.4f;
      e.height = 2.7f;
      e.eyeHeightVal = 2.295f;
    }
    if (type == GridMobKind::Mule) {
      e.width = 1.3964844f;
      e.height = 1.6f;
      e.eyeHeightVal = 1.52f;
      // HorseInventoryMenu exposes saddle, body and 15 storage slots.
      // A mule has no usable body equipment slot.
      e.cargo.emplace(sim::ContainerKind::Chest, 17);
    }
    if (type == GridMobKind::Pig) {
      e.width = e.height = 0.9f;
      e.eyeHeightVal = 0.765f;
    }
    e.setPos(pos);
    e.oldPosition = pos;
    return e;
  }

  // Minecart fields
  GridCartKind cartKind = GridCartKind::Rideable;
  std::optional<sim::ContainerInventory> cargo;
  bool hopperEnabled = true;
  int fuel = 0;
  Vec3 pushForce{};
  int lastCommandTick = 0;
  int commandResult = 0;
  Aabb lastTrackedBox{};
  std::uint64_t lastCargoVersion = 0;
  int lastStackCount = 0;

  float yaw = 0.0f;
  float oldYaw = 0.0f;
  float pitch = 0.0f;
  bool flipped = false;
  int hurtTime = 0;
  int hurtDir = 1;
  float damage = 0.0f;
  double fallDistance = 0.0;

  // PrimedTnt / FallingBlock fields
  int fuse = 80;
  float explosionPower = 4.0f;
  BlockState blockState = Blocks::TNT.defaultState();
  int fallTime = 0;
  bool dropItem = true;
  bool cancelDrop = false;

  static GridEntity makeMinecart(Vec3 pos,
                                 GridCartKind type = GridCartKind::Rideable) {
    GridEntity e;
    e.kind = GridEntityKind::Minecart;
    e.cartKind = type;
    e.fuse = -1;
    if (type == GridCartKind::Chest || type == GridCartKind::Hopper)
      e.cargo.emplace(sim::ContainerKind::Chest,
                      type == GridCartKind::Chest ? 27 : 5);
    e.width = 0.98;
    e.height = 0.7;
    e.eyeHeightVal = 0.7 * 0.85;
    e.setPos(pos);
    e.oldPosition = pos;
    return e;
  }

  static GridEntity makePrimedTnt(Vec3 pos, Vec3 motion, int fuseTicks = 80) {
    GridEntity e;
    e.kind = GridEntityKind::PrimedTnt;
    // Match EntityType.TNT float rounding at moving slime block boundaries.
    e.width = 0.98F;
    e.height = 0.98F;
    e.eyeHeightVal = 0.15;
    e.fuse = fuseTicks;
    e.blockState = Blocks::TNT.defaultState();
    e.setPos(pos);
    e.oldPosition = pos;
    e.deltaMovement = motion;
    return e;
  }

  static GridEntity makeFallingBlock(Vec3 pos, BlockState state) {
    GridEntity e;
    e.kind = GridEntityKind::FallingBlock;
    e.width = 0.98;
    e.height = 0.98;
    e.eyeHeightVal = 0.98 * 0.85;
    e.blockState = std::move(state);
    e.setPos(pos);
    e.oldPosition = pos;
    return e;
  }

  static GridEntity makeItem(Vec3 pos, ItemStack stack, Vec3 vel = {},
                             int delay = 0) {
    GridEntity e;
    e.kind = GridEntityKind::Item;
    e.width = 0.25;
    e.height = 0.25;
    e.eyeHeightVal = 0.25 * 0.85;
    e.itemStack = std::move(stack);
    e.pickupDelay = delay;
    e.itemAge = 0;
    e.setPos(pos);
    e.oldPosition = pos;
    e.deltaMovement = vel;
    return e;
  }

  bool isRemoved() const noexcept { return removed; }
  void discard() {
    removed = true;
    if (removalPending)
      *removalPending = true;
    unRide();
  }
  bool canRide(const GridEntity &) const { return boardingCooldown == 0; }
  bool canAddPassenger(const GridEntity &) const {
    return isMinecart() && cartKind == GridCartKind::Rideable && !isVehicle();
  }
  bool startRiding(GridEntity &target, bool force = false) {
    return mountVehicle(
        target, force,
        [&](const GridEntity &vehicle) {
          return owner && owner == vehicle.owner && !removed &&
                 !vehicle.removed;
        },
        [] {}, [](GridEntity &) {});
  }
  void stopRiding() {
    detachVehicle([](GridEntity &) {});
  }
  Vec3 getPassengerRidingPosition(const GridEntity &) const {
    return position + Vec3{0, isMinecart() ? 0.1875 : height, 0};
  }
  Vec3 getVehicleAttachmentPoint(const GridEntity &) const { return {}; }
  void positionRider(GridEntity &rider) { sim::positionRider(*this, rider); }

  const Item &cartItem() const {
    switch (cartKind) {
    case GridCartKind::Chest:
      return Items::CHEST_MINECART;
    case GridCartKind::Hopper:
      return Items::HOPPER_MINECART;
    case GridCartKind::Tnt:
      return Items::TNT_MINECART;
    case GridCartKind::Furnace:
      return Items::FURNACE_MINECART;
    case GridCartKind::CommandBlock:
      return Items::COMMAND_BLOCK_MINECART;
    default:
      return Items::MINECART;
    }
  }
  bool addFuel(Vec3 from, const Item &item) {
    if (!isMinecart() || cartKind != GridCartKind::Furnace ||
        (&item != &Items::COAL && &item != &Items::CHARCOAL) || fuel > 28400)
      return false;
    fuel += 3600;
    pushForce = {position.x - from.x, 0, position.z - from.z};
    return true;
  }
  bool isMinecart() const noexcept { return kind == GridEntityKind::Minecart; }
  bool isItemEntity() const noexcept { return kind == GridEntityKind::Item; }
  bool isArrow() const noexcept {
    return kind == GridEntityKind::Projectile &&
           (itemStack.is(Items::ARROW) || itemStack.is(Items::TIPPED_ARROW) ||
            itemStack.is(Items::SPECTRAL_ARROW));
  }
  bool isPlayer() const noexcept { return false; }
  bool ignoresPistonPush() const noexcept { return false; }
  bool isNoGravity() const noexcept { return noGravity; }
  float maxUpStep() const noexcept { return mob ? mob->stepHeight : 0.0f; }

  Aabb boundingBox() const noexcept { return cachedBox; }
  Vec3 eyePosition() const noexcept {
    return {position.x, position.y + eyeHeightVal, position.z};
  }
  Pos blockPosition() const noexcept {
    return {static_cast<int>(std::floor(position.x)),
            static_cast<int>(std::floor(position.y)),
            static_cast<int>(std::floor(position.z))};
  }
  double distanceToSqr(const Vec3 &p) const noexcept {
    const double dx = position.x - p.x;
    const double dy = position.y - p.y;
    const double dz = position.z - p.z;
    return dx * dx + dy * dy + dz * dz;
  }

  void setPos(double x, double y, double z) noexcept {
    position = {x, y, z};
    const double half = width * 0.5;
    cachedBox = {x - half, y, z - half, x + half, y + height, z + half};
  }
  void setPos(const Vec3 &p) noexcept { setPos(p.x, p.y, p.z); }
  void setDeltaMovement(const Vec3 &v) noexcept { deltaMovement = v; }
  void setDeltaMovement(double x, double y, double z) noexcept {
    deltaMovement = {x, y, z};
  }
  void push(const Vec3 &delta) noexcept { deltaMovement += delta; }

  bool isSupportedBy(Pos pos) const noexcept {
    return mainSupportingBlockPos.has_value() &&
           *mainSupportingBlockPos == pos;
  }

  std::uint8_t spatialFlags() const noexcept {
    if (isMinecart())
      return static_cast<std::uint8_t>(EntitySectionFlag::Minecart);
    if (isItemEntity())
      return static_cast<std::uint8_t>(EntitySectionFlag::Item);
    return std::uint8_t{0};
  }

  static constexpr ShapeBox toWorldShapeBox(Pos bp,
                                            const ShapeBox &sb) noexcept {
    return {bp.x + sb.x0 / 16.0, bp.y + sb.y0 / 16.0, bp.z + sb.z0 / 16.0,
            bp.x + sb.x1 / 16.0, bp.y + sb.y1 / 16.0, bp.z + sb.z1 / 16.0};
  }

  static constexpr bool shapeIntersectsAabb(const ShapeBox &s,
                                            const Aabb &a) noexcept {
    return s.x1 > a.minX && s.x0 < a.maxX && s.y1 > a.minY && s.y0 < a.maxY &&
           s.z1 > a.minZ && s.z0 < a.maxZ;
  }

  template <class W>
  Vec3 collideMovement(W &world, const Vec3 &movement) const {
    return resolveEntityCollision(world, boundingBox(), movement,
                                  maxUpStep(), onGround, {}, true);
  }

  template <class W>
  Pos onPos(const W &world, float offset) const {
    Pos p = mainSupportingBlockPos.value_or(blockPosition());
    if (mainSupportingBlockPos) {
      const auto state = world.getBlock(p);
      const auto &block = state.block();
      if ((offset <= 0.5f && block.isFence()) || block.isWall() ||
          block.isFenceGate())
        return p;
    }
    p.y = collisionFloorToInt(position.y - offset);
    return p;
  }

  template <class W>
  void move(W &world, Vec3 requested, bool isPiston = false) {
    struct Hooks {
      GridEntity &self;
      W &world;

      Vec3 limitPistonMovement(Vec3 delta) {
        return sim::pistonMovement(delta, world.gameTime(), self.pistonDeltas,
                                   self.pistonTime);
      }
      Vec3 stuckMultiplier() const {
        return self.stuckInWeb ? Vec3{0.25, 0.05, 0.25} : Vec3{};
      }
      void clearStuck() { self.stuckInWeb = false; }
      Vec3 collide(Vec3 delta) { return self.collideMovement(world, delta); }
      bool authoritative() const { return true; }
      void updateGround(bool ground, Vec3 resolved) {
        self.onGround = ground;
        self.mainSupportingBlockPos = sim::supportAfterMove(
            ground, self.onGroundNoBlocks, self.boundingBox(), resolved,
            [&](const Aabb &feet) {
              return sim::supportingBlock(world, feet, self.position);
            });
      }
      void checkFallDamage(double dy) {
        if (self.onGround && self.cartKind == GridCartKind::Tnt && self.fallDistance >= 3.0) {
          const double power = self.fallDistance / 10.0;
          self.explodeCart(world, power * power);
        }
        if (self.onGround)
          self.fallDistance = 0.0;
        else if (dy < 0)
          self.fallDistance -= static_cast<float>(dy);
      }
      void afterCollision(bool landed, Vec3) {
        if (!landed)
          return;
        if (world.getBlock(self.onPos(world, 0.2f)).is(Blocks::SLIME_BLOCK)) {
          if (self.deltaMovement.y < 0)
            self.deltaMovement.y *= self.mob ? -1.0 : -0.8;
        } else {
          self.deltaMovement.y = 0.0;
        }
      }
      float speedFactor() {
        const auto feet = world.getBlock(self.blockPosition());
        if (self.isMinecart() && isRailBlock(feet))
          return 1.0f;
        return sim::blockSpeedFactor(feet, [&] {
          return world.getBlock(
              self.onPos(world, self.isItemEntity() ? 0.999999f : 0.500001f));
        });
      }
    };
    sim::moveEntity(*this, requested, isPiston, Hooks{*this, world});
    if (isMinecart())
      applyEffectsFromBlocks(world);
  }

  template <class W> void applyEffectsFromBlocks(W &world) {
    if constexpr (requires { world.synchronizeEntityAfterMove(*this, position); }) {
      world.synchronizeEntityAfterMove(*this, position);
    }
    if (onGround && std::abs(deltaMovement.y) < 0.1 &&
        world.getBlock(onPos(world, 0.2f)).is(Blocks::SLIME_BLOCK)) {
      const double slow = 0.4 + std::abs(deltaMovement.y) * 0.2;
      deltaMovement.x *= slow;
      deltaMovement.z *= slow;
    }
    const Aabb box = boundingBox().deflate(1.0e-5);
    const int minX = static_cast<int>(std::floor(box.minX));
    const int maxX = static_cast<int>(std::floor(box.maxX));
    const int minY = static_cast<int>(std::floor(box.minY));
    const int maxY = static_cast<int>(std::floor(box.maxY));
    const int minZ = static_cast<int>(std::floor(box.minZ));
    const int maxZ = static_cast<int>(std::floor(box.maxZ));
    for (int x = minX; x <= maxX; ++x) {
      for (int y = minY; y <= maxY; ++y) {
        for (int z = minZ; z <= maxZ; ++z) {
          const Pos bp{x, y, z};
          const BlockState s = world.getBlock(bp);
          if (s.is(Blocks::COBWEB)) {
            stuckInWeb = true;
            fallDistance = 0.0;
          } else if (s.is(Blocks::BUBBLE_COLUMN)) {
            const auto above = world.getBlock(bp.relative(Direction::Up));
            const bool open = collisionShape(above).empty() &&
                              !blockStateHasFluid(above.id());
            deltaMovement.y = sim::bubbleVelocity(
                deltaMovement.y, s.getView("drag") != "false", open);
            if (!open)
              fallDistance = 0;
          } else if (s.is(Blocks::DETECTOR_RAIL)) {
            rail_core::railEntityInsideT(world, bp, s, *this);
          } else if (s.is(Blocks::HOPPER) && isItemEntity() &&
                     !itemStack.empty()) {
            sim::hopperEntityInsideT(world, bp, s, *this);
          } else if constexpr (requires { world.onEntityInsideBlock(bp, s, *this); }) {
            world.onEntityInsideBlock(bp, s, *this);
          }
        }
      }
    }
  }

  template <class W> Pos currentBlockPosOrRailBelow(const W &world) const {
    return minecart_sim::railBlockPos(world, position);
  }

  template <class W>
  std::optional<Vec3> railPosAt(const W &world, double x, double y,
                                double z) const {
    return minecart_sim::railPosAt(world, x, y, z);
  }

  template <class W> void comeOffTrack(W &world) {
    comeOffTrack(world, touchingWater);
  }

  template <class W> void comeOffTrack(W &world, bool wet) {
    minecart_sim::comeOffTrack(*this, minecart_sim::oldMaxSpeed(wet),
                               [&](Vec3 v) { move(world, v); });
  }

  template <class W> void moveAlongTrack(W &world) {
    const Pos pos = currentBlockPosOrRailBelow(world);
    moveAlongTrack(world, pos, world.getBlock(pos), touchingWater);
  }

  template <class W>
  void moveAlongTrack(W &world, Pos pos, const BlockState &state, bool wet) {
    minecart_sim::moveAlongTrack(
        world, *this, pos, state, wet, 1.0,
        [wet] { return minecart_sim::oldMaxSpeed(wet); },
        [wet](Vec3 v) {
          return minecart_sim::naturalSlowdown(v, wet, false, false);
        });
  }

  template <class W> void explodeCart(W &world, double speedSquared) {
    if (removed)
      return;
    if (world.rules.tntExplodes) {
      const double speed = std::min(std::sqrt(speedSquared), 5.0);
      const float power =
          explosionPower +
          static_cast<float>(world.random.nextDouble() * 1.5 * speed);
      world.explodeGrid(this, position, power);
      discard();
    } else if (fuse >= 0) {
      discard();
    }
  }

  Vec3 cartSlowdown(Vec3 v, bool wet) {
    if (cargo) {
      float keep =
          0.98f +
          static_cast<float>(15 - cargo->singleComparatorSignal()) * 0.001f;
      if (wet)
        keep *= 0.95f;
      return v.multiply(keep, 0, keep);
    }
    if (cartKind == GridCartKind::Furnace) {
      if (pushForce.lengthSqr() > 1e-7) {
        if (pushForce.horizontalDistanceSqr() > 1e-4 &&
            v.horizontalDistanceSqr() > 0.001) {
          const double dot = v.x * pushForce.x + v.z * pushForce.z;
          pushForce =
              (v * (dot / v.lengthSqr())).normalize() * pushForce.length();
        }
        v = v.multiply(0.8, 0, 0.8) + pushForce;
        if (wet)
          v = v * 0.1;
      } else {
        v = v.multiply(0.98, 0, 0.98);
      }
    }
    return minecart_sim::naturalSlowdown(v, wet, isVehicle(), false);
  }

  template <class W> void tickMinecart(W &world) {
    ++tickCount;
    if (hurtTime > 0)
      --hurtTime;
    if (damage > 0.0f)
      damage = std::max(0.0f, damage - 1.0f);
    if (position.y < static_cast<double>(world.minY() - 64)) {
      discard();
      return;
    }
    auto wet = [&] { return touchingWater; };
    minecart_sim::stepDefault(
        world, *this, wet,
        [&] {
          const double speed = minecart_sim::oldMaxSpeed(wet());
          return cartKind == GridCartKind::Furnace
                     ? speed * (wet() ? 0.75 : 0.5)
                     : speed;
        },
        [&](Vec3 v) { return cartSlowdown(v, wet()); },
        isVehicle() ? 0.75 : 1.0,
        [&](Pos, bool powered) {
          if (cartKind == GridCartKind::Hopper)
            hopperEnabled = !powered;
          if (!powered)
            return;
          if (cartKind == GridCartKind::Tnt && fuse < 0 &&
              world.rules.tntExplodes)
            fuse = 80;
          if (cartKind == GridCartKind::CommandBlock &&
              tickCount - lastCommandTick >= 4) {
            lastCommandTick = tickCount;
            world.runCartCommand(*this);
          }
          if (cartKind == GridCartKind::Rideable) {
            ejectPassengers();
            if (hurtTime == 0) {
              hurtDir = -hurtDir;
              hurtTime = 10;
              damage = 50.0f;
            }
          }
        },
        [&] { pushNearbyCarts(world); });
    if (removed)
      return;
    updateFluidInteraction(world);
    if (cartKind == GridCartKind::Hopper && hopperEnabled)
      world.collectHopperCart(*this);
    if (cartKind == GridCartKind::Furnace) {
      if (fuel > 0)
        --fuel;
      if (fuel <= 0)
        pushForce = {};
    }
    if (cartKind == GridCartKind::Spawner)
      world.tickCartSpawner(*this);
    if (cartKind == GridCartKind::Tnt) {
      if (fuse > 0)
        --fuse;
      else if (fuse == 0)
        explodeCart(world, deltaMovement.horizontalDistanceSqr());
      if (!removed && horizontalCollision &&
          deltaMovement.horizontalDistanceSqr() >= 0.01)
        explodeCart(world, deltaMovement.horizontalDistanceSqr());
    }
    firstTick = false;
  }

  template <class W> void pushNearbyCarts(W &world) {
    if (!removed && !noPhysics) {
      const Aabb hitbox = boundingBox().inflate(0.2f, 0.0, 0.2f);
      for (GridEntity *other : world.entitiesIn(hitbox)) {
        if (!other || other == this || other->removed || other->noPhysics ||
            !other->isMinecart() || isPassengerOfSameVehicle(*other))
          continue;
        if (auto impulse = minecart_sim::pushImpulse(other->position, position))
          minecart_sim::pushCarts(
              *other, this, *impulse, false, other->cartKind == GridCartKind::Furnace,
              cartKind == GridCartKind::Furnace,
              [](GridEntity &cart, double x, double y, double z) {
                cart.deltaMovement += Vec3{x, y, z};
              });
      }
    }
  }

  template <class W> void tickPrimedTnt(W &world) {
    struct Hooks {
      W &w;
      GridEntity &self;
      void handlePortal() noexcept {}
      bool isNoGravity() const noexcept { return self.noGravity; }
      Vec3 &deltaMovement() noexcept { return self.deltaMovement; }
      void move(const Vec3 &m) { self.move(w, m); }
      void applyEffectsFromBlocks() { self.applyEffectsFromBlocks(w); }
      bool isOnGround() const noexcept { return self.onGround; }
      int decrementFuse() noexcept { return --self.fuse; }
      void discard() { self.discard(); }
      void explode() {
        if (w.rules.tntExplodes) {
          const Vec3 center = tntExplosionCenter(self.position, self.height);
          w.explodeGrid(&self, center, self.explosionPower);
        }
      }
      void updateFluidInteraction() { self.updateFluidInteraction(w); }
    };
    Hooks hooks{world, *this};
    stepPrimedTnt(hooks);
    if (!removed && position.y < static_cast<double>(world.minY() - 64))
      discard();
    firstTick = false;
  }

  template <class W> void tickFallingBlock(W &world) {
    struct Hooks {
      W &w;
      GridEntity &self;
      bool isBlockStateAir() const noexcept { return self.blockState.isAir(); }
      void discard() { self.discard(); }
      void handlePortal() noexcept {}
      int incrementTime() noexcept { return ++self.fallTime; }
      bool isNoGravity() const noexcept { return self.noGravity; }
      Vec3 &deltaMovement() noexcept { return self.deltaMovement; }
      void move(const Vec3 &m) { self.move(w, m); }
      void applyEffectsFromBlocks() { self.applyEffectsFromBlocks(w); }
      bool skipLanding() const noexcept { return self.removed; }
      Vec3 position() const noexcept { return self.position; }
      bool concrete = false;
      bool checkConcreteWaterContact(Pos &pos) {
        concrete = w.hasTag(self.blockState, BlockTag::ConcretePowder);
        return falling::waterContact(w, pos, concrete, self.deltaMovement.lengthSqr(), [&] {
          const Vec3 from = self.oldPosition, to = self.position;
          std::optional<Pos> hit;
          VoxelShape scratch;
          // COLLIDER + SOURCE_ONLY. Both hits in one cell select the same Pos.
          explosion::traverseSegment(from, to, [&](int x, int y, int z) {
            const Pos p{x, y, z};
            const auto id = w.blockStateIdAt(p);
            if (!id)
              return false;
            for (const auto &part : w.collisionShapeAt(p, id, scratch)) {
              if (rayBox(from, to, GridEntity::toWorldShapeBox(p, part))) {
                hit = p;
                return true;
              }
            }
            const auto fs = fluidStateOf(w.getBlock(p));
            if (!fs.isEmpty() && fs.isSource()) {
              const double h = fluid_sim::fluidHeightT(w, p, fs);
              if (h > 0 && rayBox(from, to, {x * 1.0, y * 1.0, z * 1.0,
                                            x + 1.0, y + h, z + 1.0})) {
                hit = p;
                return true;
              }
            }
            return false;
          });
          return hit;
        });
      }
      bool isOnGround() const noexcept { return self.onGround; }
      int minY() const noexcept { return w.minY(); }
      int maxY() const noexcept { return w.maxY(); }
      void dropIfAllowed() {
        if (shouldDropItem())
          dropItemNow();
      }
      BlockState getBlock(Pos pos) const { return w.getBlock(pos); }
      bool isCancelDrop() const noexcept { return self.cancelDrop; }
      bool canPlaceAt(Pos pos, const BlockState &current, bool wet) const {
        auto replaceable = [](BlockState state) {
          return state.isAir() || isLiquidBlock(state) ||
                 state.block().metadata().replaceable;
        };
        auto fire = [&](BlockState s) {
          return w.hasBlockTag(s, "minecraft:fire").value_or(false);
        };
        return falling::canPlace(w, pos, current, wet, replaceable, fire, [&] {
          return !self.blockState.is(Blocks::POINTED_DRIPSTONE) ||
              dripstone_sim::pointedDripstoneCanSurviveT(w, pos, self.blockState);
        });
      }
      bool placeLandedBlock(Pos pos, const BlockState &) {
        return w.setBlock(pos, falling::landedState(self.blockState, w.getBlock(pos)), 3);
      }
      void onLanded(Pos pos, const BlockState &current) {
        if (concrete && falling::touchesWaterForConcrete(
                w, pos, current, [](W &world, Pos p, const BlockState &s, Direction d) {
                  return faceSturdyT(world, p, s, d);
                }))
          w.setBlock(pos, falling::solidifiedConcreteState(self.blockState), 3);
      }
      bool shouldDropItem() const noexcept {
        return self.dropItem && w.rules.entityDrops;
      }
      void onBrokenAfterFall(Pos) noexcept {}
      void dropItemNow() {
        w.spawnItemAt(self.position, ItemStack(itemForBlockState(self.blockState), 1));
      }
      void onCancelDropBeforeDiscard(Pos) noexcept {}
    };
    Hooks hooks{world, *this};
    stepFallingBlock(hooks);
    if (!removed && position.y < static_cast<double>(world.minY() - 64))
      discard();
    firstTick = false;
  }

  bool isItemMergable() const noexcept {
    return isItemStackMergable(removed, pickupDelay, itemAge, itemStack.count,
                               itemStack.maxStackSize());
  }

  template <class W>
  bool hasBlockCollision(const W &world, const Aabb &box) const {
    return tuff::hasBlockCollision(world, box, true);
  }

  template <class W> void pushOutOfBlocks(const W &world) {
    const Aabb box = boundingBox();
    const double x = position.x;
    const double y = (box.minY + box.maxY) * 0.5;
    const double z = position.z;
    const Pos bp{static_cast<int>(std::floor(x)),
                 static_cast<int>(std::floor(y)),
                 static_cast<int>(std::floor(z))};
    auto isFreeBlock = [&](Pos p) {
      return !hasBlockCollision(
          world, Aabb{static_cast<double>(p.x), static_cast<double>(p.y),
                      static_cast<double>(p.z), p.x + 1.0, p.y + 1.0,
                      p.z + 1.0}
                     .deflate(1.0e-7));
    };
    if (isFreeBlock(bp))
      return;
    const double dx = x - bp.x;
    const double dy = y - bp.y;
    const double dz = z - bp.z;
    Direction bestDir = Direction::Up;
    double bestDist = 9999.0;
    auto checkFace = [&](Direction dir, double dist) {
      if (dist < bestDist && isFreeBlock(bp.relative(dir))) {
        bestDist = dist;
        bestDir = dir;
      }
    };
    checkFace(Direction::West, dx);
    checkFace(Direction::East, 1.0 - dx);
    checkFace(Direction::Down, dy);
    checkFace(Direction::Up, 1.0 - dy);
    checkFace(Direction::North, dz);
    checkFace(Direction::South, 1.0 - dz);
    if (bestDist < 9999.0) {
      const Pos step = Pos{}.relative(bestDir);
      deltaMovement = {step.x * 0.1, step.y * 0.1, step.z * 0.1};
    }
  }

  template <class W>
  double fluidHeightFor(const W &world, bool lava) const {
    return sim::sampleFluids<false>(world, boundingBox())[lava].height;
  }

  // Item travel reuses both depths from the same scan that applied the push.
  template <class W>
  FluidDepths updateFluidInteraction(W &world) {
    const auto fluids = sim::sampleFluids<true>(world, boundingBox());
    touchingWater = fluids[0].height > 0;
    if (touchingWater)
      fallDistance = 0;
    fluids[0].push(deltaMovement, 0.014);
    fluids[1].push(deltaMovement, world.fastLava() ? 0.007 : 0.0023333333333333335);
    return {fluids[0].height, fluids[1].height};
  }

  // No movement input is generated here. Momentum, currents and collision
  // responses also apply to mobs without a controller.
  template <class W> void travelMob(W &world, FluidDepths depths) {
    const double gravity = sim::living::gravity(mob->gravity, noGravity);
    const bool falling = deltaMovement.y <= 0.0;
    const double oldY = position.y;
    if (depths.water > 0.0 || depths.lava > 0.0) {
      if (depths.water > 0.0) {
        const auto travel = sim::living::water(
            onGround, 0.0f, mob->waterMovementEfficiency);
        move(world, deltaMovement);
        deltaMovement = travel.finish(deltaMovement, gravity, falling, false);
      } else {
        move(world, deltaMovement);
        deltaMovement = sim::living::finishLava(
            deltaMovement, gravity, falling, false,
            depths.lava <= (eyeHeightVal < 0.4 ? 0.0 : 0.4));
      }
      sim::living::jumpOutOfFluid(
          deltaMovement, horizontalCollision, position.y, oldY,
          [&](double x, double y, double z) {
            const auto box = boundingBox().move(x, y, z);
            return world.noCollision(box) && !world.containsAnyLiquid(box);
          });
    } else {
      const float friction = onGround
          ? blockMetadata(world.getBlock(onPos(world, 0.500001f))).friction
          : 1.0f;
      const auto travel = sim::living::air(onGround, friction, 0.0f);
      move(world, deltaMovement);
      deltaMovement = travel.finish(deltaMovement, gravity);
    }
  }

  template <class W> void tryToMergeItem(W &world, GridEntity &other) {
    if (!other.isItemMergable())
      return;
    const auto target = mergeItemStacks(
        ItemMergeView{itemStack, pickupDelay, itemAge},
        ItemMergeView{other.itemStack, other.pickupDelay, other.itemAge},
        itemOwner == other.itemOwner);
    if (target == MergeTarget::None)
      return;
    auto &from = target == MergeTarget::First ? other : *this;
    if (from.itemStack.count <= 0) {
      from.discard();
      if constexpr (requires { world.markEntityRemoved(); })
        world.markEntityRemoved();
    }
  }

  template <class W> void mergeItemWithNeighbours(W &world) {
    if (!isItemMergable())
      return;
    const Aabb box = boundingBox().inflate(0.5, 0.0, 0.5);
    for (GridEntity *entity : world.entitiesIn(box)) {
      if (!entity || entity == this || !entity->isItemEntity() ||
          !entity->isItemMergable()) {
        continue;
      }
      tryToMergeItem(world, *entity);
      if (removed)
        break;
    }
  }

  template <class W> void tickItem(W &world) {
    struct Hooks {
      W &w;
      GridEntity &self;
      bool isItemEmpty() const noexcept { return self.itemStack.empty(); }
      void discard() { self.discard(); }
      FluidDepths depths{};
      void baseTick() {
        ++self.tickCount;
        depths = self.updateFluidInteraction(w);
        if (self.position.y < static_cast<double>(w.minY() - 64))
          self.discard();
      }
      bool isRemoved() const noexcept { return self.removed; }
      int &pickupDelay() noexcept { return self.pickupDelay; }
      Vec3 captureOldPosition() noexcept {
        self.oldPosition = self.position;
        return self.oldPosition;
      }
      FluidDepths fluidDepths() const { return depths; }
      bool isNoGravity() const noexcept { return self.noGravity; }
      Vec3 &deltaMovement() noexcept { return self.deltaMovement; }
      bool refreshNoPhysics() {
        self.noPhysics =
            self.hasBlockCollision(w, self.boundingBox().deflate(1.0e-7));
        return self.noPhysics;
      }
      void pushOutOfBlocks() { self.pushOutOfBlocks(w); }
      bool isOnGround() const noexcept { return self.onGround; }
      int tickCount() const noexcept { return self.tickCount; }
      int entityId() const noexcept { return self.id; }
      void applyEffectsFromBlocksForLastMovements() {
        self.applyEffectsFromBlocks(w);
      }
      void move(const Vec3 &m) { self.move(w, m); }
      Vec3 position() const noexcept { return self.position; }
      void onPositionMoved(const Vec3 &) noexcept {}
      void applyEffectsFromBlocks() { self.applyEffectsFromBlocks(w); }
      double groundFriction() const {
        const Pos below = self.onPos(w, 0.999999f);
        return static_cast<double>(blockMetadata(w.getBlock(below)).friction);
      }
      bool isMergable() const noexcept { return self.isItemMergable(); }
      void mergeWithNeighbours() { self.mergeItemWithNeighbours(w); }
      int &age() noexcept { return self.itemAge; }
      void updateFluidInteraction() { self.updateFluidInteraction(w); }
    };
    static_assert(ItemEntityStepHooks<Hooks>);
    stepItemEntity(Hooks{world, *this});
    firstTick = false;
  }

  template <class W> void tick(W &world) {
    oldPosition = position;
    oldYaw = yaw;
    switch (kind) {
    case GridEntityKind::Minecart:
      tickMinecart(world);
      break;
    case GridEntityKind::PrimedTnt:
      tickPrimedTnt(world);
      break;
    case GridEntityKind::FallingBlock:
      tickFallingBlock(world);
      break;
    case GridEntityKind::Item:
      tickItem(world);
      break;
    case GridEntityKind::ChestBoat: {
      // Passive hull for cargo previews. No steering, passengers' input
      // or paddling model. Resolve movement against actual grid collisions.
      ++tickCount;
      const auto p=blockPosition();
      const auto f=fluidStateOf(world.getBlock(p));
      const bool wet=f.getType().isSame(Fluids::water());
      if (wet) {
        const double level=p.y+f.getOwnHeight();
        deltaMovement.y=deltaMovement.y*.75+(level-position.y-.2)*.12;
      } else if (!noGravity)
        deltaMovement.y-=.04;
      move(world,deltaMovement);
      const double drag=onGround?.5:.9;
      deltaMovement.x*=drag;
      deltaMovement.z*=drag;
      break;
    }
    case GridEntityKind::Mob:
      ++tickCount;
      world.tickProjectionMob(*this);
      break;
    case GridEntityKind::Projectile:
      world.tickProjectile(*this);
      break;
    }
  }
};

struct GridEntitySpatialTraits {
  static void bindSlot(GridEntity &entity, std::uint64_t sectionKey,
                       GridEntityBucket *bucket,
                       std::uint32_t index) noexcept {
    entity.spatialSectionKey = sectionKey;
    entity.spatialBucket = bucket;
    entity.spatialSlotIndex = index;
  }

  static void updateSlotIndex(GridEntity &entity,
                              std::uint32_t index) noexcept {
    entity.spatialSlotIndex = index;
  }

  static void clearSlotIfMatches(GridEntity &entity,
                                 const GridEntityBucket *bucket) noexcept {
    if (entity.spatialBucket == bucket) {
      entity.spatialBucket = nullptr;
      entity.spatialSlotIndex = GridEntity::kInvalidSlotIndex;
    }
  }

  static void clearSlot(GridEntity &entity) noexcept {
    entity.spatialBucket = nullptr;
    entity.spatialSlotIndex = GridEntity::kInvalidSlotIndex;
  }

  static std::uint32_t slotIndex(const GridEntity &entity) noexcept {
    return entity.spatialSlotIndex;
  }

  static EntitySpatialState captureState(const GridEntity &entity) noexcept {
    EntitySpatialState state{};
    state.bounds = entity.boundingBox();
    state.posX = entity.position.x;
    state.posZ = entity.position.z;
    state.isActive = !entity.removed;
    state.isMinecart = entity.isMinecart();
    state.isItem = entity.isItemEntity();
    state.typeId = static_cast<std::uint16_t>(entity.kind);
    return state;
  }
};

// 26.1 `ServerExplosion` 核心（直接读取 `ProjectionWorld` 扁平数组，含全空气快速路径、
// 16x16x16 射线采样、实体暴露率击飞、Fisher-Yates 洗牌与 TNT 连锁引爆）。
template <class W>
inline void explodeGridT(W &world, GridEntity *source, Vec3 center,
                         float radius) {
  if (radius <= 0.0f)
    return;

  // 1. 全空气快速路径：若最大射线可达包围盒内全部是空气且在网格内，跳过 1352 条射线。
  const double maxDisp = (explosion::airStepEstimate(radius) + 1.0) * 0.3;
  const int rMinX = static_cast<int>(std::floor(center.x - maxDisp));
  const int rMaxX = static_cast<int>(std::floor(center.x + maxDisp));
  const int rMinY = static_cast<int>(std::floor(center.y - maxDisp));
  const int rMaxY = static_cast<int>(std::floor(center.y + maxDisp));
  const int rMinZ = static_cast<int>(std::floor(center.z - maxDisp));
  const int rMaxZ = static_cast<int>(std::floor(center.z + maxDisp));

  bool allAir = true;
  for (int x = rMinX; x <= rMaxX && allAir; ++x) {
    for (int z = rMinZ; z <= rMaxZ && allAir; ++z) {
      for (int y = rMinY; y <= rMaxY; ++y) {
        if (!world.getBlock({x, y, z}).isAir()) {
          allAir = false;
          break;
        }
      }
    }
  }

  std::vector<Pos> toBlow;
  if (!allAir) {
    toBlow.reserve(128);
    for (const auto &step : explosion::explosionSteps()) {
      explosion::Ray ray(center, step, radius, world.random.nextFloat());
      while (ray.power > 0.0f) {
        const Pos bp{static_cast<int>(std::floor(ray.position.x)),
                     static_cast<int>(std::floor(ray.position.y)),
                     static_cast<int>(std::floor(ray.position.z))};
        if (!world.inBounds(bp))
          break;
        const BlockState state = world.getBlock(bp);
        if (!state.isAir()) {
          const bool protectedRail = source && source->cartKind == GridCartKind::Tnt &&
              source->fuse >= 0 && (isRailBlock(state) ||
                                    isRailBlock(world.getBlock(bp.relative(Direction::Up))));
          const float resistance = protectedRail ? 0.0f :
              explosion::defaultResistance(state, explosion::hasFluid(state));
          ray.power -= explosion::resistanceLoss(resistance);
          if (!protectedRail && ray.power > 0.0f)
            toBlow.push_back(bp);
        }
        ray.advance();
      }
    }
    std::sort(toBlow.begin(), toBlow.end());
    toBlow.erase(std::unique(toBlow.begin(), toBlow.end()), toBlow.end());
  } else {
    // 即使全空气，仍推进与射线数等价的随机数流（1352 次 nextFloat）以保持 RNG
    // 同步。
    for (std::size_t i = 0; i < explosion::kRayCount; ++i)
      (void)world.random.nextFloat();
  }

  // Entity exposure can extend beyond the block destruction radius. Only
  // skip clipping if the entire sample box lies inside the scanned air box.
  auto exposureAt = [&](const GridEntity &entity) {
    const explosion::ExposureSamples samples(entity.boundingBox());
    const auto &bb = samples.bb;
    if (allAir && bb.minX > rMinX && bb.minY > rMinY && bb.minZ > rMinZ &&
        bb.maxX + samples.xOffset < rMaxX + 1.0 && bb.maxY < rMaxY + 1.0 &&
        bb.maxZ + samples.zOffset < rMaxZ + 1.0)
      return 1.0;
    VoxelShape scratch;
    return samples.visibleFraction([&](Vec3 from) {
      return explosion::traverseSegment(from, center, [&](int x, int y, int z) {
        const Pos p{x, y, z};
        const auto id = world.blockStateIdAt(p);
        if (id == 0)
          return false;
        for (const auto &part : world.collisionShapeAt(p, id, scratch)) {
          if (rayBox(from, center, GridEntity::toWorldShapeBox(p, part)))
            return true;
        }
        return false;
      });
    });
  };
  auto affect = [&](GridEntity *entity, double dist, double diameter) {
    const auto impact =
        explosion::entityImpact(dist, exposureAt(*entity), diameter);
    if (entity->isMinecart() &&
        sim::applyVehicleDamage(*entity, impact.damage)) {
      if (entity->cartKind == GridCartKind::Tnt && world.rules.tntExplodes) {
        if (entity->fuse < 0)
          entity->fuse = world.random.nextInt(20) + world.random.nextInt(20);
      } else {
        if (world.rules.entityDrops) {
          if (entity->cargo)
            for (auto &stack : entity->cargo->items)
              if (!stack.empty())
                world.dropItemStackScattered(entity->blockPosition(),
                                             std::move(stack));
          world.spawnItemAt(entity->position, ItemStack(entity->cartItem()));
        }
        entity->discard();
      }
    } else if (entity->isItemEntity() &&
               sim::canDamageItem(entity->itemStack,
                                  sim::matchesExplosionDamage)) {
      entity->itemHealth =
          sim::itemHealthAfterDamage(entity->itemHealth, impact.damage);
      if (entity->itemHealth <= 0) {
        sim::spillDestroyedItem(entity->itemStack, [&](const ItemStack &inner) {
          world.spawnItemAt(entity->position, inner, false);
        });
        entity->discard();
      }
    }
    if (entity->removed) {
      world.markEntityRemoved();
      return;
    }
    const Vec3 origin = entity->kind == GridEntityKind::PrimedTnt
                            ? entity->position
                            : entity->eyePosition();
    entity->push((origin - center).normalize() * impact.power);
  };
  explosion::visitTargets(world, source, center, radius, affect);

  // 3. 方块破坏与 TNT 连锁引爆（ServerExplosion.interactWithBlocks）
  if (!toBlow.empty()) {
    for (std::size_t i = toBlow.size(); i > 1; --i) {
      const int swapTo = world.random.nextInt(static_cast<int>(i));
      std::swap(toBlow[i - 1], toBlow[static_cast<std::size_t>(swapTo)]);
    }
    for (const Pos bp : toBlow) {
      const BlockState state = world.getBlock(bp);
      if (state.isAir())
        continue;
      if (state.is(Blocks::TNT)) {
        world.setBlock(bp, airState(), 3);
        if (world.rules.tntExplodes) {
          const Vec3 motion = initialTntMotion(world.random);
          const int fuse = chainedTntFuse(world.random, 80);
          world.addGridEntity(GridEntity::makePrimedTnt(
              {bp.x + 0.5, static_cast<double>(bp.y), bp.z + 0.5}, motion,
              fuse));
        }
      } else {
        world.setBlock(bp, airState(), 3);
      }
    }
  }
}

} // namespace tuff
