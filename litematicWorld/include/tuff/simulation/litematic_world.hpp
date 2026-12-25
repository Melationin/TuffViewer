#pragma once
#include "tuff/simulation/projection_world.hpp"

namespace tuff {
// Load all intersected columns once, each covering [-64, 320).
// Constructor dimensions describe the unpadded schematic selection.
using litematicWorld = ProjectionWorld<0, 0>;
} // namespace tuff
