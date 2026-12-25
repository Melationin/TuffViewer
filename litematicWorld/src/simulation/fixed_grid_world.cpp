#include "tuff/simulation/projection_world.hpp"
#include "tuff/simulation/redstone_core_pack.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"

namespace tuff {

static_assert(redstone_core::RedstoneCoreWorld<ProjectionWorld<16, 16>>);
static_assert(sizeof(GridTraceEntry) > 0);
static_assert(requires(BlockBehaviourTable<ProjectionWorld<16, 16>> &table) {
  redstone_core::registerRedstoneCorePack(table);
});

int projectionWorldApiVersion() noexcept { return 1; }
int fixedGridWorldApiVersion() noexcept { return projectionWorldApiVersion(); }

template class ProjectionWorld<32, 32>;

template void registerStandardBlocksPack<ProjectionWorld<32, 32>>(
    BlockBehaviourTable<ProjectionWorld<32, 32>> &);

} // namespace tuff
