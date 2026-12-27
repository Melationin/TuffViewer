// Standalone executable only. Do not add this translation unit to a library.
// Usage: litematicWorld file.litematic [ticks] [--set tick x y z block]...
// --set coordinates are absolute schematic coordinates, applied BEFORE tick N
// (zero based). Only a default block state is accepted by --set.
// Import is raw, without synthetic placement/neighbor updates; imported pending
// block ticks and explicit --set inputs start activity. No original file
// writes.
//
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
int bounded(std::int64_t v, int lo, int hi, const char *name) {
  if (v < lo || v > hi)
    fail(std::string("out of range: ") + name);
  return static_cast<int>(v);
}
struct Input {
  int tick;
  Pos pos;
  BlockState state;
};
int number(const char *text, int lo, int hi) {
  std::string_view v(text);
  std::int64_t value;
  const auto result = std::from_chars(v.data(), v.data() + v.size(), value);
  if (result.ec != std::errc{} || result.ptr != v.data() + v.size())
    fail("invalid CLI integer: " + std::string(v));
  return bounded(value, lo, hi, "CLI integer");
}
void printItems(std::string_view label, Pos p,
                const sim::ContainerInventory &inv) {
  for (int slot = 0; slot < inv.size(); ++slot) {
    const auto &s = inv.getItem(slot);
    if (!s.empty())
      std::cout << label << " " << p.x << " " << p.y << " " << p.z
                << " slot=" << slot << " item=" << s.id()
                << " count=" << s.count << "\n";
  }
}
int run(int argc, char **argv) {
  if (argc < 2 || std::string_view(argv[1]) == "--help") {
    std::cout << "Usage: litematicWorld <file.litematic> [ticks=0] [--set "
                 "tick x y z block]... [--max-grid-mib N] [--mob-behaviors]\n"
              << "26.1 rules, other data versions warn without conversion.\n"
              << "All regions, enclosing chunks, Y=-64..319. Ticks 0..1000000.\n"
              << "Chunks and palettes: 256 MiB by default, excluding NBT and entities.\n"
              << "--set applies default state at absolute coordinates BEFORE "
                 "zero-based tick N.\n"
              << "Raw import: no automatic initial neighbor sweep; use pending "
                 "ticks or --set.\n"
              << "Read-only input; no World/storage dependency; output reports "
                 "final state/inventories.\n";
    return argc < 2 ? 2 : 0;
  }
  bool behaviors = false;
  int arg = 2, ticks = 0, maxGridMiB = 256;
  if (arg < argc && !std::string_view(argv[arg]).starts_with("--"))
    ticks = number(argv[arg++], 0, 1000000);
  std::vector<Input> inputs;
  while (arg < argc) {
    const std::string_view flag(argv[arg++]);
    if (flag == "--mob-behaviors") {
      behaviors = true;
      continue;
    }
    if (flag == "--max-grid-mib") {
      if (arg == argc)
        fail("expected --max-grid-mib N");
      maxGridMiB = number(argv[arg++], 1, 32768);
      continue;
    }
    if (flag != "--set" || argc - arg < 5)
      fail("expected --set tick x y z block");
    const int t = number(argv[arg++], 0, 999999);
    const int x = number(argv[arg++], -30000000, 30000000);
    const int y = number(argv[arg++], -2048, 2047);
    const int z = number(argv[arg++], -30000000, 30000000);
    const auto s = litematicBlock(argv[arg++]);
    if (t >= ticks)
      fail("--set tick must be less than simulation ticks");
    inputs.push_back({t, {x, y, z}, s});
    if (inputs.size() > 10000)
      fail("too many --set inputs");
  }
  std::stable_sort(
      inputs.begin(), inputs.end(),
      [](const auto &a, const auto &b) { return a.tick < b.tick; });
  auto snapshot = loadLitematicWorld(
      argv[1], std::nullopt, std::uint64_t(maxGridMiB) << 20,
      [](std::int64_t version) {
        std::cerr << "litematicWorld: warning: MinecraftDataVersion " << version
                  << " differs from " << kLitematicTargetDataVersion
                  << ", continuing without DataFixer conversion.\n";
      });
  auto &world = snapshot.world;
  world->simulateMobBehaviors = behaviors;
  const auto size = snapshot.size;
  const auto air = airState().id();
  for (const auto &in : inputs)
    if (!world->isLoaded(in.pos))
      fail("--set outside projection world");
  std::cout << "loaded region=" << std::quoted(snapshot.name)
            << " regions=" << snapshot.regionCount
            << " size=" << size.x << "x" << size.y << "x" << size.z
            << " grid=" << world->sizeX() << "x" << world->height() << "x"
            << world->sizeZ() << " chunks=" << world->chunks().chunkCount()
            << " chunk_origin=" << (world->originX() >> 4) << ","
            << (world->originZ() >> 4)
            << " chunk_bytes=" << world->chunks().bytes()
            << " palette_bytes=" << world->chunks().paletteBytes()
            << " blocks=" << snapshot.nonAir << " containers=" << world->containerCount()
            << " entities=" << world->gridEntityCount()
            << " block_ticks=" << snapshot.blockTicks
            << " fluid_ticks=" << snapshot.fluidTicks << " seed=26\n";
  std::cout << "limits: fixed loaded chunks; raw import; no lighting/player/Mob "
               "equivalence; unsupported NBT fields rejected\n";
  const auto started = std::chrono::steady_clock::now();
  std::size_t inputIndex = 0;
  for (int t = 0; t < ticks; ++t) {
    while (inputIndex < inputs.size() && inputs[inputIndex].tick == t) {
      const auto &in = inputs[inputIndex++];
      world->setBlock(in.pos, in.state, 3);
    }
    world->tick();
  }
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - started)
                        .count();
  std::cout << std::fixed << std::setprecision(6) << "finished ticks=" << ticks
            << " elapsed_ms=" << ms;
  if (ticks)
    std::cout << " mspt=" << ms / ticks;
  else
    std::cout << " mspt=N/A";
  std::cout << " entities=" << world->gridEntityCount()
            << " pending_block_ticks=" << world->scheduledTickCount()
            << " chunk_bytes=" << world->chunks().bytes()
            << " palette_bytes=" << world->chunks().paletteBytes() << "\n";
  // Skip uniform air sections, including untouched vertical ranges. Preserve
  // Y/Z/X inventory reporting even when the schematic crosses chunk edges.
  std::map<BlockState::Id, std::size_t> counts;
  std::vector<Pos> inventories;
  world->forEachStoredSection([&](Pos base, const BlockPalettedContainer &blocks) {
    if (blocks.isSingle() &&
        !BlockState::fromId(blocks.singleValue()).block().hasBlockEntity()) {
      counts[blocks.singleValue()] += kLightVolume;
      return;
    }
    for (int i = 0; i < kLightVolume; ++i) {
      const auto id = blocks.get(i);
      if (id == air)
        continue;
      ++counts[id];
      const Pos p{base.x + (i & 15), base.y + (i >> 8),
                  base.z + ((i >> 4) & 15)};
      if (world->containerAt(p))
        inventories.push_back(p);
    }
  });
  std::sort(inventories.begin(), inventories.end(), [](Pos a, Pos b) {
    return std::tie(a.y, a.z, a.x) < std::tie(b.y, b.z, b.x);
  });
  for (auto p : inventories)
    printItems("container", p, world->containerAt(p)->inv);
  std::map<std::string, std::size_t> states;
  for (auto [id, count] : counts) {
    const auto s = BlockState::fromId(id);
    if (s.isAir())
      continue;
    std::string label = s.name();
    for (const auto &[k, v] : s.properties())
      label += " " + k + "=" + v;
    states[label] += count;
  }
  for (const auto &[state, count] : states)
    std::cout << "block " << state << " cells=" << count << "\n";
  for (const auto &ptr : world->gridEntities()) {
    if (ptr->removed)
      continue;
    std::cout << "entity id=" << ptr->id << " kind=" << int(ptr->kind)
              << " vehicle=" << (ptr->getVehicle() ? ptr->getVehicle()->id : 0)
              << " pos=" << ptr->position.x << "," << ptr->position.y << ","
              << ptr->position.z << "\n";
    if (ptr->mob) {
      static constexpr const char *names[]{"villager", "zombie", "zombified_piglin", "iron_golem", "pig", "mule"};
      std::cout << "mob id=" << ptr->id << " type=" << names[static_cast<int>(ptr->mob->kind)] << "\n";
    }
    if (ptr->cargo)
      printItems("cart", ptr->blockPosition(), *ptr->cargo);
    if (!ptr->itemStack.empty())
      std::cout << "entity_item id=" << ptr->id
                << " item=" << ptr->itemStack.id()
                << " count=" << ptr->itemStack.count << "\n";
  }
  return 0;
}
} // namespace
int main(int argc, char **argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception &e) {
    std::cerr << "litematicWorld: " << e.what() << "\n";
    return 2;
  }
}
