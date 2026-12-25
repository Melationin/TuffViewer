#pragma once
// Projection-only dispenser extension. Include after grid_entities.hpp.
// Source basis: 26.1 ProjectileDispenseBehavior, ProjectileItem.DispenseConfig,
// Projectile.getMovementToShoot, FireChargeItem, AbstractHurtingProjectile,
// AbstractArrow, ThrowableProjectile, SmallFireball, DispenseItemBehavior.
// No World/tuff_core/player/Mob dependencies.
//
// TODO compatibility boundaries: entity hit/damage/deflection, projectile block
// callbacks (bell/TNT), portal transfer, bubble columns, block
// effects, enchantments and arrow pickup/effect expiration are not implemented.
// Flight + collider block impacts below are a bounded projection subset, NOT
// full vanilla projectile equivalence. Spread/fall RNG uses the host RNG;
// vanilla Projectile owns a separate RNG. Sounds/particles use host traits.
//
// TODO unsupported items return nullopt for the core's existing fallback:
// eggs (Mob hatch), XP bottles (orbs), splash/lingering potions
// (effects/cloud), wind charges (wind burst), rockets, boats, equipment, spawn
// eggs, bone meal, shears/beehives, bottles and solid/mob buckets. Ender pearls
// and tridents deliberately are NOT dispenser projectiles in vanilla.
#include "tuff/simulation/containers/dispenser_core.hpp"
#include "tuff/simulation/grid_entities.hpp"
#include "tuff/simulation/redstone/controls_core.hpp"
#include "tuff/world/block/copper_family.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace tuff::sim {
namespace projection_dispense_detail {
inline bool arrow(const ItemStack &s) {
  return s.is(Items::ARROW) || s.is(Items::TIPPED_ARROW) ||
         s.is(Items::SPECTRAL_ARROW);
}
inline ItemStack consume(ItemStack stack) {
  if (--stack.count <= 0)
    return {};
  return stack;
}
template <class W> void sound(W &w, Pos p, Direction d, int event) {
  dispenser_detail::emitDispenseEvents<W, ContainerWorldTraits<W>>(w, p, d,
                                                                   event);
}
template <class W> double triangle(W &w, double mean, double spread) {
  return mean + spread * (w.random.nextDouble() - w.random.nextDouble());
}
struct Hit {
  double fraction = 1.0;
  Pos pos{};
  Direction face = Direction::Up;
};
// AABB entry faces with vanilla's 1e-7 tolerance; nearest of every shape part.
// Ray endpoints are points, not expanded entity bounding boxes.
inline void clipBox(const Aabb &b, Vec3 from, Vec3 delta, Pos p, Hit &hit) {
  auto plane = [&](double da, double db, double dc, double a, double lb,
                   double hb, double lc, double hc, double fa, double fb,
                   double fc, Direction face) {
    const double t = (a - fa) / da, v = fb + t * db, u = fc + t * dc;
    if (t > 0 && t < hit.fraction && lb - 1e-7 < v && v < hb + 1e-7 &&
        lc - 1e-7 < u && u < hc + 1e-7)
      hit = {t, p, face};
  };
  if (delta.x > 1e-7)
    plane(delta.x, delta.y, delta.z, b.minX, b.minY, b.maxY, b.minZ, b.maxZ,
          from.x, from.y, from.z, Direction::West);
  else if (delta.x < -1e-7)
    plane(delta.x, delta.y, delta.z, b.maxX, b.minY, b.maxY, b.minZ, b.maxZ,
          from.x, from.y, from.z, Direction::East);
  if (delta.y > 1e-7)
    plane(delta.y, delta.z, delta.x, b.minY, b.minZ, b.maxZ, b.minX, b.maxX,
          from.y, from.z, from.x, Direction::Down);
  else if (delta.y < -1e-7)
    plane(delta.y, delta.z, delta.x, b.maxY, b.minZ, b.maxZ, b.minX, b.maxX,
          from.y, from.z, from.x, Direction::Up);
  if (delta.z > 1e-7)
    plane(delta.z, delta.x, delta.y, b.minZ, b.minX, b.maxX, b.minY, b.maxY,
          from.z, from.x, from.y, Direction::North);
  else if (delta.z < -1e-7)
    plane(delta.z, delta.x, delta.y, b.maxZ, b.minX, b.maxX, b.minY, b.maxY,
          from.z, from.x, from.y, Direction::South);
}
template <class W> std::optional<Hit> clip(W &w, Vec3 from, Vec3 motion) {
  Hit closest;
  VoxelShape scratch;
  // Padding retains overhanging shapes (fences/walls) outside the ray cell.
  // TODO replace volume traversal with ordered DDA + overhang candidates when
  // long/high-speed projectile support is needed; current path is exact for
  // collider boxes inspected, but block tie ordering isn't vanilla DDA order.
  const auto to = from + motion;
  for (int x = collisionFloorToInt(std::min(from.x, to.x)) - 1;
       x <= collisionFloorToInt(std::max(from.x, to.x)) + 1; ++x)
    for (int y = collisionFloorToInt(std::min(from.y, to.y)) - 1;
         y <= collisionFloorToInt(std::max(from.y, to.y)) + 1; ++y)
      for (int z = collisionFloorToInt(std::min(from.z, to.z)) - 1;
           z <= collisionFloorToInt(std::max(from.z, to.z)) + 1; ++z) {
        const Pos p{x, y, z};
        if (!w.isLoaded(p))
          continue;
        for (const auto &part :
             w.collisionShapeAt(p, w.blockStateIdAt(p), scratch)) {
          const auto sb = GridEntity::toWorldShapeBox(p, part);
          const Aabb box{sb.x0, sb.y0, sb.z0, sb.x1, sb.y1, sb.z1};
          const Vec3 probe = from + motion * 0.001;
          if (box.contains(probe) && closest.fraction > 0.001) {
            const double ax = std::abs(motion.x), ay = std::abs(motion.y),
                         az = std::abs(motion.z);
            const Direction face =
                ay > ax && ay > az
                    ? (motion.y > 0 ? Direction::Down : Direction::Up)
                : az > ax ? (motion.z > 0 ? Direction::North : Direction::South)
                          : (motion.x > 0 ? Direction::West : Direction::East);
            closest = {0.001, p, face};
          } else
            clipBox(box, from, motion, p, closest);
        }
      }
  if (closest.fraction < 1.0)
    return closest;
  return std::nullopt;
}
template <class W> bool embedded(W &w, const GridEntity &e) {
  const auto p = e.position;
  const Aabb box{p.x - .06, p.y - .06, p.z - .06,
                 p.x + .06, p.y + .06, p.z + .06};
  VoxelShape scratch;
  for (int x = collisionFloorToInt(box.minX) - 1;
       x <= collisionFloorToInt(box.maxX) + 1; ++x)
    for (int y = collisionFloorToInt(box.minY) - 1;
         y <= collisionFloorToInt(box.maxY) + 1; ++y)
      for (int z = collisionFloorToInt(box.minZ) - 1;
           z <= collisionFloorToInt(box.maxZ) + 1; ++z) {
        const Pos bp{x, y, z};
        if (!w.isLoaded(bp))
          continue;
        for (const auto &part :
             w.collisionShapeAt(bp, w.blockStateIdAt(bp), scratch))
          if (GridEntity::shapeIntersectsAabb(
                  GridEntity::toWorldShapeBox(bp, part), box))
            return true;
      }
  return false;
}
} // namespace projection_dispense_detail

