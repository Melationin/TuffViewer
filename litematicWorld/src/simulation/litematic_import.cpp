// Supported strict subset: gzip litematic v6/v7 subversion 1, 26.1 block registry,
// one shared world for all regions; basic static containers with Items;
// rideable/chest/hopper/TNT/furnace minecarts, passengers, block and fluid
// ticks.
// Interactive preview opts into visual fallback for registered blocks and
// special carts. CLI imports remain strict. Neither mode runs command NBT,
// upgrades saves with DataFixer or infers state for unsupported inventories.
#include "tuff/core/nbt.hpp"
#include "tuff/simulation/litematic_import.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace tuff;
using Grid = litematicWorld;
using Tag = nbt::Tag;
[[noreturn]] void fail(const std::string &s) { throw std::runtime_error(s); }
const Tag &required(const Tag &t, const char *key, int type) {
  const auto *p = t.get(key);
  if (!p || p->type() != type)
    fail(std::string("invalid/missing tag: ") + key);
  return *p;
}
std::int64_t integer(const Tag &t, const char *key) {
  const auto *p = t.get(key);
  if (!p || !p->isInteger())
    fail(std::string("invalid/missing integer: ") + key);
  return p->asNumber();
}
int bounded(std::int64_t v, int lo, int hi, const char *name) {
  if (v < lo || v > hi)
    fail(std::string("out of range: ") + name);
  return static_cast<int>(v);
}
void fields(const Tag &t, std::initializer_list<std::string_view> allowed) {
  if (!t.isCompound())
    fail("expected compound");
  for (const auto &[key, value] : t.asCompound()) {
    (void)value;
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end())
      fail("unsupported field: " + key);
  }
}
const std::vector<Tag> &list(const Tag &t, const char *key) {
  static const std::vector<Tag> empty;
  const auto *p = t.get(key);
  if (!p)
    return empty;
  if (!p->isList())
    fail(std::string("expected list: ") + key);
  for (const auto &e : p->asList())
    if (!e.isCompound())
      fail(std::string("expected compound entries: ") + key);
  return p->asList();
}
Pos vector(const Tag &t, int yMin = -2048, int yMax = 2047) {
  fields(t, {"x", "y", "z"});
  return {bounded(integer(t, "x"), -30000000, 30000000, "x"),
          bounded(integer(t, "y"), yMin, yMax, "y"),
          bounded(integer(t, "z"), -30000000, 30000000, "z")};
}
std::string canonical(std::string name) {
  if (name.find(':') == std::string::npos)
    name = "minecraft:" + name;
  return name;
}
bool displayOnly(BlockState state) {
  const auto &b = state.block();
  const auto kind = sim::containerKindFromBlockState(state);
  if (!b.supported() || state.is(Blocks::MOVING_PISTON) ||
      kind == sim::ContainerKind::BrewingStand)
    return true;
#ifndef TUFF_PROJECTION_RECIPES
  if (kind == sim::ContainerKind::Crafter || sim::isFurnaceContainerKind(kind))
    return true;
#endif
  return b.hasBlockEntity() && kind == sim::ContainerKind::Unknown &&
         !state.is(Blocks::COMPARATOR) && !b.isSign();
}

