#pragma once

#include <string>
#include <vector>

#include "assets.hpp"
#include "entity_types.hpp"
#include "model_baker.hpp"
#include "load_progress.hpp"

namespace tuff::vkc {

// Pre-interns any block states referenced by entities (dropped block items, item-frame blocks,
// block_display, falling_block, minecart cargo, item-frame wood border) BEFORE ModelBaker::finalizeAssetPack().
void preInternEntityBlockStates(const std::vector<SchematicEntity>& entities, ModelBaker& baker);

// Live state IDs are classified once, before processing the voxel deltas.
bool needsFixedModel(std::string_view shortName);

bool hasAnyInstancedBlock(const ModelBaker& baker);

// Builds a hardware-instanced EntityRenderScene (shared template meshes + sorted EntityInstanceGpu batches
// + crisp 1:1 EntityTextureAtlas loaded directly from the Minecraft client JAR).
// Also emits instanced sign boards (unclipped vanilla geometry + 32x32 wood textures) and sign text glyphs
// into the exact same 1 MDI draw call.
EntityRenderScene buildEntityRenderScene(
    const std::vector<SchematicEntity>& entities,
    const std::vector<SchematicBlockDetail>& signs,
    const RaymarchWorldData& rmWorld,
    ModelBaker& baker,
    const AssetPack& assets,
    double originX,
    double originY,
    double originZ, LoadProgress progress = {},
    // For live prototypes, return the original entity index of each mesh
    // instance after sorting. No static sign geometry is baked in this mode.
    std::vector<uint32_t>* instanceSources = nullptr);

} // namespace tuff::vkc
