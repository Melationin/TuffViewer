#include "tuff/simulation/projection_recipes.hpp"
#include "tuff/world/item/item.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace tuff::sim {
namespace {
enum class Kind { Shaped, Shapeless, Smelting, Blasting, Smoking };
struct Effect {
  std::string_view id;
  int duration;
};
struct Recipe {
  std::string_view id;
  Kind kind;
  int width, height, occupied;
  std::array<unsigned, 9> slots;
  std::string_view result;
  int count, cookingTime;
  std::vector<Effect> effects;
};
// Generate with tools/generate_projection_recipes.py. Missing/generated-stale
// data is a build concern, never silently an empty runtime registry.
#include "projection_recipes_data.inc"

struct Library {
  std::vector<std::vector<const Item *>> ingredients;
  std::vector<ItemStack> results;
  std::array<std::vector<std::size_t>, 10> crafting;
  std::array<std::vector<std::size_t>, 3> cooking;

  Library() {
    for (const auto &names : kIngredientNames) {
      auto &items = ingredients.emplace_back();
      for (auto name : names) {
        const auto stack = itemStack(name);
        if (stack.empty())
          throw std::logic_error("Unknown projection recipe ingredient: " +
                                 std::string(name));
        items.push_back(stack.item());
      }
    }
    for (std::size_t i = 0; i < kRecipes.size(); ++i) {
      const auto &r = kRecipes[i];
      ItemStack result = itemStack(r.result, r.count);
      if (result.empty())
        throw std::logic_error("Unknown projection recipe result: " +
                               std::string(r.result));
      if (!r.effects.empty()) {
        ItemComponentData data;
        std::vector<nbt::Tag> effects;
        for (const auto &effect : r.effects) {
          auto tag = nbt::Tag::makeCompound();
          tag.put("id", nbt::Tag::makeString(effect.id));
          tag.put("duration", nbt::Tag::makeInt(effect.duration));
          effects.push_back(std::move(tag));
        }
        data.setExtra("minecraft:suspicious_stew_effects",
                      nbt::Tag::makeList(10, std::move(effects)));
        result = withItemComponents(std::move(result), std::move(data));
      }
      results.push_back(std::move(result));
      switch (r.kind) {
      case Kind::Shaped:
      case Kind::Shapeless:
        crafting[r.occupied].push_back(i);
        break;
      case Kind::Smelting:
        cooking[0].push_back(i);
        break;
      case Kind::Blasting:
        cooking[1].push_back(i);
        break;
      case Kind::Smoking:
        cooking[2].push_back(i);
        break;
      }
    }
  }
  bool accepts(unsigned ingredient, const ItemStack &stack) const {
    if (ingredient == 0)
      return stack.empty();
    if (stack.empty())
      return false;
    const auto &items = ingredients[ingredient];
    return std::find(items.begin(), items.end(), stack.item()) != items.end();
  }
};
const Library &library() {
  static const Library value;
  return value;
}

bool shaped(const Library &lib, const Recipe &r,
            std::span<const ItemStack> grid, int left, int top, int width,
            int height) {
  if (r.width != width || r.height != height)
    return false;
  for (bool mirror : {false, true}) {
    bool match = true;
    for (int y = 0; y < height && match; ++y)
      for (int x = 0; x < width; ++x) {
        const int rx = mirror ? width - 1 - x : x;
        if (!lib.accepts(r.slots[y * width + rx],
                         grid[(top + y) * 3 + left + x])) {
          match = false;
          break;
        }
      }
    if (match)
      return true;
  }
  return false;
}

// Bipartite matching, not greedy consumption: overlapping tags/alternatives
// must still find an assignment. At most nine slots and nine ingredients.
bool shapeless(const Library &lib, const Recipe &r,
               const std::array<const ItemStack *, 9> &occupied, int count) {
  std::array<int, 9> assigned;
  assigned.fill(-1);
  auto augment = [&](auto &&self, int ingredient,
                     std::array<bool, 9> &seen) -> bool {
    for (int slot = 0; slot < count; ++slot) {
      if (seen[slot] || !lib.accepts(r.slots[ingredient], *occupied[slot]))
        continue;
      seen[slot] = true;
      if (assigned[slot] < 0 || self(self, assigned[slot], seen)) {
        assigned[slot] = ingredient;
        return true;
      }
    }
    return false;
  };
  for (int ingredient = 0; ingredient < count; ++ingredient) {
    std::array<bool, 9> seen{};
    if (!augment(augment, ingredient, seen))
      return false;
  }
  return true;
}
} // namespace

std::optional<SimCraftingMatch>
matchProjectionCrafting(std::span<const ItemStack> slots) {
  if (slots.size() != 9)
    return std::nullopt;
  int left = 3, top = 3, right = -1, bottom = -1, count = 0;
  std::array<const ItemStack *, 9> occupied{};
  for (int i = 0; i < 9; ++i) {
    if (slots[i].empty())
      continue;
    occupied[count++] = &slots[i];
    left = std::min(left, i % 3);
    right = std::max(right, i % 3);
    top = std::min(top, i / 3);
    bottom = std::max(bottom, i / 3);
  }
  if (count == 0)
    return std::nullopt;
  const auto &lib = library();
  for (const auto index : lib.crafting[count]) {
    const auto &r = kRecipes[index];
    const bool matches = r.kind == Kind::Shaped
                             ? shaped(lib, r, slots, left, top,
                                      right - left + 1, bottom - top + 1)
                             : shapeless(lib, r, occupied, count);
    if (!matches)
      continue;
    SimCraftingMatch match{lib.results[index], std::vector<ItemStack>(9)};
    for (int i = 0; i < 9; ++i) {
      if (slots[i].empty())
        continue;
      const auto remainder = slots[i].item()->craftingRemainderItem();
      if (!remainder.empty())
        match.remainders[i] = itemStack(remainder);
    }
    return match;
  }
  return std::nullopt;
}

std::optional<SimSmeltingMatch>
matchProjectionSmelting(ContainerKind kind, const ItemStack &input) {
  if (input.empty())
    return std::nullopt;
  int category;
  switch (kind) {
  case ContainerKind::Furnace:
    category = 0;
    break;
  case ContainerKind::BlastFurnace:
    category = 1;
    break;
  case ContainerKind::Smoker:
    category = 2;
    break;
  default:
    return std::nullopt;
  }
  const auto &lib = library();
  for (const auto index : lib.cooking[category]) {
    const auto &r = kRecipes[index];
    if (lib.accepts(r.slots[0], input))
      return SimSmeltingMatch{lib.results[index], r.cookingTime,
                              std::string(r.id)};
  }
  return std::nullopt;
}
} // namespace tuff::sim