BlockState block(const Tag &t, bool preview = false) {
  fields(t, {"Name", "Properties"});
  const auto name = canonical(required(t, "Name", 8).asString());
  const auto *b = findBlockByName(name);
  if (!b)
    fail("unknown block: " + name);
  if (!preview && !b->supported())
    fail("unsupported block: " + name);
  std::map<std::string, std::string> props;
  if (const auto *p = t.get("Properties")) {
    if (!p->isCompound())
      fail("Properties must be compound");
    for (const auto &[k, v] : p->asCompound()) {
      if (!v.isString())
        fail("block property must be string: " + k);
      props.emplace(k, v.asString());
    }
  }
  std::uint32_t variant = 0;
  if (!b->stateDefinition().variantOf(props, variant))
    fail("invalid block properties: " + name);
  BlockState state(name, props);
  if (preview) return state;
  const auto kind = sim::containerKindFromBlockState(state);
  if (b->hasBlockEntity() && kind == sim::ContainerKind::Unknown &&
      !state.is(Blocks::COMPARATOR) && !b->isSign())
    fail("unsupported block entity block: " + name);
  if (kind == sim::ContainerKind::BrewingStand)
    fail("brewing stand import is not supported");
  if (state.is(Blocks::MOVING_PISTON))
    fail("moving piston import is not supported");
#ifndef TUFF_PROJECTION_RECIPES
  if (kind == sim::ContainerKind::Crafter || sim::isFurnaceContainerKind(kind))
    fail("crafting and smelting need recipe26_1 assets at build time");
#endif
  return state;
}
BlockState namedBlock(const std::string &name, bool preview) {
  auto t = Tag::makeCompound();
  t.put("Name", Tag::makeString(name));
  return block(t, preview);
}
void inventory(const Tag &tag, sim::ContainerInventory &inv, int offset = 0) {
  std::set<int> slots;
  for (const auto &entry : list(tag, "Items")) {
    fields(entry, {"Slot", "id", "count"});
    const int slot =
        bounded(integer(entry, "Slot"), 0, inv.size() - offset - 1, "inventory Slot") + offset;
    if (!slots.insert(slot).second)
      fail("duplicate inventory Slot");
    const auto id = canonical(required(entry, "id", 8).asString());
    const int count = entry.get("count") ? bounded(integer(entry, "count"), 1,
                                                   99, "item count")
                                         : 1;
    auto stack = itemStack(id, count);
    if (stack.empty())
      fail("unknown item: " + id);
    if (count > stack.maxStackSize())
      fail("overstacked inventory item: " + id);
    inv.restoreLoadedItem(slot, std::move(stack));
  }
}
Vec3 realVector(const Tag &t, const char *key) {
  const auto &values = required(t, key, 9).asList();
  if (values.size() != 3)
    fail(std::string("expected three doubles: ") + key);
  for (const auto &v : values)
    if (!v.isDouble() || !std::isfinite(v.asReal()))
      fail("nonfinite/non-double entity vector");
  return {values[0].asReal(), values[1].asReal(), values[2].asReal()};
}
std::string containerId(sim::ContainerKind kind) {
  switch (kind) {
  case sim::ContainerKind::Chest:
    return "minecraft:chest";
  case sim::ContainerKind::TrappedChest:
    return "minecraft:trapped_chest";
  case sim::ContainerKind::Barrel:
    return "minecraft:barrel";
  case sim::ContainerKind::ShulkerBox:
    return "minecraft:shulker_box";
  case sim::ContainerKind::Hopper:
    return "minecraft:hopper";
  case sim::ContainerKind::Dispenser:
    return "minecraft:dispenser";
  case sim::ContainerKind::Dropper:
    return "minecraft:dropper";
  case sim::ContainerKind::Crafter:
    return "minecraft:crafter";
  case sim::ContainerKind::Furnace:
    return "minecraft:furnace";
  case sim::ContainerKind::BlastFurnace:
    return "minecraft:blast_furnace";
  case sim::ContainerKind::Smoker:
    return "minecraft:smoker";
  default:
    fail("unsupported container kind");
  }
}

struct Region {
  const Tag &tag;
  Pos anchor, origin, size;
  std::vector<BlockState> palette;
  unsigned bits;
};

Region prepareRegion(const Tag &region, bool preview) {
  fields(region, {"Position", "Size", "BlockStatePalette", "BlockStates",
                  "TileEntities", "Entities", "PendingBlockTicks",
                  "PendingFluidTicks"});
  const Pos anchor = vector(required(region, "Position", 10));
  const Pos signedSize = vector(required(region, "Size", 10), -4096, 4096);
  const Pos size{std::abs(signedSize.x), std::abs(signedSize.y),
                 std::abs(signedSize.z)};
  if (!size.x || !size.y || !size.z)
    fail("requires nonzero region dimensions");
  // Litematica stores blocks relative to the min corner and entities relative
  // to the selected corner, even when the selection runs backwards.
  Pos origin{anchor.x + std::min(0, signedSize.x + 1),
                   anchor.y + std::min(0, signedSize.y + 1),
                   anchor.z + std::min(0, signedSize.z + 1)};
  std::vector<BlockState> palette;
  const auto &pal = required(region, "BlockStatePalette", 9).asList();
  if (pal.empty() || pal.size() > 65536)
    fail("invalid palette size");
  for (const auto &p : pal)
    palette.push_back(block(p, preview));
  const unsigned bits =
      std::max(2u, static_cast<unsigned>(std::bit_width(palette.size() - 1)));
  const auto area = std::uint64_t(size.x) * size.z;
  const auto volume = area * size.y;
  const auto &words = required(region, "BlockStates", 12).asLongs();
  // Check the payload before allocating columns or multiplying by bits.
  if (volume > std::uint64_t(words.size()) * 64 / bits ||
      words.size() != (volume * bits + 63) / 64)
    fail("incorrect packed BlockStates length");
  return {region, anchor, origin, size, std::move(palette), bits};
}

