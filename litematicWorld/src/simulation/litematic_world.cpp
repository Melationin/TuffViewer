#include "tuff/simulation/litematic_world.hpp"
#include "tuff/simulation/standard_blocks_pack.hpp"

namespace tuff {
template class ProjectionWorld<0, 0>;
template void registerStandardBlocksPack<litematicWorld>(
    BlockBehaviourTable<litematicWorld> &);
} // namespace tuff