template <class W>
std::optional<ItemStack>
dispenseProjectionItem(W &world, Pos pos, const BlockState &state,
                       Direction facing, const Item &item,
                       const ItemStack &stack) {
  using namespace projection_dispense_detail;
  (void)state;
  if (stack.empty() || stack.item() != &item)
    return std::nullopt;
  const Pos target = pos.relative(facing);
  if (stack.is(Items::HONEYCOMB) && world.isLoaded(target)) {
    const auto old = world.getBlock(target);
    if (const Block *waxed = copperWaxed(old.block())) {
      auto next = waxed->defaultState();
      for (const auto &[key, value] : old.properties())
        next = next.with(key, value);
      world.setBlock(target, next, 11);
      // TODO host wax level event 3003; no visual/game-event facade required.
      sound(world, pos, facing, 1000);
      return consume(stack);
    }
    return std::nullopt;
  }
  if (stack.is(Items::GLOWSTONE) && world.isLoaded(target)) {
    const auto old = world.getBlock(target);
    if (!old.is(Blocks::RESPAWN_ANCHOR))
      return std::nullopt;
    const int charges = propertyValue(old, PropertyKind::Charges, 0);
    if (charges >= 4) {
      sound(world, pos, facing, 1001);
      return stack;
    }
    world.setBlock(
        target,
        old.with(PropertyKind::Charges, static_cast<std::uint8_t>(charges + 1)),
        3);
    // TODO anchor sound + BLOCK_CHANGE game event when projection exposes it.
    sound(world, pos, facing, 1000);
    return consume(stack);
  }
  const bool isArrow = arrow(stack), fire = stack.is(Items::FIRE_CHARGE);
  if (!isArrow && !fire && !stack.is(Items::SNOWBALL))
    return std::nullopt;
  const Pos step = Pos{}.relative(facing);
  const double offset = fire ? 1.0 : 0.7;
  const Vec3 spawn{pos.x + .5 + step.x * offset,
                   pos.y + .5 + (fire ? 0 : .1) + step.y * offset,
                   pos.z + .5 + step.z * offset};
  if (fire) {
    // FireChargeItem.asProjectile consumes level RNG before entity shoot
    // overwrites directional movement; preserve these six draws.
    (void)triangle(world, step.x, .11485000000000001);
    (void)triangle(world, step.y, .11485000000000001);
    (void)triangle(world, step.z, .11485000000000001);
  }
  const float uncertainty = fire ? 6.6666665f : 6.0f,
              power = fire ? 1.0f : 1.1f;
  const double spread = .0172275 * uncertainty;
  const Vec3 motion{triangle(world, step.x, spread) * power,
                    triangle(world, step.y, spread) * power,
                    triangle(world, step.z, spread) * power};
  auto single = stack;
  single.count = 1;
  auto entity = GridEntity::makeProjectile(spawn, std::move(single), motion);
  world.addGridEntity(std::move(entity));
  sound(world, pos, facing, fire ? 1018 : 1002);
  return consume(stack);
}