// Cross-region duplicates and tick ordering must be checked globally.
struct Import {
  PreviewData *preview = nullptr;
  bool visual(BlockState state) const {
    return preview && (state.is(Blocks::MOVING_PISTON) ||
                       !world->behaviours().isSupported(state.block()));
  }
  std::unique_ptr<Grid> world;
  std::vector<Pos> containers;
  std::size_t nonAir = 0;
  std::set<std::tuple<int, int, int>> seenBE;
  struct Tick {
    Pos pos;
    BlockRef block;
    int delay, priority;
    std::int64_t order;
  };
  std::vector<Tick> pending;
  std::set<std::tuple<int, int, int, std::string>> tickKeys;
  struct FluidTick {
    Pos pos;
    FluidRef fluid;
    int delay, priority;
    std::int64_t order;
  };
  std::vector<FluidTick> fluids;
  std::set<std::tuple<int, int, int, std::string>> fluidKeys;

  void installBlocks(const Region &r);
  void installData(const Region &r);
  void finish();
};

void Import::installBlocks(const Region &r) {
  const auto &[region, anchor, origin, size, palette, bits] = r;
  const auto area = std::uint64_t(size.x) * size.z;
  const auto volume = area * size.y;
  const auto &words = required(region, "BlockStates", 12).asLongs();
  const auto mask = (std::uint64_t{1} << bits) - 1;
  const auto air = Blocks::AIR.defaultState().id();
  for (std::uint64_t i = 0; i < volume; ++i) {
    const auto bit = i * bits, word = bit / 64, shift = bit % 64;
    auto id = std::uint64_t(words[word]) >> shift;
    if (shift + bits > 64)
      id |= std::uint64_t(words[word + 1]) << (64 - shift);
    id &= mask;
    if (id >= palette.size())
      fail("packed palette index out of range");
    const auto state = palette[id];
    if (state.id() == air)
      continue;
    const Pos p{origin.x + int(i % size.x),
                origin.y + int(i / area),
                origin.z + int((i / size.x) % size.z)};
    if (!preview) world->behaviours().requireSupported(state.block());
    const auto previous = world->getBlock(p);
    if (previous.id() == state.id())
      continue;
    if (previous.id() != air)
      fail("conflicting non-air blocks in overlapping regions");
    if (!world->rawSetBlock(p, state))
      fail("block installation out of bounds");
    if (!state.isAir())
      ++nonAir;
    if (visual(state)) {
      ++preview->staticBlocks;
      continue;
    }
    const auto kind = sim::containerKindFromBlockState(state);
    if (kind != sim::ContainerKind::Unknown) {
      sim::ContainerWorldTraits<Grid>::ensureContainer(*world, p, state);
      containers.push_back(p);
    }
  }
}

