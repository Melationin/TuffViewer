#pragma once
// Include after grid_entities.hpp, with GridMob/GridMobKind already defined.
// Lightweight panic/summoning only; no World, Brain, navigation or movement.
// W: gameTime(), gridEntities(), getBlock(), isLoaded(), hasTag(),
// isSignalSource(), blockStateIdAt(), collisionShapeAt(), random.nextInt(),
// addGridEntity(). Entity addresses must remain stable across insertion.
// 26.1 references: VillagerPanicTrigger, Villager.spawnGolemIfNeeded,
// SpawnUtil.LEGACY_IRON_GOLEM, IronGolem.checkSpawnObstruction.
// Deliberate projection limits: LOS/panic and golem detection are sampled at
// the 100GT summon boundary, not randomly staggered 20/200GT Brain sensors.
// No hurt-memory panic, gossip summoning, sleeping AI or random spawn bonuses.
// Shapes use the host's collision reader (no entity-context shape API).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace tuff {

struct ProjectionGolem {
private:
  static Pos blockPos(Vec3 p) {
    return {static_cast<int>(std::floor(p.x)),
            static_cast<int>(std::floor(p.y)),
            static_cast<int>(std::floor(p.z))};
  }

  // Exact union coverage of the unit cube, not just its bounding box/faces.
  static bool fullCube(const VoxelShape &shape) {
    if (shape.empty())
      return false;
    std::vector<double> xs{0, 16}, ys{0, 16}, zs{0, 16};
    auto cut = [](auto &v, double n) {
      if (n > 0 && n < 16)
        v.push_back(n);
    };
    for (const auto &b : shape) {
      if (b.x0 <= 0 && b.y0 <= 0 && b.z0 <= 0 && b.x1 >= 16 && b.y1 >= 16 &&
          b.z1 >= 16)
        return true;
      cut(xs, b.x0);
      cut(xs, b.x1);
      cut(ys, b.y0);
      cut(ys, b.y1);
      cut(zs, b.z0);
      cut(zs, b.z1);
    }
    for (auto *v : {&xs, &ys, &zs}) {
      std::sort(v->begin(), v->end());
      v->erase(std::unique(v->begin(), v->end()), v->end());
    }
    for (std::size_t x = 1; x < xs.size(); ++x)
      for (std::size_t y = 1; y < ys.size(); ++y)
        for (std::size_t z = 1; z < zs.size(); ++z) {
          const double xx = (xs[x - 1] + xs[x]) / 2;
          const double yy = (ys[y - 1] + ys[y]) / 2;
          const double zz = (zs[z - 1] + zs[z]) / 2;
          bool covered = false;
          for (const auto &b : shape)
            if (xx >= b.x0 && xx <= b.x1 && yy >= b.y0 && yy <= b.y1 &&
                zz >= b.z0 && zz <= b.z1) {
              covered = true;
              break;
            }
          if (!covered)
            return false;
        }
    return true;
  }

  template <class W> static bool emptySpawn(W &w, Pos p, bool ignoreFluid) {
    if (!w.isLoaded(p))
      return false;
    const auto s = w.getBlock(p);
    VoxelShape scratch;
    if (fullCube(w.collisionShapeAt(p, s.id(), scratch)) ||
        w.isSignalSource(s) || (!ignoreFluid && !fluidStateOf(s).isEmpty()) ||
        w.hasTag(s, BlockTag::PreventMobSpawningInside))
      return false;
    // EntityType.IRON_GOLEM is not fire immune and has no dangerous-block
    // exemptions. Feet fluid alone is ignored; lava remains dangerous.
    return !(w.hasTag(s, BlockTag::Fire) || s.is(Blocks::LAVA) ||
             s.is(Blocks::MAGMA_BLOCK) || s.is(Blocks::LAVA_CAULDRON) ||
             (w.hasTag(s, BlockTag::Campfires) && s.getView("lit") == "true") ||
             s.is(Blocks::WITHER_ROSE) || s.is(Blocks::SWEET_BERRY_BUSH) ||
             s.is(Blocks::CACTUS) || s.is(Blocks::POWDER_SNOW));
  }

  template <class W> static bool legacyFloor(W &w, Pos p, Pos above) {
    const auto s = w.getBlock(p);
    const auto a = w.getBlock(above);
    const auto &name = s.name();
    if (w.hasTag(s, BlockTag::Leaves) || s.is(Blocks::COBWEB) ||
        s.is(Blocks::CACTUS) || s.is(Blocks::GLASS_PANE) ||
        name.find("_stained_glass") != name.npos || s.is(Blocks::CONDUIT) ||
        s.is(Blocks::ICE) || s.is(Blocks::TNT) || s.is(Blocks::GLOWSTONE) ||
        s.is(Blocks::BEACON) || s.is(Blocks::SEA_LANTERN) ||
        s.is(Blocks::FROSTED_ICE) || s.is(Blocks::TINTED_GLASS) ||
        s.is(Blocks::GLASS))
      return false;
    return (a.isAir() || a.is(Blocks::WATER) || a.is(Blocks::LAVA)) &&
           (blocksMotion(s) || s.is(Blocks::POWDER_SNOW));
  }

