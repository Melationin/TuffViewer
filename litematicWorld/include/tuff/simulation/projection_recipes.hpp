#pragma once
// Built-in 26.1 static recipes for projection hosts; no World/tuff_core
// dependency.
#include "tuff/simulation/containers/crafter_core.hpp"
#include "tuff/simulation/containers/furnace_core.hpp"
#include <optional>
#include <span>

namespace tuff::sim {
#ifdef TUFF_PROJECTION_RECIPES
// Input is exactly nine row-major slots (3x3); counts do not multiply output.
// Shaped recipes allow translation and horizontal mirroring, never rotation.
// Static ingredients test item identity, deliberately ignoring input
// components. Results are fresh values; remainders are nine entries aligned to
// input slots.
//
// TODO: Special/dynamic crafting serializers (transmute, imbue, repair, dye,
// decorated pot, banner/book cloning, fireworks, map extension, shield
// decoration) require component/world-aware assembly and are NOT implemented:
// nullopt.
// TODO: Datapack overrides/reloads and custom tags are not supported. This is
// an immutable built-in projection library, not a replacement for
// RecipeRegistry.
std::optional<SimCraftingMatch>
matchProjectionCrafting(std::span<const ItemStack> slots);

// Only Furnace, BlastFurnace and Smoker are accepted. Campfire and other
// containers return nullopt. SimSmeltingMatch has no experience field; XP
// accounting is outside this API (cooking time and recipe ID are preserved).
std::optional<SimSmeltingMatch> matchProjectionSmelting(ContainerKind kind,
                                                        const ItemStack &input);
#endif
} // namespace tuff::sim