void Import::installData(const Region &r) {
  const auto &region = r.tag;
  const auto anchor = r.anchor, origin = r.origin, size = r.size;
  auto local = [&](const Tag &t) {
    const Pos q = vector(t, 0, size.y - 1);
    if (q.x < 0 || q.x >= size.x || q.y < 0 || q.y >= size.y || q.z < 0 ||
        q.z >= size.z)
      fail("region-local position out of bounds");
    return Pos{origin.x + q.x, origin.y + q.y, origin.z + q.z};
  };
  for (const auto &be : list(region, "TileEntities")) {
    auto posTag = Tag::makeCompound();
    for (auto k : {"x", "y", "z"})
      posTag.put(k, required(be, k, 3));
    const Pos p = local(posTag);
    if (!seenBE.emplace(p.x, p.y, p.z).second)
      fail("duplicate block entity position");
    const auto installed = world->getBlock(p);
    if (visual(installed)) {
      // The bounded NBT parser already consumed the whole tag. Only copy
      // decoration fields used by the renderer, never execute block NBT.
      const auto name = installed.name();
      if (name.ends_with("_banner")) {
        int layers = 0;
        for (const auto &layer : list(be, "patterns")) {
          if (++layers > 16) break;
          const auto *pattern = layer.get("pattern"), *color = layer.get("color");
          if (pattern && pattern->isString() && color && color->isString())
            preview->decorations.push_back({p,-1,pattern->asString(),color->asString()});
        }
      } else if (name.ends_with("decorated_pot") && be.get("sherds")) {
        int side = 0;
        for (const auto &item : required(be,"sherds",9).asList()) {
          if (side == 4) break;
          if (item.isString())
            preview->decorations.push_back({p,side,item.asString(),{}});
          ++side;
        }
      }
      continue;
    }
    if (installed.block().isSign()) {
      if (preview) continue;
      // The simulation uses the sign's block state only, never its text.
      fields(be, {"id", "x", "y", "z", "front_text", "back_text",
                  "components", "is_waxed"});
      const auto id = canonical(required(be, "id", 8).asString());
      if (id != "minecraft:sign" && id != "minecraft:hanging_sign")
        fail("expected sign tag");
      if (be.get("components") &&
          !required(be, "components", 10).asCompound().empty())
        fail("sign components unsupported");
      continue;
    }
    if (world->getBlock(p).is(Blocks::COMPARATOR)) {
      fields(be, {"id", "x", "y", "z", "OutputSignal"});
      if (canonical(required(be, "id", 8).asString()) != "minecraft:comparator")
        fail("expected comparator tag");
      if (be.get("OutputSignal"))
        world->setComparatorOutput(
            p, bounded(integer(be, "OutputSignal"), 0, 15, "OutputSignal"));
      continue;
    }
    auto *c = world->containerAt(p);
    if (!c)
      fail("TileEntity has no supported container block");
    if (canonical(required(be, "id", 8).asString()) != containerId(c->inv.kind))
      fail("block entity id does not match block");
    inventory(be, c->inv);
    auto read = [&](const char *name, int fallback, int low = 0,
                    int high = 32767) {
      return be.get(name) ? bounded(integer(be, name), low, high, name)
                          : fallback;
    };
    const auto state = world->getBlock(p);
    if (c->inv.kind == sim::ContainerKind::Hopper) {
      fields(be, {"id", "x", "y", "z", "Items", "TransferCooldown"});
      c->transferCooldown = read("TransferCooldown", -1, -1, 1000000);
    } else if (c->inv.kind == sim::ContainerKind::Crafter) {
      fields(be, {"id", "x", "y", "z", "Items", "disabled_slots", "triggered",
                  "crafting_ticks_remaining"});
      c->crafterTriggered =
          read("triggered", state.getView("triggered") == "true", 0, 1);
      c->crafterCraftingTicksRemaining = read("crafting_ticks_remaining", 0);
      if ((c->crafterCraftingTicksRemaining > 0) !=
          (state.getView("crafting") == "true"))
        fail("inconsistent crafter state");
      if (be.get("disabled_slots")) {
        for (int slot : required(be, "disabled_slots", 11).asInts()) {
          if (slot < 0 || slot >= 9 || !c->inv.getItem(slot).empty())
            fail("invalid disabled slot");
          c->inv.setSlotDisabled(slot, true);
        }
      }
    } else if (sim::isFurnaceContainerKind(c->inv.kind)) {
      fields(be, {"id", "x", "y", "z", "Items", "lit_time_remaining",
                  "lit_total_time", "cooking_time_spent", "cooking_total_time",
                  "RecipesUsed"});
      if (be.get("RecipesUsed") &&
          !required(be, "RecipesUsed", 10).asCompound().empty())
        fail("furnace XP history is not supported");
      c->litTimeRemaining = read("lit_time_remaining", 0);
      c->litTotalTime = read("lit_total_time", 0);
      c->cookingTimer = read("cooking_time_spent", 0);
      const auto match = world->matchSmelting(c->inv.kind, c->inv.getItem(0));
      c->cookingTotalTime =
          read("cooking_total_time", match ? match->cookingTime : 200);
      if ((c->litTimeRemaining > 0) != (state.getView("lit") == "true"))
        fail("inconsistent furnace state");
    } else {
      fields(be, {"id", "x", "y", "z", "Items"});
    }
  }
  auto addEntity = [&](auto &&self, const Tag &tag, GridEntity *vehicle,
                       int depth) -> void {
    if (depth > 64)
      fail("passenger nesting limit exceeded");
    const auto id = canonical(required(tag, "id", 8).asString());
    std::optional<GridMobKind> mob;
    if (id == "minecraft:villager")
      mob = GridMobKind::Villager;
    else if (id == "minecraft:zombie")
      mob = GridMobKind::Zombie;
    else if (id == "minecraft:zombified_piglin")
      mob = GridMobKind::ZombifiedPiglin;
    else if (id == "minecraft:iron_golem")
      mob = GridMobKind::IronGolem;
    else if (id == "minecraft:pig")
      mob = GridMobKind::Pig;
    else if (id == "minecraft:mule" && tag.get("Tame") &&
             integer(tag, "Tame") && tag.get("ChestedHorse") &&
             integer(tag, "ChestedHorse"))
      mob = GridMobKind::Mule;
    const auto &boats = GridEntity::chestBoats;
    const auto boat = id.starts_with("minecraft:")
        ? std::find(boats.begin(), boats.end(), std::string_view(id).substr(10))
        : boats.end();
    const bool isBoat = boat != boats.end();
    const bool special = preview && (id == "minecraft:command_block_minecart" ||
                                    id == "minecraft:spawner_minecart");
    if (!mob && !special)
      fields(tag, {"id",
                   "Pos",
                   "Motion",
                   "Items",
                   "Enabled",
                   "fuse",
                   "Fuel",
                   "PushX",
                   "PushZ",
                   "explosion_power",
                   "explosion_speed_factor",
                   "Passengers",
                   "Rotation",
                   "DisplayOffset", "DisplayState",
                   "FlippedRotation",
                   "HasTicked",
                   "UUID",
                   "OnGround",
                   "Air",
                   "Fire",
                   "FallDistance",
                   "PortalCooldown",
                   "Invulnerable",
                   "NoGravity",
                   "fall_distance",
                   "air",
                   "fire",
                   "on_ground",
                   "portal_cooldown",
                   "invulnerable"});
    const bool customDisplay = tag.get("DisplayOffset") || tag.get("DisplayState");
    if (customDisplay && (!preview || isBoat || mob))
      fail("unsupported minecart display fields");
    GridCartKind kind = GridCartKind::Rideable;
    if (isBoat) {
      if (tag.get("Fuel") || tag.get("Enabled") || tag.get("fuse"))
        fail("minecart fields on a chest boat");
    } else if (mob) {
      if ((tag.get("IsBaby") && integer(tag, "IsBaby")) ||
          (tag.get("Age") && integer(tag, "Age") < 0))
        fail("baby mobs are not supported in projection simulation");
      // This host imports the farm-relevant adult state, not a living
      // entity save. Never interpret carried items as a cart inventory.
      for (auto key : {"Inventory", "Items"})
        if (!list(tag, key).empty() &&
            !(mob == GridMobKind::Mule && std::string_view(key) == "Items"))
          fail("unsupported mob inventory");
    } else if (id == "minecraft:minecart")
      kind = GridCartKind::Rideable;
    else if (id == "minecraft:chest_minecart")
      kind = GridCartKind::Chest;
    else if (id == "minecraft:hopper_minecart")
      kind = GridCartKind::Hopper;
    else if (id == "minecraft:tnt_minecart")
      kind = GridCartKind::Tnt;
    else if (id == "minecraft:furnace_minecart")
      kind = GridCartKind::Furnace;
    else if (special) {
      kind = id == "minecraft:command_block_minecart" ? GridCartKind::CommandBlock
                                                     : GridCartKind::Spawner;
      ++preview->specialCarts;
    } else
      fail("unsupported entity: " + id);
    Vec3 position{};
    if (vehicle)
      position = vehicle->position;
    if (!vehicle || tag.get("Pos")) {
      const auto rel = realVector(tag, "Pos");
      position = {anchor.x + rel.x, anchor.y + rel.y, anchor.z + rel.z};
      if (position.x < origin.x || position.x >= origin.x + size.x ||
          position.y < origin.y || position.y >= origin.y + size.y ||
          position.z < origin.z || position.z >= origin.z + size.z)
        fail("entity outside region");
    }
    auto e =
        isBoat ? GridEntity::makeChestBoat(
                     position, static_cast<std::uint8_t>(boat - boats.begin()))
        : mob ? GridEntity::makeMob(position, *mob)
              : GridEntity::makeMinecart(position, kind);
    if (mob) {
      if (mob == GridMobKind::Pig) {
        if (const auto *v = tag.get("variant"); v && v->isString()) {
          const auto variant = canonical(v->asString());
          if (variant == "minecraft:cold") e.mob->pigCoat = GridMob::PigCoat::Cold;
          if (variant == "minecraft:warm") e.mob->pigCoat = GridMob::PigCoat::Warm;
        }
      }
      if (tag.get("NoAI"))
        e.mob->noAi = bounded(integer(tag, "NoAI"), 0, 1, "NoAI");
      const auto *brain = tag.get("Brain");
      const auto *mem =
          brain && brain->isCompound() ? brain->get("memories") : nullptr;
      if (mem && mem->isCompound()) {
        if (const auto *sleep = mem->get("minecraft:last_slept")) {
          // Schematic positions have no source level game clock. A future
          // timestamp means recently slept, not infinite eligibility.
          auto t = integer(*sleep, "value");
          e.mob->lastSlept =
              std::clamp<std::int64_t>(t, -24000, world->gameTime());
        }
        if (const auto *seen = mem->get("minecraft:golem_detected_recently"))
          e.mob->golemUntil =
              seen->get("ttl")
                  ? std::clamp<std::int64_t>(integer(*seen, "ttl"), 0, 600)
                  : 599;
      }
    }
    auto real = [](const Tag &v) {
      if (!(v.isFloat() || v.isDouble()) || !std::isfinite(v.asReal()) ||
          std::abs(v.asReal()) > 10000)
        fail("invalid numeric entity field");
      return v.asReal();
    };
    if (mob) {
      for (const auto &attr : list(tag, "attributes")) {
        const auto id = canonical(required(attr, "id", 8).asString());
        const auto *base = attr.get("base");
        if (!base)
          continue;
        if (id == "minecraft:gravity")
          e.mob->gravity = std::clamp(real(*base), -1.0, 1.0);
        else if (id == "minecraft:step_height")
          e.mob->stepHeight = static_cast<float>(std::clamp(real(*base), 0.0, 10.0));
        else if (id == "minecraft:jump_strength")
          e.mob->jumpStrength = static_cast<float>(std::clamp(real(*base), 0.0, 32.0));
        else if (id == "minecraft:water_movement_efficiency")
          e.mob->waterMovementEfficiency =
              static_cast<float>(std::clamp(real(*base), 0.0, 1.0));
      }
    }
    if (tag.get("FlippedRotation"))
      e.flipped =
          bounded(integer(tag, "FlippedRotation"), 0, 1, "FlippedRotation");
    // Legacy minecart motion has no separate first-tick interpolation.
    if (tag.get("HasTicked"))
      bounded(integer(tag, "HasTicked"), 0, 1, "HasTicked");
    if (tag.get("Rotation")) {
      const auto &angles = required(tag, "Rotation", 9).asList();
      if (angles.size() != 2)
        fail("cart rotation needs two angles");
      e.yaw = e.oldYaw = static_cast<float>(real(angles[0]));
      e.pitch = static_cast<float>(real(angles[1]));
    }
    for (auto key : {"Invulnerable", "invulnerable", "Fire", "fire"})
      if (!mob && tag.get(key) && integer(tag, key) > 0)
        fail("invulnerable or burning cart unsupported");
    if (tag.get("NoGravity"))
      e.noGravity = bounded(integer(tag, "NoGravity"), 0, 1, "NoGravity");
    for (auto key : {"OnGround", "on_ground"})
      if (tag.get(key))
        e.onGround = bounded(integer(tag, key), 0, 1, key);
    for (auto key : {"FallDistance", "fall_distance"})
      if (tag.get(key))
        e.fallDistance = real(*tag.get(key));
    if (tag.get("Enabled")) {
      if (kind != GridCartKind::Hopper)
        fail("Enabled requires hopper cart");
      e.hopperEnabled = bounded(integer(tag, "Enabled"), 0, 1, "Enabled");
    }
    if (tag.get("fuse") || tag.get("explosion_power") ||
        tag.get("explosion_speed_factor")) {
      if (kind != GridCartKind::Tnt)
        fail("explosion fields require TNT cart");
      if (tag.get("fuse"))
        e.fuse = bounded(integer(tag, "fuse"), -1, 1000000, "fuse");
      if (tag.get("explosion_power") && real(*tag.get("explosion_power")) != 4)
        fail("nonstandard cart explosion power");
      if (tag.get("explosion_speed_factor") &&
          real(*tag.get("explosion_speed_factor")) != 1)
        fail("nonstandard cart explosion speed factor");
    }
    if (tag.get("Fuel") || tag.get("PushX") || tag.get("PushZ")) {
      if (kind != GridCartKind::Furnace)
        fail("fuel fields require furnace cart");
      if (tag.get("Fuel"))
        e.fuel = bounded(integer(tag, "Fuel"), 0, 32000, "Fuel");
      if (tag.get("PushX"))
        e.pushForce.x = real(*tag.get("PushX"));
      if (tag.get("PushZ"))
        e.pushForce.z = real(*tag.get("PushZ"));
    }
    if (tag.get("Motion")) {
      e.deltaMovement = realVector(tag, "Motion");
      if (std::abs(e.deltaMovement.x) > 4 || std::abs(e.deltaMovement.y) > 4 ||
          std::abs(e.deltaMovement.z) > 4)
        fail("cart Motion exceeds supported +/-4");
    }
    if (e.hasMountStorage()) {
      inventory(tag, *e.cargo, 2);
      if (const auto *equipment = tag.get("equipment")) {
        fields(*equipment, {"saddle"});
        if (const auto *saddle = equipment->get("saddle")) {
          fields(*saddle, {"id", "count"});
          if (canonical(required(*saddle, "id", 8).asString()) !=
                  "minecraft:saddle" ||
              (saddle->get("count") && integer(*saddle, "count") != 1))
            fail("invalid saddle");
          e.cargo->restoreLoadedItem(0, ItemStack(Items::SADDLE, 1));
        }
      }
    } else if (!mob && tag.get("Items")) {
      if (!e.cargo)
        fail("Items on non-container cart");
      inventory(tag, *e.cargo);
    }
    auto *added = world->addGridEntity(std::move(e));
    if (customDisplay) {
      PreviewData::Display display{added->id, {}, {}};
      if (tag.get("DisplayState"))
        display.state = block(required(tag, "DisplayState", 10), true);
      if (tag.get("DisplayOffset"))
        display.offset = bounded(integer(tag, "DisplayOffset"), INT32_MIN, INT32_MAX, "DisplayOffset");
      preview->displays.push_back(std::move(display));
    }
    if (vehicle && !added->startRiding(*vehicle, true))
      fail("invalid passenger link");
    for (const auto &child : list(tag, "Passengers"))
      self(self, child, added, depth + 1);
  };
  for (const auto &tag : list(region, "Entities"))
    addEntity(addEntity, tag, nullptr, 0);
  for (const auto &tag : list(region, "PendingBlockTicks")) {
    fields(tag, {"x", "y", "z", "Block", "Time", "Priority", "SubTick"});
    auto posTag = Tag::makeCompound();
    for (auto k : {"x", "y", "z"})
      posTag.put(k, required(tag, k, 3));
    const auto p = local(posTag);
    const auto s = namedBlock(required(tag, "Block", 8).asString(), preview != nullptr);
    if (&world->getBlock(p).block() != &s.block())
      fail("pending tick block does not match installed block");
    if (!tickKeys.emplace(p.x, p.y, p.z, s.name()).second)
      fail("duplicate pending block tick");
    if (visual(world->getBlock(p))) continue;
    pending.push_back({p, s.block(),
                       bounded(integer(tag, "Time"), 0, 1000000, "Time"),
                       bounded(integer(tag, "Priority"), -3, 3, "Priority"),
                       tag.get("SubTick") ? integer(tag, "SubTick") : 0});
  }
  for (const auto &tag : list(region, "PendingFluidTicks")) {
    fields(tag, {"x", "y", "z", "Fluid", "Time", "Priority", "SubTick"});
    auto posTag = Tag::makeCompound();
    for (auto k : {"x", "y", "z"})
      posTag.put(k, required(tag, k, 3));
    const auto p = local(posTag);
    const auto name = canonical(required(tag, "Fluid", 8).asString());
    const FluidRef fluid(name);
    if (fluid.empty() ||
        fluid.fluid() != &fluidStateOf(world->getBlock(p)).getType())
      fail("pending fluid does not match installed fluid");
    if (!fluidKeys.emplace(p.x, p.y, p.z, name).second)
      fail("duplicate pending fluid tick");
    fluids.push_back({p, fluid,
                      bounded(integer(tag, "Time"), 0, 1000000, "Time"),
                      bounded(integer(tag, "Priority"), -3, 3, "Priority"),
                      tag.get("SubTick") ? integer(tag, "SubTick") : 0});
  }
}

