#pragma once
#include "tuff/world/chunk/paletted_container.hpp"
#include <array>
#include <bit>
#include <unordered_map>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace tuff::detail {

// The projection owns exactly the columns intersecting its initial selection.
// Share BlockSection's storage, but no tickets, lighting or generation state.
class LitematicChunks {
public:
  using Id = BlockState::Id;
  static constexpr int minY = -64;
  static constexpr int maxY = 320;
  static constexpr std::size_t sections = (maxY - minY) / 16;

  static std::size_t span(int origin, std::size_t length) {
    if (!length || length > (std::size_t{1} << 26))
      throw std::invalid_argument("litematicWorld: invalid horizontal extent");
    return (length + (origin & 15) + 15u) & ~std::size_t{15};
  }

  void initialize(std::size_t count, Id air, std::uint64_t budget) {
    if (count > budget / sizeof(Chunk) || count > chunks_.max_size())
      overBudget();
    budget_ = budget;
    air_ = air;
    chunks_.resize(count);
    if (air != BlockStateStrategy::kDefaultValue)
      for (auto &chunk : chunks_)
        for (auto &blocks : chunk.blocks)
          blocks.fill(air);
  }

  [[nodiscard]] std::size_t size() const noexcept {
    return chunks_.size() * sections * kLightVolume;
  }
  [[nodiscard]] std::size_t bytes() const noexcept {
    return chunks_.size() * sizeof(Chunk) + heap_;
  }
  [[nodiscard]] std::size_t paletteBytes() const noexcept { return heap_; }
  [[nodiscard]] std::size_t chunkCount() const noexcept { return chunks_.size(); }

  [[nodiscard]] const BlockPalettedContainer &
  section(std::size_t index) const noexcept {
    return chunks_[index / sections].blocks[index % sections];
  }
  [[nodiscard]] Id operator[](std::size_t index) const noexcept {
    return section(index >> 12).get(index & 4095u);
  }

  // Optional, single-consumer change stream. Snapshot the initial state
  // separately, then drain final values at the end of each simulation step.
  void trackChanges(bool enabled) {
    tracking_ = enabled;
    changed_.clear();
  }
  template <class Fn> void drainChanges(Fn &&visit) {
    for (const auto &[index, masks] : changed_) {
      const auto &page = section(index);
      for (unsigned w = 0; w < masks.size(); ++w) {
        for (auto mask = masks[w]; mask; mask &= mask - 1) {
          const unsigned cell = w * 64 + std::countr_zero(mask);
          visit(index, cell, page.get(cell));
        }
      }
    }
    changed_.clear();
  }

  void set(std::size_t index, Id value) {
    const auto i = index >> 12;
    auto &chunk = chunks_[i / sections];
    auto &blocks = chunk.blocks[i % sections];
    auto &used = chunk.nonDefault[i % sections];
    const auto cell = index & 4095u;
    const Id previous = blocks.get(cell);
    if (previous == value)
      return;
    // Register before committing the write. An allocation failure cannot
    // lose a committed update. A rejected write may re-send the old value.
    if (tracking_)
      changed_[i][cell >> 6] |= std::uint64_t{1} << (cell & 63);
    if (value == air_ && used == 1) {
      heap_ -= blocks.heapBytes();
      blocks.fill(air_);
      used = 0;
      return;
    }

    const auto before = blocks.heapBytes();
    // Near the budget, stage a possible palette expansion so a rejected
    // write cannot leave the section or its counters half-updated.
    if (budget_ - bytes() < sizeof(BlockPalettedContainer::StorageDirect) &&
        blocks.bits() != 16) {
      auto candidate = blocks;
      candidate.set(cell, value, true, nullptr, true);
      if (candidate.heapBytes() > budget_ - bytes() + before)
        overBudget();
      blocks = std::move(candidate);
    } else {
      blocks.set(cell, value, true);
    }
    heap_ += blocks.heapBytes() - before;
    if (previous == air_)
      ++used;
    if (value == air_)
      --used;
  }

  // Collapse uniform sections (including solid ones) and discard unused
  // palette entries once the raw snapshot has been installed.
  void compact() {
    for (auto &chunk : chunks_)
      for (auto &blocks : chunk.blocks) {
        if (blocks.isSingle())
          continue;
        const auto before = blocks.heapBytes();
        blocks.compact();
        heap_ = heap_ - before + blocks.heapBytes();
      }
  }

private:
  struct Chunk {
    std::array<BlockPalettedContainer, sections> blocks{};
    std::array<std::uint16_t, sections> nonDefault{};
  };
  [[noreturn]] static void overBudget() {
    throw std::length_error("litematicWorld: chunk storage exceeds --max-grid-mib");
  }

  bool tracking_ = false;
  std::unordered_map<std::size_t, std::array<std::uint64_t, 64>> changed_;
  std::vector<Chunk> chunks_;
  std::size_t heap_ = 0;
  std::uint64_t budget_ = 0;
  Id air_ = 0;
};

} // namespace tuff::detail
