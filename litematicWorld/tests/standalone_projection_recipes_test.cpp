#include "tuff/simulation/projection_recipes.hpp"
#include "tuff/world/item/item.hpp"
#include <array>
#include <cassert>
#include <iostream>
using namespace tuff;
using namespace tuff::sim;
int main() {
  std::array<ItemStack, 9> grid{};
  auto set = [&](int i, const char *id, int count = 1) {
    grid[i] = itemStack(id, count);
  };
  assert(!matchProjectionCrafting(grid));
  assert(!matchProjectionCrafting(std::span<const ItemStack>(grid.data(), 4)));
  for (auto &s : grid)
    s = itemStack("gold_ingot", 64);
  auto m = matchProjectionCrafting(grid);
  assert(m && m->result.is("gold_block") && m->result.count == 1);
  assert(m->remainders.size() == 9);
  assert(grid[0].count == 64);
  grid = {};
  set(4, "iron_ingot");
  set(5, "iron_ingot");
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("heavy_weighted_pressure_plate"));
  grid[5] = {};
  set(7, "iron_ingot");
  assert(!matchProjectionCrafting(grid)); // no rotation
  grid = {};
  set(1, "iron_ingot");
  set(2, "iron_ingot");
  set(4, "stick");
  set(5, "iron_ingot");
  set(7, "stick");
  m = matchProjectionCrafting(grid); // translated mirrored axe
  assert(m && m->result.is("iron_axe"));
  set(8, "stick");
  assert(!matchProjectionCrafting(grid));
  grid = {};
  for (int i : {0, 1, 2})
    set(i, "milk_bucket");
  set(3, "sugar");
  set(4, "blue_egg");
  set(5, "sugar");
  for (int i : {6, 7, 8})
    set(i, "wheat");
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("cake"));
  for (int i = 0; i < 9; ++i)
    assert(i < 3 ? m->remainders[i].is("bucket") : m->remainders[i].empty());
  grid = {};
  for (int i : {4, 5, 7, 8})
    set(i, "honey_bottle");
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("honey_block"));
  for (int i : {4, 5, 7, 8})
    assert(m->remainders[i].is("glass_bottle"));
  grid = {};
  set(8, "oak_log", 64);
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("oak_planks") && m->result.count == 4);
  grid = {};
  set(0, "bowl");
  set(2, "red_mushroom");
  set(6, "brown_mushroom");
  set(8, "poppy");
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("suspicious_stew") && m->result.components);
  const auto *effects =
      m->result.components->getExtra("minecraft:suspicious_stew_effects");
  assert(effects && effects->asList().size() == 1);
  assert(effects->asList()[0].get("id")->asStringView() ==
         "minecraft:night_vision");
  assert(effects->asList()[0].get("duration")->asNumber() == 100);
  // Static recipes ignore input components and do not transfer them to output.
  grid = {};
  ItemComponentData data;
  data.setExtra("minecraft:custom_data", nbt::Tag::makeCompound());
  grid[8] = withItemComponents(itemStack("oak_log"), std::move(data));
  m = matchProjectionCrafting(grid);
  assert(m && m->result.is("oak_planks") && !m->result.components);
  grid = {};
  set(0, "filled_map"); // dynamic/map recipes are unsupported
  assert(!matchProjectionCrafting(grid));
  for (auto kind : {ContainerKind::Furnace, ContainerKind::BlastFurnace}) {
    const auto s = matchProjectionSmelting(kind, itemStack("raw_iron", 64));
    assert(s && s->result.is("iron_ingot") && s->result.count == 1);
    assert(s->cookingTime == (kind == ContainerKind::Furnace ? 200 : 100));
    assert(s->recipeId ==
           (kind == ContainerKind::Furnace
                ? "minecraft:iron_ingot_from_smelting_raw_iron"
                : "minecraft:iron_ingot_from_blasting_raw_iron"));
  }
  assert(
      !matchProjectionSmelting(ContainerKind::Smoker, itemStack("raw_iron")));
  assert(
      !matchProjectionSmelting(ContainerKind::BlastFurnace, itemStack("beef")));
  auto s = matchProjectionSmelting(ContainerKind::Smoker, itemStack("beef"));
  assert(s && s->result.is("cooked_beef") && s->cookingTime == 100);
  s = matchProjectionSmelting(ContainerKind::Furnace, itemStack("wet_sponge"));
  assert(s && s->result.is("sponge"));
  assert(
      !matchProjectionSmelting(ContainerKind::Crafter, itemStack("raw_iron")));
  assert(!matchProjectionSmelting(ContainerKind::Furnace, {}));
  std::cout << "standalone_projection_recipes_test passed\n";
}
