#include "tuff/simulation/projection_world.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"

namespace tuff {

template class ProjectionWorld<64, 64>;

template void registerStandardBlocksPack<ProjectionWorld<64, 64>>(
    BlockBehaviourTable<ProjectionWorld<64, 64>> &);

} // namespace tuff
