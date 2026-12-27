#include "tuff/world/chunk/chunk_section.hpp"
#include "tuff/simulation/fixed_grid_world.hpp"
#include "tuff/simulation/litematic_world.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"
#include <cassert>
#include <cmath>
#include <type_traits>

using namespace tuff;
using Grid = ProjectionWorld<32, 32>;
static_assert(std::is_same_v<Grid, FixedGridWorld<32, 32>>);

namespace {
void runtimeDimensions() {
  static_assert(Grid::sizeX() == 32 && Grid::sizeZ() == 32);
  litematicWorld w(67, 19, -3, 6, -48, 25);
  assert(w.originX() == -48 && w.originZ() == 16);
  assert(w.sizeX() == 80 && w.sizeZ() == 32 && w.height() == 384);
  assert(w.minY() == -64 && w.maxY() == 320);
  assert(w.chunks().chunkCount() == 10 && w.chunks().paletteBytes() == 0);
  const auto empty = w.chunks().bytes();
  assert(empty < 10000);
  const Pos last{31, 319, 47};
  const Pos first{-48, -64, 16};
  assert(w.rawSetBlock(last, Blocks::STONE.defaultState()));
  assert(w.rawSetBlock(first, Blocks::GOLD_BLOCK.defaultState()));
  assert(w.chunks().section(239).bits() == 1);
  assert(w.chunks().section(0).bits() == 1);
  assert(w.chunks().bytes() == empty + w.chunks().paletteBytes());
  assert(!w.rawSetBlock({32, 319, 47}, Blocks::AIR.defaultState()));
  assert(!w.inBounds({31, 320, 47}) && !w.inBounds({31, 319, 48}));
  assert(!w.inBounds({-48, -65, 16}) && !w.inBounds({-49, -64, 16}));
  assert(w.getBlock(last).is(Blocks::STONE));
  assert(w.getBlock(first).is(Blocks::GOLD_BLOCK));
  assert(w.blockStateIdAt(last) == Blocks::STONE.defaultState().id());
  assert(w.rawSetBlock(first, Blocks::AIR.defaultState()));
  assert(w.rawSetBlock(last, Blocks::AIR.defaultState()));
  assert(w.chunks().bytes() == empty && w.chunks().paletteBytes() == 0);

  w.trackBlockChanges(true);
  int seen = 0;
  w.drainBlockChanges([&](Pos, auto) { ++seen; });
  assert(!seen);
  w.rawSetBlock(first, Blocks::STONE.defaultState());
  w.rawSetBlock(first, airState());
  w.rawSetBlock(last, Blocks::GOLD_BLOCK.defaultState());
  w.rawSetBlock(last, Blocks::GOLD_BLOCK.defaultState());
  w.drainBlockChanges([&](Pos p, auto id) {
    assert((p == first || p == last) && id == w.blockStateIdAt(p));
    seen += p == first ? 1 : 10;
  });
  assert(seen == 11);
  w.rawSetBlock(last, Blocks::GOLD_BLOCK.defaultState());
  w.drainBlockChanges([&](Pos, auto) { ++seen; });
  assert(seen == 11);
  w.trackBlockChanges(false);
  w.rawSetBlock(last, airState());
  w.drainBlockChanges([&](Pos, auto) { ++seen; });
  assert(seen == 11);

  // A selection crossing the negative chunk boundary loads four columns.
  litematicWorld edges(2, 2, 0, 1, -1, -1);
  assert(edges.chunks().chunkCount() == 4);
  assert(edges.originX() == -16 && edges.originZ() == -16);
  registerStandardBlocksPack(edges.behaviours());
  edges.finalizeBehaviours();
  edges.setBlock({-1, 15, -1}, Blocks::REDSTONE_LAMP.defaultState());
  edges.setBlock({0, 15, -1}, Blocks::REDSTONE_BLOCK.defaultState());
  assert(edges.getBlock({-1, 15, -1}).getView("lit") == "true");
  edges.setBlock({-1, 15, 0}, Blocks::REDSTONE_LAMP.defaultState());
  edges.setBlock({-1, 16, 0}, Blocks::REDSTONE_BLOCK.defaultState());
  assert(edges.getBlock({-1, 15, 0}).getView("lit") == "true");

  // The budget includes metadata and subsequent palette growth. An allocation
  // failure must leave the original section readable.
  litematicWorld limited(16, 16, 0, 1, 0, 0, 1000000, empty / 10);
  try {
    limited.rawSetBlock({0, 0, 0}, Blocks::STONE.defaultState());
    assert(false);
  } catch (const std::length_error &) {
  }
  assert(limited.getBlock({0, 0, 0}).isAir() && limited.chunks().paletteBytes() == 0);

  // Same widths and direct fallback as the full world's BlockSection.
  litematicWorld palette(16, 16, -64, 320);
  for (int i = 0; i < 256; ++i) {
    const auto state = BlockState::fromId(i + 1);
    assert(palette.rawSetBlock({i & 15, -64, i >> 4}, state));
    const auto bits = BlockStateStrategy::minBitsForPaletteSize(i + 2);
    assert(palette.chunks().section(0).bits() == bits);
  }
  for (int i = 0; i < 256; ++i)
    assert(palette.blockStateIdAt({i & 15, -64, i >> 4}) == unsigned(i + 1));
  for (int i = 1; i < 256; ++i)
    palette.rawSetBlock({i & 15, -64, i >> 4}, Blocks::AIR.defaultState());
  palette.compactSections();
  assert(palette.chunks().section(0).bits() == 1);
  assert(palette.blockStateIdAt({0, -64, 0}) == 1);
  for (std::size_t width : {std::size_t{0}, std::size_t(-1)}) {
    try {
      litematicWorld invalid(width, 1, 0, 1);
      assert(false);
    } catch (const std::invalid_argument &) {
    }
  }
}
void init(auto &w) {
  registerStandardBlocksPack(w.behaviours());
  w.finalizeBehaviours();
  w.random.setSeed(26);
}
void run(auto &w, int ticks) {
  for (int i = 0; i < ticks; ++i)
    w.tick();
}
GridEntity *cart(Grid &w, Vec3 pos, GridCartKind type) {
  auto *e = w.addGridEntity(GridEntity::makeMinecart(pos, type));
  e->noGravity = true;
  return e;
}

void testPassiveMotion() {
  litematicWorld w(16, 16, 63, 72);
  init(w);
  assert(!w.simulateMobBehaviors);
  for (int x = 0; x < 16; ++x)
    for (int z = 0; z < 16; ++z)
      w.rawSetBlock({x, 63, z}, Blocks::STONE.defaultState());

  // Same initial state and expected velocities as TUFF entity_precision.
  for (auto floor : {Blocks::STONE.defaultState(), Blocks::ICE.defaultState()}) {
    w.rawSetBlock({4, 63, 3}, floor);
    auto m = GridEntity::makeMob({4.5, 64, 3.5}, GridMobKind::Pig);
    m.onGround = true;
    m.deltaMovement = {0.25, -0.1, 0};
    m.tick(w);
    const float f = floor.is(Blocks::ICE) ? 0.98f : 0.6f;
    assert(m.position.x == 4.75 && m.position.y == 64);
    assert(m.deltaMovement.x == 0.25 * (f * 0.91f));
    assert(m.deltaMovement.y == -0.08 * 0.98f);
  }
  w.rawSetBlock({4, 63, 3}, Blocks::STONE.defaultState());
  for (auto fluid : {Blocks::WATER.defaultState(), Blocks::LAVA.defaultState()}) {
    w.rawSetBlock({4, 65, 3}, fluid);
    auto m = GridEntity::makeMob({4.5, 65, 3.5}, GridMobKind::Pig);
    m.deltaMovement = {0.125, 0, 0};
    m.tick(w);
    const bool water = fluid.is(Blocks::WATER);
    assert(m.deltaMovement.x == 0.125 * (water ? 0.8f : 0.5));
    assert(m.deltaMovement.y == (water ? -0.005 : -0.02));
    auto drop = GridEntity::makeItem({4.5, 65, 3.5}, ItemStack(Items::STONE),
                                     {0.125, 0, 0});
    drop.tick(w);
    assert(drop.deltaMovement.y == double(5.0e-4f) * 0.98);
    assert(drop.deltaMovement.x == 0.125 * (water ? 0.99f : 0.95f) * 0.98f);
  }
  w.rawSetBlock({4, 65, 3}, Blocks::AIR.defaultState());
  auto m = GridEntity::makeMob({4.5, 66, 3.5}, GridMobKind::Pig);
  m.noGravity = true;
  m.deltaMovement = {0.0029, 0, 0.003};
  m.tick(w);
  assert(m.deltaMovement.x == 0 && m.deltaMovement.y == 0);
  assert(m.deltaMovement.z == 0.003 * 0.91f);
  m.mob->noAi = true;
  m.noGravity = false;
  m.deltaMovement = {0.5, -0.5, 0};
  m.tick(w);
  assert(m.position.x == 4.5 && m.position.y == 66);

  auto step = [&](GridMobKind kind) {
    auto e = GridEntity::makeMob({4, 64, 3.5}, kind);
    e.onGround = true;
    e.deltaMovement = {1.125, -0.08, 0};
    e.tick(w);
    return e.position.y;
  };
  w.rawSetBlock({5, 64, 3}, Blocks::STONE_SLAB.defaultState().with("type", "bottom"));
  assert(step(GridMobKind::Pig) == 64.5);
  auto item = GridEntity::makeItem({4, 64, 3.5}, ItemStack(Items::STONE));
  item.onGround = true;
  item.move(w, {1.125, -0.08, 0});
  assert(item.position.y == 64 && item.position.x < 5);
  w.rawSetBlock({5, 64, 3}, Blocks::STONE.defaultState());
  assert(step(GridMobKind::Pig) == 64);
  assert(step(GridMobKind::IronGolem) == 65);
  assert(step(GridMobKind::Mule) == 65);
  w.rawSetBlock({5, 67, 3}, Blocks::STONE.defaultState());
  assert(step(GridMobKind::IronGolem) == 64);
}

void testProjectionFarmMobs() {
  auto floor = [](auto &w) {
    init(w);
    w.simulateMobBehaviors = true;
    for (int x = 0; x < 32; ++x)
      for (int z = 0; z < 32; ++z)
        w.rawSetBlock({x, 63, z}, Blocks::STONE.defaultState());
  };
  for (int water : {0, 1, 2}) {
    litematicWorld w(32, 32, 63, 72);
    floor(w);
    for (int y = 0; y < water; ++y)
      for (int x = 0; x < 32; ++x)
        for (int z = 0; z < 32; ++z)
          w.rawSetBlock({x, 64 + y, z}, Blocks::WATER.defaultState());
    assert(ProjectionGolem::canSpawn(w, {16, 64, 16}) == (water < 2));
    auto *z = w.addGridEntity(
        GridEntity::makeMob({16.5, 64, 19.5}, GridMobKind::Zombie));
    z->mob->noAi = true;
    for (int i = -1; i <= 1; ++i) {
      auto *v = w.addGridEntity(
          GridEntity::makeMob({16.5 + i, 64, 16.5}, GridMobKind::Villager));
      v->mob->lastSlept = 0;
    }
    run(w, 100);
    assert(w.gridEntityCount() == (water < 2 ? 5u : 4u));
    if (water < 2) {
      const auto &g = w.gridEntities().back();
      assert(g->mob && g->mob->kind == GridMobKind::IronGolem);
      assert(g->blockPosition().y == 64);
    }
    run(w, 100);
    assert(w.gridEntityCount() == (water < 2 ? 5u : 4u));
  }
  for (int variant : {0, 1, 2, 3}) {
    litematicWorld w(32, 32, 63, 72);
    floor(w);
    const Pos egg{8, 64, 4};
    w.rawSetBlock(egg, Blocks::TURTLE_EGG.defaultState());
    if (variant == 1)
      w.mobGriefing = false;
    if (variant == 2)
      w.rawSetBlock({8, 66, 4}, Blocks::STONE.defaultState());
    auto *p = w.addGridEntity(GridEntity::makeMob(
        {8.5, 64, 12.5},
        variant == 3 ? GridMobKind::Zombie : GridMobKind::ZombifiedPiglin));
    run(w, 312);
    const bool allowed = variant == 0 || variant == 3;
    assert(w.getBlock(egg).isAir() == allowed);
    if (allowed)
      assert(std::abs(p->position.z - 4.5) < 1.2);
  }
  litematicWorld w(32, 32, 63, 72);
  floor(w);
  auto *p =
      w.addGridEntity(GridEntity::makeMob({2.5, 64, 8.5}, GridMobKind::Pig));
  w.setGameTime(32);
  assert(ProjectionNavigation::moveTo(w, *p, {12, 64, 8}));
  run(w, 2);
  w.setBlock({7, 64, 8}, Blocks::STONE.defaultState(), 3);
  assert(p->mob->lastRepath == 34);
  w.setBlock({7, 65, 8}, Blocks::STONE.defaultState(), 3);
  assert(p->mob->delayed);
  bool detour = false;
  for (int i = 0; i < 120; ++i) {
    w.tick();
    if (w.gameTime()==55) assert(p->mob->lastRepath==55 && !p->mob->delayed);
    if (std::abs(p->position.z - 8.5) > .75)
      detour = true;
    assert(w.noCollision(p->boundingBox()));
  }
  assert(detour && p->position.x > 11.5);
}

void testRailSlopeRequiresConnection() {
  for (const Block *rail : {&Blocks::RAIL, &Blocks::POWERED_RAIL,
                            &Blocks::ACTIVATOR_RAIL, &Blocks::DETECTOR_RAIL}) {
    for (bool crossing : {true, false}) {
      litematicWorld w(16, 16, 63, 67);
      init(w);
      const Pos low{7, 64, 7};
      w.setBlock({7, 63, 7}, Blocks::STONE.defaultState());
      // A high east-west line already has both connections. A single
      // high north-south rail can accept the slope.
      for (int x = 6; x <= 8; ++x) {
        if (!crossing && x != 7)
          continue;
        w.setBlock({x, 64, 6}, Blocks::STONE.defaultState());
        w.setBlock({x, 65, 6}, Blocks::RAIL.defaultState().with(
                                   "shape", crossing ? "east_west" : "north_south"));
      }
      w.setBlock(low, rail->defaultState().with("shape", "north_south"));
      for (int i = 0; i < 5; ++i)
        w.tick();
      const auto shape = w.getBlock(low).getView("shape");
      assert(shape == (crossing ? "north_south" : "ascending_north"));
    }
  }
}

void testDetectorRailInventoryRefresh() {
  for (auto kind : {GridCartKind::Hopper, GridCartKind::Chest}) {
    for (int distance : {1, 2}) {
      litematicWorld w(16, 16, 63, 68);
      init(w);
      const Pos rail{7, 64, 7}, read{7 + distance, 64, 7};
      for (int x = 7; x <= read.x; ++x)
        w.rawSetBlock({x, 63, 7}, Blocks::STONE.defaultState());
      w.setBlock(rail, Blocks::DETECTOR_RAIL.defaultState());
      if (distance == 2)
        w.setBlock({8, 64, 7}, Blocks::STONE.defaultState());
      w.setBlock(read, Blocks::COMPARATOR.defaultState().with("facing", "west"));
      run(w, 6);

      auto *cart = w.addGridEntity(
          GridEntity::makeMinecart({7.5, 64.0625, 7.5}, kind));
      assert(cart && cart->cargo);
      const int signal = kind == GridCartKind::Hopper ? 3 : 1;
      // Vanilla 26.1: entry at GT 1, checks at 21 and 41, comparator +2 GT.
      for (int gt = 1; gt <= 46; ++gt) {
        w.tick();
        assert(poweredOf(w.getBlock(rail)) == (gt < 41));
        assert(w.comparatorOutput(read) == (gt >= 23 && gt < 43 ? signal : 0));
        if (gt == 6) {
          cart->cargo->setItem(0, ItemStack(Items::STONE, 64));
          assert(w.detectorCartSignal(rail) == signal);
        } else if (gt == 26) {
          const auto old = cart->position;
          cart->setPos(7.5, 64.0625, 11.5);
          w.synchronizeEntityAfterMove(*cart, old);
        }
      }
    }
  }
}

void testDispenserWaterloggedSlab() {
  for (bool wet : {false, true}) {
    litematicWorld w(16, 16, 63, 68);
    init(w);
    const Pos source{7, 66, 3}, target{8, 66, 3};
    w.setBlock(source, Blocks::DISPENSER.defaultState().with("facing", "east"));
    w.setBlock(target, Blocks::STONE_SLAB.defaultState().with("type", "bottom")
                           .with("waterlogged", wet ? "true" : "false"));
    w.setContainerItem(source, 0, ItemStack(Items::WATER_BUCKET));
    w.setBlock({6, 66, 3}, Blocks::REDSTONE_BLOCK.defaultState());
    run(w, 4);
    assert(w.getBlock(target).is(Blocks::STONE_SLAB));
    assert(w.getBlock(target).getView("waterlogged") == "true");
    assert(w.containerAt(source)->inv.getItem(0).is(Items::BUCKET));
    assert(w.gridEntityCount() == 0);
  }
}

void testEditedInventoryComparator() {
  for (const Block *block : {&Blocks::CHEST, &Blocks::BARREL, &Blocks::HOPPER}) {
    litematicWorld w(16, 16, 63, 67);
    init(w);
    const Pos source{7, 64, 7}, read{8, 64, 7};
    w.setBlock({8, 63, 7}, Blocks::STONE.defaultState());
    w.setBlock(source, block->defaultState());
    w.setBlock(read, Blocks::COMPARATOR.defaultState().with("facing", "west"));
    run(w, 6);
    w.setContainerItem(source, 0, ItemStack(Items::STONE, 64));
    run(w, 2);
    assert(w.comparatorOutput(read) == (block == &Blocks::HOPPER ? 3 : 1));
    w.setContainerItem(source, 0, {});
    run(w, 2);
    assert(w.comparatorOutput(read) == 0);
  }
}

void sleepAndTransfer() {
  Grid w(0, 32);
  init(w);
  const Pos h{4, 5, 4}, above{4, 6, 4}, below{4, 4, 4};
  w.setBlock(h, Blocks::HOPPER.defaultState());
  w.setBlock(above, Blocks::CHEST.defaultState());
  w.setBlock(below, Blocks::CHEST.defaultState());
  auto *hopper = w.containerAt(h);
  run(w, 50);
  assert(hopper->sleeping && hopper->transferAttempts == 1);
  w.setContainerItem(above, 0, ItemStack(Items::DIAMOND, 1));
  assert(!hopper->sleeping);
  w.tick();
  assert(hopper->inv.getItem(0).is(Items::DIAMOND) &&
         hopper->transferCooldown == 8);
  run(w, 7);
  assert(w.containerAt(below)->inv.isEmpty());
  w.tick();
  assert(w.containerAt(below)->inv.getItem(0).is(Items::DIAMOND));
  run(w, 8);
  assert(hopper->sleeping);
  w.setBlock(above, airState());
  w.tick();
  assert(hopper->sleeping);
  auto *item = w.spawnItemEntity({5.5, 6.2, 4.5}, ItemStack(Items::COAL));
  item->noGravity = true;
  item->setPos(4.5, 6.2, 4.5);
  w.synchronizeEntityAfterMove(*item, {});
  assert(!hopper->sleeping);
  w.tick();
  assert(hopper->inv.getItem(0).is(Items::COAL));
  run(w, 16);
  assert(hopper->sleeping);
  auto prev = w.containerSharedAt(h);
  w.setBlock(h, airState());
  assert(prev->removed && prev->watched.empty());
  w.setBlock(h, Blocks::HOPPER.defaultState());
  w.tick();
  assert(w.containerAt(h)->sleeping);
  w.setBlock({3, 5, 4}, Blocks::REDSTONE_BLOCK.defaultState());
  w.setContainerItem(h, 0, ItemStack(Items::IRON_INGOT));
  w.tick();
  assert(!w.containerAt(h)->inv.isEmpty());
  w.setBlock({3, 5, 4}, airState());
  w.tick();
  assert(w.containerAt(h)->inv.isEmpty());
}

void cooldownOrder() {
  // Side entry prevents the receiving hopper from pulling from the sender.
  for (bool sourceFirst : {false, true}) {
    Grid w(0, 32);
    init(w);
    const Pos source{4, 5, 4}, dest{5, 5, 4}, out{5, 4, 4};
    w.setBlock(out, Blocks::CHEST.defaultState());
    if (!sourceFirst)
      w.setBlock(dest, Blocks::HOPPER.defaultState());
    w.setBlock(source, Blocks::HOPPER.defaultState().with("facing", "east"));
    if (sourceFirst)
      w.setBlock(dest, Blocks::HOPPER.defaultState());
    run(w, 12);
    auto *receiver = w.containerAt(dest);
    assert(receiver->sleeping);
    w.setContainerItem(source, 0, ItemStack(Items::IRON_INGOT));
    w.tick();
    // If receiver ran first, it was assigned 7. Otherwise it received 8
    // and decremented to 7 in its own slot during the same tick.
    assert(receiver->transferCooldown == 7 && !receiver->sleeping);
    assert(receiver->inv.getItem(0).count == 1);
    run(w, 6);
    assert(w.containerAt(out)->inv.isEmpty());
    w.tick();
    assert(w.containerAt(out)->inv.getItem(0).count == 1);
  }
}

void overlappingCarts() {
  Grid w(0, 32);
  init(w);
  const Pos p{6, 7, 6};
  w.setBlock(p, Blocks::HOPPER.defaultState());
  auto *h = w.containerAt(p);
  auto *a = cart(w, {6.5, 8, 6.5}, GridCartKind::Chest);
  auto *b = cart(w, {6.5, 8, 6.5}, GridCartKind::Chest);
  run(w, 5);
  assert(!h->sleeping && h->transferAttempts == 5);
  a->discard();
  w.tick();
  assert(h->sleeping);
  b->cargo->setItem(0, ItemStack(Items::COAL));
  w.tick();
  assert(h->inv.getItem(0).is(Items::COAL));
}

void watchedDoubleChest() {
  Grid w(0, 32);
  init(w);
  const Pos p{5, 5, 5}, above{5, 6, 5};
  const auto left =
      Blocks::CHEST.defaultState().with("type", "left").with("facing", "north");
  const Pos other = sim::chestConnectedPos(above, left);
  w.rawSetBlock(above, left);
  w.rawSetBlock(other, left.with("type", "right"));
  w.ensureContainer(above, sim::ContainerKind::Chest);
  w.ensureContainer(other, sim::ContainerKind::Chest);
  w.setBlock(p, Blocks::HOPPER.defaultState());
  w.tick();
  auto *h = w.containerAt(p);
  assert(h->sleeping);
  w.setContainerItem(other, 0, ItemStack(Items::DIAMOND));
  assert(!h->sleeping);
  w.tick();
  assert(h->inv.getItem(0).is(Items::DIAMOND));
}

// Vanilla 26.1: an ordinary hopper stays enabled. A cart is disabled after GT 1.
// Covering a chest leaves the old outputs visible until a comparator update.
void testChestPullUpdates(bool cart) {
  enum Load { Empty, Incompatible, Full, FitsRight };
  struct Case {
    Load load;
    int left, right;
    bool cover;
    int afterLeft, afterRight;
    int output; // Left and right outputs. A full block hopper skips the pull.
  };
  const Case cases[] = {
      {Empty, 1, 0, false, 0, 0, 0}, {Empty, 2, 0, true, 1, 0, 0},
      {Incompatible, 1, 0, true, 1, 0, 1},
      {Incompatible, 2, 0, true, 2, 0, 1},
      {Full, 1, 0, true, 1, 0, 1},   {Empty, 0, 0, false, 0, 0, 0},
      {Empty, 0, 1, false, 0, 0, 0}, {Full, 1, 1, true, 1, 1, 0},
      {FitsRight, 1, 1, true, 1, 0, 0},
      {Empty, 2, 0, false, 1, 0, 11},
      {Incompatible, 0, 2, true, 0, 2, 10},
      {Empty, 1, 1, false, 1, 0, 11},
  };
  for (const auto &c : cases) {
    litematicWorld w(16, 16, 63, 67);
    init(w);
    const Pos left{7, 65, 7}, right{8, 65, 7};
    const Pos ca{7, 65, 8}, cb{8, 65, 8};
    auto output = [&] {
      return 10 * w.comparatorOutput(ca) + w.comparatorOutput(cb);
    };
    for (int x : {7, 8}) {
      w.setBlock({x, 63, 7}, Blocks::STONE.defaultState());
      w.setBlock({x, 64, 8}, Blocks::STONE.defaultState());
    }
    const auto chest = Blocks::CHEST.defaultState().with("facing", "north");
    w.setBlock(left, chest.with("type", "left"));
    w.setBlock(right, chest.with("type", "right"));
    assert(w.getBlock(left).getView("type") == "left");
    assert(w.getBlock(right).getView("type") == "right");
    const auto &rightItem = c.load == FitsRight ? Items::DIRT : Items::SMOOTH_STONE;
    if (c.left)
      w.setContainerItem(left, 0, ItemStack(Items::SMOOTH_STONE, c.left));
    if (c.right)
      w.setContainerItem(right, 0, ItemStack(rightItem, c.right));
    for (Pos p : {ca, cb})
      w.setBlock(p, Blocks::COMPARATOR.defaultState().with("facing", "north"));
    run(w, 5);
    for (auto state : {Blocks::STONE.defaultState(), Blocks::AIR.defaultState()}) {
      for (Pos p : {ca, cb})
        w.setBlock(p.relative(Direction::Up), state);
      run(w, 3);
    }
    const int initial = c.left || c.right ? 11 : 0;
    assert(output() == initial);
    if (c.cover)
      w.setBlock(left.relative(Direction::Up), Blocks::STONE.defaultState());
    run(w, 4);
    assert(output() == initial);

    const int fill = c.load == Empty ? 0 : (c.load == Full ? 64 : 63);
    const Pos hp{8, 64, 7};
    GridEntity *mc = nullptr;
    if (cart) {
      mc = w.addGridEntity(GridEntity::makeMinecart(
          {8.5, 64.05, 7.5}, GridCartKind::Hopper));
    } else {
      w.setBlock(hp, Blocks::HOPPER.defaultState().with("facing", "down"));
    }
    if (fill) {
      for (int slot = 0; slot < 5; ++slot) {
        const ItemStack stack(Items::DIRT, fill);
        if (mc)
          mc->cargo->setItem(slot, stack);
        else
          w.setContainerItem(hp, slot, stack);
      }
    }
    const int expected = !cart && c.load == Full ? initial : c.output;
    for (int tick = 1; tick <= 6; ++tick) {
      w.tick();
      if (mc)
        mc->hopperEnabled = false;
      assert(output() == (tick < 3 ? initial : expected));
    }
    const auto &a = w.containerAt(left)->inv.getItem(0);
    const auto &b = w.containerAt(right)->inv.getItem(0);
    assert(a.count == c.afterLeft && (a.empty() || a.is(Items::SMOOTH_STONE)));
    assert(b.count == c.afterRight && (b.empty() || b.is(rightItem)));
    const int moved = c.left + c.right - c.afterLeft - c.afterRight;
    for (int slot = 0; slot < 5; ++slot) {
      const auto &stack = mc ? mc->cargo->getItem(slot)
                             : w.containerAt(hp)->inv.getItem(slot);
      assert(stack.count == fill + (slot == 0 ? moved : 0));
      assert(stack.empty() || stack.is(fill ? Items::DIRT : Items::SMOOTH_STONE));
    }
  }
}

// No comparator at first. A comparator placed beside the other chest half
// must wake the hopper even when a conductor separates it from the chest.
void testLateChestComparator() {
  for (int distance : {1, 2}) {
    litematicWorld w(16, 16, 63, 67);
    init(w);
    const Pos left{7, 65, 7}, right{8, 65, 7}, hp{8, 64, 7};
    const Pos read{7, 65, 7 + distance};
    const Pos cover = left.relative(Direction::Up);
    const auto chest = Blocks::CHEST.defaultState().with("facing", "north");
    w.setBlock(left, chest.with("type", "left"));
    w.setBlock(right, chest.with("type", "right"));
    w.setBlock(read.relative(Direction::Down), Blocks::STONE.defaultState());
    if (distance == 2)
      w.setBlock({7, 65, 8}, Blocks::STONE.defaultState());
    w.setBlock(hp, Blocks::HOPPER.defaultState().with("facing", "down"));
    w.setContainerItem(left, 0, ItemStack(Items::STONE, 2));
    for (int i = 0; i < 5; ++i)
      w.setContainerItem(hp, i, ItemStack(Items::DIRT, 63));
    const auto &attempts = w.containerAt(hp)->transferAttempts;
    run(w, 6);
    assert(attempts == 1);
    w.setBlock(read, Blocks::COMPARATOR.defaultState().with("facing", "north"));
    run(w, 5);
    assert(attempts == 6 && w.comparatorOutput(read) == 1);
    for (bool blocked : {true, false}) {
      w.setBlock(cover, blocked ? Blocks::STONE.defaultState()
                                : Blocks::AIR.defaultState());
      run(w, 2);
      assert(w.comparatorOutput(read) == (blocked ? 1 : 0));
      w.tick();
      assert(w.comparatorOutput(read) == (blocked ? 0 : 1));
    }
    w.setBlock(read, Blocks::AIR.defaultState());
    w.tick();
    const auto idle = attempts;
    run(w, 5);
    assert(attempts == idle);
    assert(w.containerAt(left)->inv.getItem(0).count == 2);
  }
}

void cartTransfers() {
  Grid w(0, 32);
  init(w);
  const Pos h{15, 5, 4};
  w.setBlock(h, Blocks::HOPPER.defaultState());
  auto *hopper = w.containerAt(h);
  auto *in = cart(w, {16.6, 6, 4.5}, GridCartKind::Chest);
  auto *out = cart(w, {15.5, 4, 4.5}, GridCartKind::Chest);
  assert(in->cargo->size() == 27);
  w.tick();
  assert(hopper->sleeping);
  in->setPos({15.5, 6, 4.5});
  w.synchronizeEntityAfterMove(*in, {});
  assert(!hopper->sleeping);
  run(w, 20);
  assert(hopper->sleeping && hopper->transferAttempts == 2);
  in->cargo->setItem(0, ItemStack(Items::GOLD_NUGGET, 2));
  w.tick();
  assert(in->cargo->getItem(0).count == 1 && hopper->inv.getItem(0).count == 1);
  run(w, 8);
  assert(out->cargo->getItem(0).count == 1 && in->cargo->isEmpty());
  auto *collector = cart(w, {8.5, 4, 8.5}, GridCartKind::Hopper);
  assert(collector->cargo->size() == 5);
  w.rawSetBlock({8, 5, 8}, Blocks::BLUE_ICE.defaultState());
  w.spawnItemEntity({8.5, 5.97, 8.5}, ItemStack(Items::DIAMOND, 3));
  w.tick();
  assert(collector->cargo->getItem(0).count == 3);
  w.setBlock({8, 5, 8}, Blocks::CHEST.defaultState());
  w.setContainerItem({8, 5, 8}, 0, ItemStack(Items::DIAMOND, 3));
  w.tick();
  assert(collector->cargo->getItem(0).count == 4);
  w.rawSetBlock({8, 4, 8},
                Blocks::ACTIVATOR_RAIL.defaultState().with("powered", "true"));
  w.tick();
  assert(!collector->hopperEnabled && collector->cargo->getItem(0).count == 4);
  w.rawSetBlock({8, 4, 8}, Blocks::ACTIVATOR_RAIL.defaultState());
  w.tick();
  assert(collector->hopperEnabled && collector->cargo->getItem(0).count == 5);
}

void rideTree() {
  Grid w(0, 32), other(0, 32);
  init(w);
  init(other);
  auto *child = cart(w, {3, 9, 3}, GridCartKind::Chest);
  auto *seat = cart(w, {4, 9, 3}, GridCartKind::Rideable);
  auto *root = cart(w, {17, 9, 3}, GridCartKind::Rideable);
  assert(!seat->startRiding(*cart(other, {4, 4, 4}, GridCartKind::Rideable),
                            true));
  assert(child->startRiding(*seat));
  assert(seat->startRiding(*root));
  assert(!root->startRiding(*child, true));
  assert(&child->getRootVehicle() == root &&
         root->hasIndirectPassenger(*child));
  w.tick();
  assert(root->tickCount == 1 && child->tickCount == 1 && seat->tickCount == 1);
  assert(child->position.x == 17 && child->position.y == 9.375);
  assert(w.entitiesIn({2, 8, 2, 5, 10, 4}).empty());
  child->stopRiding();
  assert(child->boardingCooldown == 60 && !child->startRiding(*seat));
  assert(child->startRiding(*seat, true));
  seat->discard();
  assert(!root->isVehicle() && !child->isPassenger());
  w.tick();
  assert(w.gridEntityCount() == 2);
  assert(child->startRiding(*root, true));
  w.rawSetBlock({17, 9, 3},
                Blocks::ACTIVATOR_RAIL.defaultState().with("powered", "true"));
  w.tick();
  assert(!child->isPassenger() && !root->isVehicle());
}

void specialCarts() {
  Grid w(0, 32);
  init(w);
  auto *engine = cart(w, {5.5, 4, 4.5}, GridCartKind::Furnace);
  w.rawSetBlock({5, 4, 4},
                Blocks::RAIL.defaultState().with("shape", "east_west"));
  assert(!engine->addFuel({4, 4, 4}, Items::IRON_INGOT));
  assert(engine->addFuel({4, 4, 4}, Items::COAL));
  w.tick();
  assert(engine->fuel == 3599 && engine->deltaMovement.x > 0);
  w.rawSetBlock({22, 3, 20}, Blocks::STONE.defaultState());
  w.rawSetBlock({22, 4, 20},
                Blocks::ACTIVATOR_RAIL.defaultState().with("powered", "true"));
  auto *tnt = cart(w, {22.5, 4, 20.5}, GridCartKind::Tnt);
  w.tick();
  assert(tnt->fuse == 79);
  tnt->fuse = 0;
  w.tick();
  assert(w.gridEntityCount() == 1);
  assert(w.getBlock({22, 4, 20}).is(Blocks::ACTIVATOR_RAIL));
  assert(w.getBlock({22, 3, 20}).is(Blocks::STONE));
}

void targetPulse() {
  Grid w(0, 32);
  init(w);
  const Pos target{8, 8, 8};
  w.setBlock(target, Blocks::TARGET.defaultState());
  w.addGridEntity(GridEntity::makeProjectile(
      {7, 8.5, 8.5}, ItemStack(Items::ARROW), {2, 0, 0}));
  w.tick();
  assert(w.getBlock(target).getView("power") == "15");
  run(w, 19);
  assert(w.getBlock(target).getView("power") == "15");
  w.tick();
  assert(w.getBlock(target).getView("power") == "0");
}

void hostCarts() {
  Grid w(0, 32);
  init(w);
  int commands = 0, spawns = 0;
  w.cartCommand = [&](GridEntity &) { return ++commands; };
  w.cartSpawner = [&](GridEntity &) { ++spawns; };
  w.rawSetBlock({4, 4, 4},
                Blocks::ACTIVATOR_RAIL.defaultState().with("powered", "true"));
  auto *command = cart(w, {4.5, 4, 4.5}, GridCartKind::CommandBlock);
  cart(w, {9, 4, 4}, GridCartKind::Spawner);
  run(w, 9);
  assert(command->commandResult == 2 && commands == 2 && spawns == 9);
}

void dispensedCargo() {
  Grid w(0, 32);
  init(w);
  w.rawSetBlock({6, 4, 5}, Blocks::STONE.defaultState());
  w.setBlock({6, 5, 5}, Blocks::RAIL.defaultState());
  w.setBlock({5, 5, 5},
             Blocks::DISPENSER.defaultState().with("facing", "east"));
  w.setContainerItem({5, 5, 5}, 0, ItemStack(Items::CHEST_MINECART));
  w.setBlock({4, 5, 5}, Blocks::REDSTONE_BLOCK.defaultState());
  run(w, 4);
  assert(w.gridEntityCount() == 1);
  auto *chest = w.gridEntities().front().get();
  assert(chest->cartKind == GridCartKind::Chest && chest->cargo);
  w.setBlock({7, 5, 5}, Blocks::DROPPER.defaultState().with("facing", "west"));
  w.setContainerItem({7, 5, 5}, 0, ItemStack(Items::IRON_INGOT));
  w.setBlock({8, 5, 5}, Blocks::REDSTONE_BLOCK.defaultState());
  run(w, 4);
  assert(chest->cargo->getItem(0).is(Items::IRON_INGOT));
  assert(w.detectorCartSignal({6, 5, 5}) == 1);
}

#ifdef TUFF_PROJECTION_RECIPES
void builtinRecipes() {
  Grid w(0, 32);
  init(w);
  Pos crafter{3, 5, 3}, output{4, 5, 3}, furnace{10, 5, 3};
  w.setBlock(crafter,
             Blocks::CRAFTER.defaultState().with("orientation", "east_up"));
  w.setBlock(output, Blocks::CHEST.defaultState());
  for (int i = 0; i < 9; ++i)
    w.setContainerItem(crafter, i, ItemStack(Items::GOLD_NUGGET));
  w.setBlock({2, 5, 3}, Blocks::REDSTONE_BLOCK.defaultState());
  run(w, 4);
  assert(w.containerAt(output)->inv.getItem(0).is(Items::GOLD_INGOT));
  w.setBlock(furnace, Blocks::BLAST_FURNACE.defaultState());
  w.setContainerItem(furnace, 0, ItemStack(Items::RAW_IRON));
  w.setContainerItem(furnace, 1, ItemStack(Items::COAL));
  run(w, 100);
  assert(w.containerAt(furnace)->inv.getItem(2).is(Items::IRON_INGOT));
}
#endif
} // namespace

