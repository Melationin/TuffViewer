#pragma once

#include "tuff/simulation/block_behaviour_table.hpp"
#include "tuff/simulation/rail_core.hpp"

namespace tuff::rail_core {

// ---- Rails ----
template <class W>
inline void railOnPlace(W &world, Pos p, const BlockState &state,
                        const BlockState &oldState, bool movedByPiston) {
  railOnPlaceT(world, p, state, oldState, movedByPiston);
}

template <class W>
inline void railNeighborChanged(W &world, Pos p, const BlockState &state,
                                const BlockRef &source, bool movedByPiston) {
  railNeighborChangedT(world, p, state, source, movedByPiston);
}

template <class W>
inline void railAffectRemoval(W &world, Pos p, const BlockState &state,
                              bool movedByPiston) {
  railAffectNeighborsAfterRemovalT(world, p, state, movedByPiston);
}

template <class W>
inline void railTick(W &world, Pos p, const BlockState &state) {
  railScheduledTickT(world, p, state);
}

template <class W>
inline bool detectorRailIsSignalSource(const W &, const BlockState &) {
  return true;
}

template <class W>
inline int detectorRailGetSignal(const W &, Pos, const BlockState &state,
                                 Direction) {
  return poweredOf(state) ? 15 : 0;
}

template <class W>
inline int detectorRailGetDirectSignal(const W &, Pos, const BlockState &state,
                                       Direction d) {
  return (d == Direction::Up && poweredOf(state)) ? 15 : 0;
}

template <class W, class... Args>
inline void bindRailUpdates(BlockUpdateCallbacks<W, Args...> &b) {
  b.onPlace = &railOnPlace<W>;
  b.neighborChanged = &railNeighborChanged<W>;
  b.affectNeighborsAfterRemoval = &railAffectRemoval<W>;
  b.tick = [](W &w, Pos p, const BlockState &state, Args...) {
    railTick(w, p, state);
  };
}

template <class W>
inline void bindDetectorRailSignals(BlockSignalCallbacks<W> &signals) {
  signals.isSignalSource = &detectorRailIsSignalSource<W>;
  signals.getSignal = &detectorRailGetSignal<W>;
  signals.getDirectSignal = &detectorRailGetDirectSignal<W>;
  if constexpr (requires(W &w, Pos pos) { w.detectorCartSignal(pos); })
    signals.getAnalogOutputSignal = +[](W &w, Pos p, const BlockState &s, Direction) {
      return poweredOf(s) ? w.detectorCartSignal(p) : 0;
    };
}

template <class W>
inline void registerRailPack(
    BlockBehaviourTable<W> &table,
    BehaviourRegistrationMode mode = BehaviourRegistrationMode::Strict) {
  for (const Block *block : {&Blocks::RAIL, &Blocks::POWERED_RAIL,
                             &Blocks::ACTIVATOR_RAIL, &Blocks::DETECTOR_RAIL}) {
    auto entry = table.callbacksForRegistration(*block, mode);
    bindRailUpdates(entry);
    if (block == &Blocks::DETECTOR_RAIL)
      bindDetectorRailSignals(entry);
    table.registerBlock(*block, entry, mode);
  }
}

} // namespace tuff::rail_core