void Import::finish() {
  for (Pos p : containers) {
    const auto state = world->getBlock(p);
    if ((state.getView("lit") == "true" ||
         state.getView("crafting") == "true") &&
        !seenBE.contains({p.x, p.y, p.z})) {
      if (!preview) fail("missing active container data");
      world->removeContainer(p);
      ++preview->staticBlocks;
    }
  }
  std::stable_sort(
      pending.begin(), pending.end(),
      [](const auto &a, const auto &b) { return a.order < b.order; });
  for (const auto &t : pending)
    world->scheduleTick(t.pos, t.block, t.delay, t.priority);
  std::stable_sort(
      fluids.begin(), fluids.end(),
      [](const auto &a, const auto &b) { return a.order < b.order; });
  for (const auto &t : fluids)
    world->scheduleFluidTick(t.pos, t.fluid, t.delay, t.priority);
}
} // namespace

namespace tuff {
BlockState litematicBlock(const std::string &name,
                          const std::map<std::string, std::string> &props, bool preview) {
  auto t = Tag::makeCompound();
  t.put("Name", Tag::makeString(name));
  auto values = Tag::makeCompound();
  for (const auto &[k, v] : props)
    values.put(k, Tag::makeString(v));
  t.put("Properties", std::move(values));
  return block(t, preview);
}

LitematicSnapshot loadLitematicWorld(const std::filesystem::path &path,
                                     std::optional<Pos> destination,
                                     std::uint64_t budget,
                                     LitematicVersionNotice onVersionMismatch, PreviewData *preview) {
  if (preview) *preview = {};
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f || f.tellg() <= 0 || f.tellg() > 16 * 1024 * 1024)
    fail("cannot read input, empty, or exceeds 16 MiB");
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f.tellg()));
  f.seekg(0);
  if (!f.read(reinterpret_cast<char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size())))
    fail("short input read");
  const auto root = nbt::parse(nbt::decompress(bytes, 31, 64 * 1024 * 1024));
  fields(root, {"Version", "SubVersion", "MinecraftDataVersion", "Metadata",
                "Regions"});
  if ((integer(root, "Version") != 6 && integer(root, "Version") != 7) ||
      integer(root, "SubVersion") != 1)
    fail("requires litematic v6/v7 subversion 1");
  const auto version = integer(root, "MinecraftDataVersion");
  if (version != kLitematicTargetDataVersion && onVersionMismatch)
    onVersionMismatch(version);
  if (const auto *m = root.get("Metadata"); m && !m->isCompound())
    fail("Metadata must be compound");
  const auto &regions = required(root, "Regions", 10).asCompound();
  if (regions.empty())
    fail("projection has no regions");
  std::vector<Region> parts;
  Pos low{}, high{};
  for (const auto &[name, tag] : regions) {
    auto r = prepareRegion(tag, preview != nullptr);
    const Pos end{r.origin.x + r.size.x, r.origin.y + r.size.y,
                  r.origin.z + r.size.z};
    if (parts.empty()) {
      low = r.origin;
      high = end;
    } else {
      low = {std::min(low.x, r.origin.x), std::min(low.y, r.origin.y),
             std::min(low.z, r.origin.z)};
      high = {std::max(high.x, end.x), std::max(high.y, end.y),
              std::max(high.z, end.z)};
    }
    parts.push_back(std::move(r));
  }
  const Pos size{high.x - low.x, high.y - low.y, high.z - low.z};
  const auto origin = destination.value_or(low);
  if (origin.x < -30000000 || origin.x > 30000000 - size.x ||
      origin.z < -30000000 || origin.z > 30000000 - size.z)
    fail("projection outside horizontal world bounds");
  if (origin.y < detail::LitematicChunks::minY ||
      origin.y > detail::LitematicChunks::maxY - size.y)
    fail("selection outside Overworld Y [-64,319]");
  auto translate = [&](Pos p) {
    return Pos{origin.x + (p.x - low.x), origin.y + (p.y - low.y),
               origin.z + (p.z - low.z)};
  };
  Import job;
  job.preview = preview;
  job.world = std::make_unique<Grid>(
      size.x, size.z, origin.y, origin.y + size.y, origin.x, origin.z,
      1000000, budget);
  registerStandardBlocksPack(job.world->behaviours());
  if (preview) {
    // Keep collision and authored states. Disable block callbacks only for
    // unsupported types. New moving pistons still need the host's normal hooks.
    job.world->setUnavailablePolicy(UnavailableBehaviourPolicy::Ignore);
    for (const auto &part : parts)
      for (auto state : part.palette)
        if (displayOnly(state) && !state.is(Blocks::MOVING_PISTON))
          job.world->behaviours().markUnavailable(state.block());
    job.world->cartCommand = [](GridEntity &) { return 0; };
    job.world->cartSpawner = [](GridEntity &) {};
  }
  job.world->finalizeBehaviours();
  job.world->random.setSeed(26);
  for (auto &part : parts) {
    part.anchor = translate(part.anchor);
    part.origin = translate(part.origin);
    job.installBlocks(part);
  }
  job.world->compactSections();
  for (const auto &part : parts)
    job.installData(part);
  job.finish();
  std::string name = regions.size() == 1 ? regions.begin()->first : "combined";
  return {std::move(job.world), std::move(name), origin, size,
          job.nonAir, job.pending.size(), job.fluids.size(), parts.size()};
}
} // namespace tuff
