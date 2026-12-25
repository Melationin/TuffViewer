#include "tuff/simulation/projection_dispense.hpp"
#include "tuff/simulation/projection_world.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"
#include <cassert>
#include <cmath>
#include <iostream>
using namespace tuff;
using namespace tuff::sim;
namespace {
using Grid = ProjectionWorld<32, 32>;
void init(Grid &w) {
  registerStandardBlocksPack(w.behaviours());
  w.finalizeBehaviours();
  w.random.setSeed(26);
}
void close(double a, double b) { assert(std::abs(a - b) < 1e-8); }
void flight() {
  Grid w(0, 32, 0, 0);
  init(w);
  auto arrow =
      GridEntity::makeProjectile({4, 12, 4}, itemStack("arrow"), {1, 0, 0});
  tickProjectionProjectile(w, arrow);
  close(arrow.position.x, 5);
  close(arrow.position.y, 12);
  close(arrow.deltaMovement.x, static_cast<double>(.99f));
  close(arrow.deltaMovement.y, -.05);
  auto snow =
      GridEntity::makeProjectile({4, 12, 4}, itemStack("snowball"), {1, 0, 0});
  tickProjectionProjectile(w, snow);
  close(snow.position.x, 4 + static_cast<double>(.99f));
  close(snow.position.y, 12 - .03 * static_cast<double>(.99f));
  auto fire = GridEntity::makeProjectile({4, 12, 4}, itemStack("fire_charge"),
                                         {1, 0, 0});
  tickProjectionProjectile(w, fire);
  close(fire.position.x, 4 + 1.1 * static_cast<double>(.95f));
  close(fire.position.y, 12);
}
void impacts() {
  Grid w(0, 32, 0, 0);
  init(w);
  w.rawSetBlock({8, 12, 4}, Blocks::STONE.defaultState());
  auto a =
      GridEntity::makeProjectile({4, 12.5, 4.5}, itemStack("arrow"), {8, 0, 0});
  tickProjectionProjectile(w, a);
  assert(a.projectileInGround && !a.removed);
  close(a.position.x, 8 - static_cast<double>(.05f));
  assert(a.deltaMovement.lengthSqr() == 0);
  w.rawSetBlock({8, 12, 4}, Blocks::AIR.defaultState());
  tickProjectionProjectile(w, a);
  assert(!a.projectileInGround);
  tickProjectionProjectile(w, a);
  assert(a.deltaMovement.y < 0);
  w.rawSetBlock({8, 12, 4}, Blocks::STONE.defaultState());
  auto s = GridEntity::makeProjectile({4, 12.5, 4.5}, itemStack("snowball"),
                                      {8, 0, 0});
  tickProjectionProjectile(w, s);
  assert(s.removed);
  // Support the fire so normal fire placement callbacks keep it alive.
  w.rawSetBlock({7, 11, 4}, Blocks::STONE.defaultState());
  auto f = GridEntity::makeProjectile({4, 12.5, 4.5}, itemStack("fire_charge"),
                                      {8, 0, 0});
  tickProjectionProjectile(w, f);
  assert(f.removed && w.getBlock({7, 12, 4}).is(Blocks::FIRE));
  auto life =
      GridEntity::makeProjectile({7.95, 12.5, 4.5}, itemStack("arrow"), {});
  life.projectileInGround = true;
  life.projectileLife = 1199;
  life.projectileHitBlock = {8, 12, 4};
  life.projectileHitState = w.getBlock({8, 12, 4});
  tickProjectionProjectile(w, life);
  assert(life.removed);
}
void extraBlocksAndFallback() {
  Grid w(0, 32, 0, 0);
  init(w);
  const Pos p{4, 10, 4}, target{5, 10, 4};
  const auto dispenser =
      Blocks::DISPENSER.defaultState().with("facing", "east");
  auto call = [&](const char *id) {
    auto stack = itemStack(id, 3);
    return dispenseProjectionItem(w, p, dispenser, Direction::East,
                                  *stack.item(), stack);
  };
  w.rawSetBlock(target, Blocks::COPPER_BLOCK.defaultState());
  auto result = call("honeycomb");
  assert(result && result->count == 2 &&
         w.getBlock(target).is(Blocks::WAXED_COPPER_BLOCK));
  assert(!call("honeycomb")); // existing default item drop
  w.rawSetBlock(target, Blocks::RESPAWN_ANCHOR.defaultState());
  result = call("glowstone");
  assert(result && result->count == 2 &&
         w.getBlock(target).getView("charges") == "1");
  w.rawSetBlock(target,
                Blocks::RESPAWN_ANCHOR.defaultState().with("charges", "4"));
  result = call("glowstone");
  assert(result && result->count == 3);
  for (auto id : {"ender_pearl", "trident", "egg", "experience_bottle",
                  "splash_potion", "wind_charge"})
    assert(!call(id));
}
void actualDispenserEntry() {
  Grid w(0, 32, 0, 0);
  init(w);
  const Pos p{4, 10, 4};
  w.setBlock(p, Blocks::DISPENSER.defaultState().with("facing", "east"), 3);
  assert(w.setContainerItem(p, 0, itemStack("arrow", 2)));
  w.setBlock({3, 10, 4}, Blocks::REDSTONE_BLOCK.defaultState(), 3);
  for (int i = 0; i < 4; ++i)
    w.tick();
  assert(w.containerAt(p)->inv.getItem(0).count == 1);
  assert(w.gridEntityCount() == 1);
  auto *e = w.gridEntities().front().get();
  assert(e->kind == GridEntityKind::Projectile && e->itemStack.is("arrow"));
  const double before = e->position.x;
  w.tick();
  assert(e->position.x > before); // verifies the world forwarding hook too
}
} // namespace
int main() {
  flight();
  impacts();
  extraBlocksAndFallback();
  actualDispenserEntry();
  std::cout << "standalone_projection_dispense_test passed\n";
}