static void testLitematicPaletteParity() {
  // Compare the same negative column and uppermost section across growth,
  // direct storage, shrink and collapse. Spread writes across all three axes.
  litematicWorld grid(16, 16, 304, 320, -32, -16);
  // Exercise BlockSection's palette directly. Its server-side set() also
  // updates tick and collision counts outside the standalone kernel.
  BlockSection full;
  const auto &projected = grid.chunks().section(23);
  auto pos = [](int cell) {
    return Pos{-32 + (cell & 15), 304 + (cell >> 8), -16 + ((cell >> 4) & 15)};
  };
  auto check = [&] {
    assert(projected.bits() == full.bits());
    assert(projected.heapBytes() == full.blocks.heapBytes());
    for (int i = 0; i < 4096; ++i)
      assert(grid.blockStateIdAt(pos(i)) == full.get(i));
  };
  check();
  for (int i = 0; i < 300; ++i) {
    const int cell = (i * 1511) & 4095;
    const auto state = BlockState::fromId(i + 1);
    full.blocks.set(cell, state.id(), true);
    grid.rawSetBlock(pos(cell), state);
    if (i == 0 || i == 1 || i == 3 || i == 15 || i == 255)
      check();
  }
  check();
  for (int remaining : {80, 8, 2, 1, 0}) {
    for (int i = remaining; i < 300; ++i) {
      const int cell = (i * 1511) & 4095;
      full.blocks.set(cell, airState().id(), true);
      grid.rawSetBlock(pos(cell), airState());
    }
    full.compact();
    grid.compactSections();
    check();
  }
}

int main() {
  testPassiveMotion();
  testProjectionFarmMobs();
  testChestPullUpdates(true);
  testChestPullUpdates(false);
  testLateChestComparator();
  testLitematicPaletteParity();
  runtimeDimensions();
  testRailSlopeRequiresConnection();
  testDetectorRailInventoryRefresh();
  testDispenserWaterloggedSlab();
  testEditedInventoryComparator();
  sleepAndTransfer();
  cooldownOrder();
  overlappingCarts();
  watchedDoubleChest();
  cartTransfers();
  rideTree();
  specialCarts();
  dispensedCargo();
  targetPulse();
  hostCarts();
#ifdef TUFF_PROJECTION_RECIPES
  builtinRecipes();
#endif
}
