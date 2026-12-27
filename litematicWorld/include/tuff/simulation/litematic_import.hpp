#pragma once
#include "tuff/simulation/litematic_world.hpp"
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace tuff {
// Only requested by interactive preview. Strict imports reject missing simulation.
struct PreviewData {
  struct Decoration {
    Pos pos;
    int side; // -1 for banner layers, 0..3 for pot sherds
    std::string pattern, color;
  };
  struct Display {
    int id;
    std::optional<BlockState> state;
    std::optional<int> offset;
  };
  std::vector<Decoration> decorations;
  std::vector<Display> displays;
  std::size_t staticBlocks = 0;
  std::size_t specialCarts = 0;
};

struct LitematicSnapshot {
  std::unique_ptr<litematicWorld> world;
  std::string name;
  Pos origin, size;
  std::size_t nonAir, blockTicks, fluidTicks, regionCount;
};

inline constexpr int kLitematicTargetDataVersion = 4786;
using LitematicVersionNotice = std::function<void(std::int64_t)>;

// Data version mismatches are advisory. No DataFixer conversion is applied.
// Destination is the minimum corner of the combined bounding box, even
// for reversed selections. Preserve the file coordinates when omitted.
LitematicSnapshot loadLitematicWorld(
    const std::filesystem::path &path,
    std::optional<Pos> destination = std::nullopt,
    std::uint64_t storageBudget = std::uint64_t{256} << 20,
    LitematicVersionNotice onVersionMismatch = {}, PreviewData *preview = nullptr);
BlockState litematicBlock(const std::string &name,
                          const std::map<std::string, std::string> &props = {},
                          bool preview = false);
} // namespace tuff