template <class W> void tickProjectionProjectile(W &world, GridEntity &e) {
  using namespace projection_dispense_detail;
  if (e.removed)
    return;
  const bool isArrow = arrow(e.itemStack),
             fire = e.itemStack.is(Items::FIRE_CHARGE);
  // Unknown projectile kinds must not silently acquire snowball physics.
  if (!isArrow && !fire && !e.itemStack.is(Items::SNOWBALL))
    return;
  e.oldPosition = e.position;
  ++e.tickCount;
  e.firstTick = false;
  // Finite projection boundary: discard on exit rather than retain unloaded
  // projectiles indefinitely. TODO real chunk-ticket/portal lifecycle.
  if (!world.isLoaded(e.blockPosition())) {
    e.discard();
    return;
  }
  if (isArrow && e.projectileInGround) {
    if (world.getBlock(e.projectileHitBlock) != e.projectileHitState &&
        !embedded(world, e)) {
      e.projectileInGround = false;
      e.projectileLife = 0;
      e.deltaMovement.x *= world.random.nextFloat() * .2f;
      e.deltaMovement.y *= world.random.nextFloat() * .2f;
      e.deltaMovement.z *= world.random.nextFloat() * .2f;
    } else if (++e.projectileLife >= 1200)
      e.discard();
    return;
  }
  e.touchingWater = sampleFluids<false>(world, e.boundingBox())[0].height > 0;
  Vec3 movement = e.deltaMovement;
  if (fire) {
    movement = (movement + movement.normalize() * .1) *
               static_cast<double>(e.touchingWater ? .8f : .95f);
    e.deltaMovement = movement;
  } else if (!isArrow) {
    if (!e.noGravity)
      e.deltaMovement.y -= .03;
    e.deltaMovement =
        e.deltaMovement * static_cast<double>(e.touchingWater ? .8f : .99f);
    movement = e.deltaMovement;
  }
  const auto hit =
      e.noPhysics ? std::optional<Hit>{} : clip(world, e.position, movement);
  e.setPos(e.position + movement * (hit ? hit->fraction : 1.0));
  if (hit) {
    const auto state = world.getBlock(hit->pos);
    if (state.is(Blocks::TARGET) &&
        !world.hasScheduledTick(hit->pos, state.block())) {
      const auto distance = [](double v) {
        return std::abs(v - std::floor(v) - 0.5);
      };
      const auto face = hit->face;
      const double x = distance(e.position.x), y = distance(e.position.y),
                   z = distance(e.position.z);
      const double d = face == Direction::Up || face == Direction::Down
                           ? std::max(x, z)
                       : face == Direction::North || face == Direction::South
                           ? std::max(x, y)
                           : std::max(y, z);
      const int signal =
          std::max(1, static_cast<int>(std::ceil((1.0 - 2.0 * d) * 15.0)));
      redstone_sim::targetHitT(world, hit->pos, state, signal,
                               isArrow ? 20 : 8);
    }
    if (fire) {
      const Pos firePos = hit->pos.relative(hit->face);
      if (world.isLoaded(firePos) && world.getBlock(firePos).isAir())
        world.setBlock(firePos, fire_sim::firePlacementStateT(world, firePos),
                       3);
      e.discard();
    } else if (isArrow) {
      auto sign = [](double v) { return v > 0 ? 1.0 : v < 0 ? -1.0 : 0.0; };
      e.setPos(e.position -
               Vec3{sign(movement.x), sign(movement.y), sign(movement.z)} *
                   static_cast<double>(.05f));
      e.deltaMovement = {};
      e.projectileInGround = true;
      e.projectileLife = 0;
      e.projectileHitBlock = hit->pos;
      e.projectileHitState = world.getBlock(hit->pos);
    } else
      e.discard();
  }
  if (isArrow && !e.projectileInGround) {
    e.deltaMovement =
        e.deltaMovement * static_cast<double>(e.touchingWater ? .6f : .99f);
    if (!e.noGravity && !e.noPhysics)
      e.deltaMovement.y -= .05;
  }
}
} // namespace tuff::sim