  template <class W>
  static bool visible(W &w, const GridEntity &a, const GridEntity &b) {
    const Vec3 from{a.position.x, a.position.y + a.eyeHeightVal, a.position.z};
    const Vec3 to{b.position.x, b.position.y + b.eyeHeightVal, b.position.z};
    VoxelShape scratch;
    // traverseSegment returns true upon a hit, so visibility negates it.
    return !explosion::traverseSegment(from, to, [&](int x, int y, int z) {
      const Pos p{x, y, z};
      if (!w.isLoaded(p))
        return true;
      const auto id = w.blockStateIdAt(p);
      for (const auto &part : w.collisionShapeAt(p, id, scratch))
        if (rayBox(from, to, GridEntity::toWorldShapeBox(p, part)))
          return true;
      return false;
    });
  }

  static bool wants(const GridEntity &e, std::int64_t now) {
    // NoAI stops initiating a summon; it does not remove a nearby villager
    // from the vanilla agreement list or its golem-detected notification.
    return !e.removed && e.mob && e.mob->kind == GridMobKind::Villager &&
           now - e.mob->lastSlept < 24000 && e.mob->golemUntil <= now;
  }

public:
  template <class W> static bool canSpawn(W &w, Pos feet) {
    const Pos below{feet.x, feet.y - 1, feet.z};
    if (!w.isLoaded(below))
      return false;
    VoxelShape scratch;
    const auto s = w.getBlock(below);
    if (!sturdyShape(w.collisionShapeAt(below, s.id(), scratch), Direction::Up,
                     SupportType::Full))
      return false;
    if (!emptySpawn(w, {feet.x, feet.y + 1, feet.z}, false) ||
        !emptySpawn(w, {feet.x, feet.y + 2, feet.z}, false) ||
        !emptySpawn(w, feet, true))
      return false;
    const double half = static_cast<double>(1.4F) / 2;
    const double x = feet.x + 0.5, z = feet.z + 0.5;
    const Aabb box{x - half, static_cast<double>(feet.y),        z - half,
                   x + half, feet.y + static_cast<double>(2.7F), z + half};
    // Vanilla's villager call uses checkCollisions=false: the central-column
    // block tests above plus isUnobstructed, not a full block-AABB veto.
    // Projection entities have no blocksBuilding flag: model mobs, TNT and
    // falling blocks as blockers; dropped items/projectiles/carts do not veto.
    for (const auto &ptr : w.gridEntities()) {
      if (!ptr || ptr->removed || ptr->noPhysics)
        continue;
      if ((ptr->mob || ptr->kind == GridEntityKind::PrimedTnt ||
           ptr->kind == GridEntityKind::FallingBlock) &&
          box.intersects(ptr->boundingBox()))
        return false;
    }
    return true;
  }

  template <class W> static void tick(W &w, GridEntity &e) {
    if (e.removed || !e.mob || e.mob->noAi ||
        e.mob->kind != GridMobKind::Villager)
      return;
    const std::int64_t now = w.gameTime();
    if (now % 100 != 0)
      return;
    // Unoccluded golem presence is not required by GolemSensor.
    const Aabb sensorBox = e.boundingBox().inflate(16, 16, 16);
    bool hostile = false;
    for (const auto &ptr : w.gridEntities()) {
      if (!ptr || ptr->removed || !ptr->mob || ptr.get() == &e)
        continue;
      if (ptr->mob->kind == GridMobKind::IronGolem &&
          sensorBox.intersects(ptr->boundingBox()))
        e.mob->golemUntil = now + 599;
      if (ptr->mob->kind == GridMobKind::Zombie &&
          (ptr->position - e.position).lengthSqr() <= 64 && visible(w, e, *ptr))
        hostile = true; // NoAI zombies still frighten villagers.
    }
    if (!hostile || !wants(e, now))
      return;
    const Aabb groupBox = e.boundingBox().inflate(10, 10, 10);
    std::vector<GridEntity *> group;
    int agree = 0;
    for (const auto &ptr : w.gridEntities()) {
      if (!ptr || ptr->removed || !ptr->mob ||
          ptr->mob->kind != GridMobKind::Villager ||
          !groupBox.intersects(ptr->boundingBox()))
        continue;
      group.push_back(ptr.get());
      if (wants(*ptr, now))
        ++agree;
    }
    if (agree < 3)
      return;
    const Pos start = blockPos(e.position);
    for (int attempt = 0; attempt < 10; ++attempt) {
      const int x = start.x + w.random.nextInt(17) - 8;
      const int z = start.z + w.random.nextInt(17) - 8;
      Pos above{x, start.y + 6, z};
      if (!w.isLoaded(above))
        continue;
      for (int y = start.y + 5; y >= start.y - 7; --y) {
        const Pos floor{x, y, z};
        if (!w.isLoaded(floor))
          break;
        if (legacyFloor(w, floor, above)) {
          // SpawnUtil stops at the first suitable floor even if obstruction
          // fails, then starts another XZ attempt instead of searching lower.
          if (canSpawn(w, above)) {
            if (w.addGridEntity(GridEntity::makeMob(
                    Vec3{x + 0.5, static_cast<double>(y + 1), z + 0.5},
                    GridMobKind::IronGolem))) {
              for (GridEntity *v : group)
                v->mob->golemUntil = now + 599;
              return; // No iteration survives vector insertion.
            }
          }
          break;
        }
        above = floor;
      }
    }
  }
};

} // namespace tuff
